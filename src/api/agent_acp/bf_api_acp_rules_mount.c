/**
 ******************************************************************************
 * @file    bf_api_acp_rules_mount.c
 * @brief   BF-650 全厂商（claude / codex / agy）全局 AGENTS.md 非破坏标记块自动挂载：
 *          - UTF-8 BOM + CRLF/LF 原样保真，与 dao:begin/end 完全共存；
 *          - BOTFLOW_RULES_MOUNT_ROOT P0 沙箱隔离；
 *          - Pre+Post realpath agy_profiles 硬拦截、逐级 lstat+readlink 与段边界前缀校验；
 *          - O(1) 缓存挂载态遥测 + BF-658 60s 限流脱敏日志（0 OS 宏）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.rules_mnt"

#include "bf_api_acp_priv.h"
#include "bf_api_acp_rules_mount.h"
#include "bf_vendor_caps_gen.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_RULES_MNT_HOST_MAX_BYTES 524288u
#define BF_RULES_MNT_PATH_CAP 1024u
#define BF_RULES_MNT_BEGIN_PRE "<!-- botflow:agents:begin"
#define BF_RULES_MNT_END_LIT "<!-- botflow:agents:end -->"
#define BF_RULES_MNT_END_PRE "<!-- botflow:agents:end"
#define BF_RULES_MNT_MODE_MASK 0170000u
#define BF_RULES_MNT_MODE_LNK 0120000u
#define BF_RULES_MNT_MODE_REG 0100000u
#define BF_RULES_MNT_MODE_DIR 0040000u

typedef struct bf_rules_scan_res
{
  uint32 u32BeginCnt;
  uint32 u32EndCnt;
  size_t uBeginStart;
  size_t uEndStart;
  size_t uEndAfter;
} bf_rules_scan_res_st;

#define BF_RULES_MNT_DAO_BEGIN_PRE "<!-- dao:begin"
#define BF_RULES_MNT_DAO_END_LIT "<!-- dao:end -->"

typedef struct bf_rules_host_tel
{
  bool_t bHostExists;
  uint64 u64HostBytes;
  bool_t bHasBotflowMarker;
  bool_t bHasDaoMarker;
} bf_rules_host_tel_st;

static dm_mutex_t g_stMntMu;
static bool_t g_bMntMuInit = DM_FALSE;
static bf_chat_rules_mount_stat_st g_astMntCache[3];
static bf_rules_host_tel_st g_astMntHost[3];
static bool_t g_bMntCacheReady = DM_FALSE;
static bf_dfx_rl_bucket_st g_stMntSkipRl;
static bf_dfx_rl_bucket_st g_stMntMalformedRl;
static bf_dfx_rl_bucket_st g_stMntSymlinkRl;

static void bf_rmnt__mu_ensure(void)
{
  if (DM_FALSE == g_bMntMuInit)
  {
    (void)dm_mutex_init(&g_stMntMu);
    g_bMntMuInit = DM_TRUE;
  }
}

static void bf_rmnt__cache_init_defaults(void)
{
  uint32 u32I = 0u;

  if (DM_TRUE == g_bMntCacheReady)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_VENDOR_HARNESS_COUNT; u32I++)
  {
    const bf_vendor_harness_caps_st *pstHC = &g_astBfVendorHarnessCaps[u32I];
    uint32 u32Slot = pstHC->stRulesMount.u32MountOrder;
    if ((DM_TRUE != pstHC->stRulesMount.bEnabled) || (u32Slot >= 3u))
    {
      continue;
    }
    memset(&g_astMntCache[u32Slot], 0, sizeof(g_astMntCache[u32Slot]));
    bf_str_copy(g_astMntCache[u32Slot].acVendor, sizeof(g_astMntCache[u32Slot].acVendor),
                pstHC->pcVendorID);
    bf_str_copy(g_astMntCache[u32Slot].acStatus, sizeof(g_astMntCache[u32Slot].acStatus),
                "uninitialized");
  }
  g_bMntCacheReady = DM_TRUE;
}

static bool_t bf_rmnt__has_dao_block(dm_in const char *pcS, dm_in size_t uLen)
{
  const char *pcB = NULL;
  const char *pcE = NULL;
  if ((NULL == pcS) || (0u == uLen))
  {
    return DM_FALSE;
  }
  pcB = strstr(pcS, BF_RULES_MNT_DAO_BEGIN_PRE);
  if (NULL == pcB)
  {
    return DM_FALSE;
  }
  pcE = strstr(pcB, BF_RULES_MNT_DAO_END_LIT);
  return (NULL != pcE) ? DM_TRUE : DM_FALSE;
}

static char *bf_rmnt__strip_dao_block(dm_in const char *pcSrc, dm_in size_t uLen,
                                      dm_out size_t *puOutLen)
{
  const char *pcB = NULL;
  const char *pcE = NULL;
  size_t uPreLen = 0u;
  size_t uAfter = 0u;
  size_t uSufLen = 0u;
  char *pcOut = NULL;

  *puOutLen = 0u;
  if ((NULL == pcSrc) || (0u == uLen))
  {
    return NULL;
  }
  pcB = strstr(pcSrc, BF_RULES_MNT_DAO_BEGIN_PRE);
  if (NULL == pcB)
  {
    return NULL;
  }
  pcE = strstr(pcB, BF_RULES_MNT_DAO_END_LIT);
  if (NULL == pcE)
  {
    return NULL;
  }
  uPreLen = (size_t)(pcB - pcSrc);
  uAfter = (size_t)((pcE - pcSrc) + (sizeof(BF_RULES_MNT_DAO_END_LIT) - 1u));
  while ((uAfter < uLen) && (('\r' == pcSrc[uAfter]) || ('\n' == pcSrc[uAfter])))
  {
    uAfter++;
  }
  uSufLen = (uLen > uAfter) ? (uLen - uAfter) : 0u;
  pcOut = (char *)dm_malloc_tag(uPreLen + uSufLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcOut)
  {
    return NULL;
  }
  if (uPreLen > 0u)
  {
    memcpy(pcOut, pcSrc, uPreLen);
  }
  if (uSufLen > 0u)
  {
    memcpy(pcOut + uPreLen, pcSrc + uAfter, uSufLen);
  }
  pcOut[uPreLen + uSufLen] = '\0';
  *puOutLen = uPreLen + uSufLen;
  return pcOut;
}

static void bf_rmnt__host_tel_set(dm_in uint32 u32Idx, dm_in const bf_rules_host_tel_st *pstTel)
{
  if ((u32Idx >= 3u) || (NULL == pstTel))
  {
    return;
  }
  bf_rmnt__mu_ensure();
  dm_mutex_lock(&g_stMntMu);
  bf_rmnt__cache_init_defaults();
  g_astMntHost[u32Idx] = *pstTel;
  dm_mutex_unlock(&g_stMntMu);
}

static void bf_rmnt__cache_set(dm_in uint32 u32Idx, dm_in const char *pcVendor,
                               dm_in const char *pcStatus, dm_in int64 i64Rev, dm_in int32 i32Err)
{
  if (u32Idx >= 3u)
  {
    return;
  }
  bf_rmnt__mu_ensure();
  dm_mutex_lock(&g_stMntMu);
  bf_rmnt__cache_init_defaults();
  bf_str_copy(g_astMntCache[u32Idx].acVendor, sizeof(g_astMntCache[u32Idx].acVendor), pcVendor);
  bf_str_copy(g_astMntCache[u32Idx].acStatus, sizeof(g_astMntCache[u32Idx].acStatus), pcStatus);
  g_astMntCache[u32Idx].i64Rev = i64Rev;
  g_astMntCache[u32Idx].i32ErrCode = i32Err;
  dm_mutex_unlock(&g_stMntMu);
}

/* ======================== 1. 非破坏标记块合并算法 ======================== */

static bool_t bf_rmnt__only_hws(dm_in const char *pcS, dm_in size_t uFrom, dm_in size_t uTo)
{
  size_t uI = uFrom;
  for (; uI < uTo; uI++)
  {
    if ((' ' != pcS[uI]) && ('\t' != pcS[uI]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static int bf_rmnt__scan_markers(dm_in const char *pcS, dm_in size_t uStart, dm_in size_t uLen,
                                 dm_out bf_rules_scan_res_st *pstRes)
{
  const size_t uBeginPreLen = sizeof(BF_RULES_MNT_BEGIN_PRE) - 1u;
  const size_t uEndLitLen = sizeof(BF_RULES_MNT_END_LIT) - 1u;
  const size_t uEndPreLen = sizeof(BF_RULES_MNT_END_PRE) - 1u;
  size_t uPos = uStart;

  memset(pstRes, 0, sizeof(*pstRes));
  while (uPos < uLen)
  {
    size_t uLineEnd = uPos;
    size_t uNextLine = 0u;
    size_t uLineLen = 0u;

    while ((uLineEnd < uLen) && ('\n' != pcS[uLineEnd]) && ('\r' != pcS[uLineEnd]))
    {
      uLineEnd++;
    }
    uNextLine = uLineEnd;
    if ((uNextLine < uLen) && ('\r' == pcS[uNextLine]))
    {
      uNextLine++;
    }
    if ((uNextLine < uLen) && ('\n' == pcS[uNextLine]))
    {
      uNextLine++;
    }
    uLineLen = uLineEnd - uPos;

    if ((uLineLen >= uBeginPreLen) &&
        (0 == memcmp(pcS + uPos, BF_RULES_MNT_BEGIN_PRE, uBeginPreLen)))
    {
      const char *pcClose = NULL;
      size_t uAfterClose = 0u;
      size_t uK = uPos + uBeginPreLen;
      while ((uK + 2u) < uLineEnd)
      {
        if (0 == memcmp(pcS + uK, "-->", 3u))
        {
          pcClose = pcS + uK;
          break;
        }
        uK++;
      }
      if (NULL == pcClose)
      {
        return DM_INVALID;
      }
      uAfterClose = (size_t)(pcClose - pcS) + 3u;
      if (DM_FALSE == bf_rmnt__only_hws(pcS, uAfterClose, uLineEnd))
      {
        return DM_INVALID;
      }
      if (0u == pstRes->u32BeginCnt)
      {
        pstRes->uBeginStart = uPos;
      }
      pstRes->u32BeginCnt++;
    }
    else if ((uLineLen >= uEndPreLen) &&
             (0 == memcmp(pcS + uPos, BF_RULES_MNT_END_PRE, uEndPreLen)))
    {
      if ((uLineLen < uEndLitLen) || (0 != memcmp(pcS + uPos, BF_RULES_MNT_END_LIT, uEndLitLen)) ||
          (DM_FALSE == bf_rmnt__only_hws(pcS, uPos + uEndLitLen, uLineEnd)))
      {
        return DM_INVALID;
      }
      if (0u == pstRes->u32EndCnt)
      {
        pstRes->uEndStart = uPos;
        pstRes->uEndAfter = uNextLine;
      }
      pstRes->u32EndCnt++;
    }
    uPos = uNextLine;
  }

  if ((0u == pstRes->u32BeginCnt) && (0u == pstRes->u32EndCnt))
  {
    return DM_OK;
  }
  if ((1u == pstRes->u32BeginCnt) && (1u == pstRes->u32EndCnt) &&
      (pstRes->uBeginStart < pstRes->uEndStart))
  {
    return DM_OK;
  }
  return DM_INVALID;
}

static bool_t bf_rmnt__has_crlf(dm_in const char *pcS, dm_in size_t uLen)
{
  size_t uI = 0u;
  for (uI = 0u; (uI + 1u) < uLen; uI++)
  {
    if (('\r' == pcS[uI]) && ('\n' == pcS[uI + 1u]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static size_t bf_rmnt__build_block(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcBody,
                                   dm_in size_t uBodyLen, dm_in int64 i64Rev,
                                   dm_in const char *pcEol)
{
  size_t uEolLen = strlen(pcEol);
  char acHdr[96];
  int iH =
      snprintf(acHdr, sizeof(acHdr), "<!-- botflow:agents:begin rev=%lld -->", (long long)i64Rev);
  size_t uOff = 0u;
  bool_t bEndsNl = ((uBodyLen > 0u) && ('\n' == pcBody[uBodyLen - 1u])) ? DM_TRUE : DM_FALSE;

  if ((iH <= 0) || ((size_t)iH >= sizeof(acHdr)))
  {
    return 0u;
  }
  if ((uOff + (size_t)iH + uEolLen + uBodyLen + uEolLen + (sizeof(BF_RULES_MNT_END_LIT) - 1u) +
       uEolLen) >= uCap)
  {
    return 0u;
  }
  memcpy(pcDst + uOff, acHdr, (size_t)iH);
  uOff += (size_t)iH;
  memcpy(pcDst + uOff, pcEol, uEolLen);
  uOff += uEolLen;
  if (uBodyLen > 0u)
  {
    memcpy(pcDst + uOff, pcBody, uBodyLen);
    uOff += uBodyLen;
  }
  if (DM_FALSE == bEndsNl)
  {
    memcpy(pcDst + uOff, pcEol, uEolLen);
    uOff += uEolLen;
  }
  memcpy(pcDst + uOff, BF_RULES_MNT_END_LIT, sizeof(BF_RULES_MNT_END_LIT) - 1u);
  uOff += (sizeof(BF_RULES_MNT_END_LIT) - 1u);
  memcpy(pcDst + uOff, pcEol, uEolLen);
  uOff += uEolLen;
  pcDst[uOff] = '\0';
  return uOff;
}

static size_t bf_rmnt__trim_sep_before(dm_in const char *pcS, dm_in size_t uMinStart,
                                       dm_in size_t uCut)
{
  if ((uCut >= (uMinStart + 4u)) && ('\r' == pcS[uCut - 4u]) && ('\n' == pcS[uCut - 3u]) &&
      ('\r' == pcS[uCut - 2u]) && ('\n' == pcS[uCut - 1u]))
  {
    return uCut - 2u;
  }
  if ((uCut >= (uMinStart + 2u)) && ('\n' == pcS[uCut - 2u]) && ('\n' == pcS[uCut - 1u]))
  {
    return uCut - 1u;
  }
  return uCut;
}

static size_t bf_rmnt__calc_sep_eols(dm_in const char *pcS, dm_in size_t uMinStart,
                                     dm_in size_t uLen)
{
  if (uLen <= uMinStart)
  {
    return 0u;
  }
  if (((uLen >= (uMinStart + 4u)) && ('\r' == pcS[uLen - 4u]) && ('\n' == pcS[uLen - 3u]) &&
       ('\r' == pcS[uLen - 2u]) && ('\n' == pcS[uLen - 1u])) ||
      ((uLen >= (uMinStart + 2u)) && ('\n' == pcS[uLen - 2u]) && ('\n' == pcS[uLen - 1u])))
  {
    return 0u;
  }
  if ('\n' == pcS[uLen - 1u])
  {
    return 1u;
  }
  return 2u;
}

static int bf_rmnt__build_deduped_block(dm_in const char *pcEx, dm_in size_t uExistingLen,
                                        dm_in const char *pcContent, dm_in size_t uContentLen,
                                        dm_in int64 i64Rev, dm_in const char *pcEol,
                                        dm_out char **ppcBlockOut, dm_out size_t *puBlockLenOut)
{
  const char *pcUseContent = pcContent;
  size_t uUseLen = uContentLen;
  char *pcStripped = NULL;
  size_t uStrippedLen = 0u;
  char *pcBlock = NULL;
  size_t uBlockLen = 0u;

  if ((DM_TRUE == bf_rmnt__has_dao_block(pcEx, uExistingLen)) &&
      (DM_TRUE == bf_rmnt__has_dao_block(pcContent, uContentLen)))
  {
    pcStripped = bf_rmnt__strip_dao_block(pcContent, uContentLen, &uStrippedLen);
    if (NULL != pcStripped)
    {
      pcUseContent = pcStripped;
      uUseLen = uStrippedLen;
    }
  }
  pcBlock = (char *)dm_malloc_tag(uUseLen + 256u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBlock)
  {
    if (NULL != pcStripped)
      dm_free_tag(pcStripped);
    return DM_ALLOC;
  }
  uBlockLen = bf_rmnt__build_block(pcBlock, uUseLen + 256u, pcUseContent, uUseLen, i64Rev, pcEol);
  if (NULL != pcStripped)
    dm_free_tag(pcStripped);
  if (0u == uBlockLen)
  {
    dm_free_tag(pcBlock);
    return DM_INVALID;
  }
  *ppcBlockOut = pcBlock;
  *puBlockLenOut = uBlockLen;
  return DM_OK;
}

int bf_acp_rules_merge_block(dm_in const char *pcExisting, dm_in size_t uExistingLen,
                             dm_in const char *pcContent, dm_in size_t uContentLen,
                             dm_in int64 i64Rev, dm_out char **ppcOut, dm_out size_t *puOutLen,
                             dm_out bool_t *pbChangedOut)
{
  const char *pcEx = (NULL != pcExisting) ? pcExisting : "";
  size_t uBomLen = 0u;
  const char *pcEol = "\n";
  size_t uEolLen = 1u;
  bf_rules_scan_res_st stScan;
  char *pcBlock = NULL;
  size_t uBlockLen = 0u;
  char *pcOut = NULL;
  size_t uOutLen = 0u;
  size_t uCap = 0u;
  int iRc = DM_OK;

  if ((NULL == ppcOut) || (NULL == puOutLen) || (NULL == pbChangedOut))
  {
    return DM_INVALID;
  }
  *ppcOut = NULL;
  *puOutLen = 0u;
  *pbChangedOut = DM_FALSE;

  if ((uExistingLen >= 3u) && (0xEFu == (uint8)pcEx[0]) && (0xBBu == (uint8)pcEx[1]) &&
      (0xBFu == (uint8)pcEx[2]))
  {
    uBomLen = 3u;
  }
  if (DM_TRUE == bf_rmnt__has_crlf(pcEx, uExistingLen))
  {
    pcEol = "\r\n";
    uEolLen = 2u;
  }

  iRc = bf_rmnt__scan_markers(pcEx, uBomLen, uExistingLen, &stScan);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* Case A: 规范正文为空 -> 仅在存在合法标记块时精准移除 */
  if ((0u == uContentLen) || (NULL == pcContent))
  {
    size_t uPreEnd = 0u;
    size_t uSufLen = 0u;
    if (0u == stScan.u32BeginCnt)
    {
      return DM_OK;
    }
    uPreEnd = bf_rmnt__trim_sep_before(pcEx, uBomLen, stScan.uBeginStart);
    uSufLen = uExistingLen - stScan.uEndAfter;
    pcOut = (char *)dm_malloc_tag(uPreEnd + uSufLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pcOut)
    {
      return DM_ALLOC;
    }
    if (uPreEnd > 0u)
    {
      memcpy(pcOut, pcEx, uPreEnd);
    }
    if (uSufLen > 0u)
    {
      memcpy(pcOut + uPreEnd, pcEx + stScan.uEndAfter, uSufLen);
    }
    uOutLen = uPreEnd + uSufLen;
    pcOut[uOutLen] = '\0';
    *ppcOut = pcOut;
    *puOutLen = uOutLen;
    *pbChangedOut =
        ((uOutLen == uExistingLen) && ((0u == uOutLen) || (0 == memcmp(pcOut, pcEx, uOutLen))))
            ? DM_FALSE
            : DM_TRUE;
    return DM_OK;
  }

  /* Case B: 规范正文非空 -> 构造块并原地替换或安全追加（BF-878: 宿与入参均含 dao 块时自动去重） */
  iRc = bf_rmnt__build_deduped_block(pcEx, uExistingLen, pcContent, uContentLen, i64Rev, pcEol,
                                     &pcBlock, &uBlockLen);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  uCap = uExistingLen + uBlockLen + 16u;
  pcOut = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcOut)
  {
    dm_free_tag(pcBlock);
    return DM_ALLOC;
  }

  if (1u == stScan.u32BeginCnt)
  {
    size_t uSufLen = uExistingLen - stScan.uEndAfter;
    if (stScan.uBeginStart > 0u)
    {
      memcpy(pcOut, pcEx, stScan.uBeginStart);
      uOutLen += stScan.uBeginStart;
    }
    memcpy(pcOut + uOutLen, pcBlock, uBlockLen);
    uOutLen += uBlockLen;
    if (uSufLen > 0u)
    {
      memcpy(pcOut + uOutLen, pcEx + stScan.uEndAfter, uSufLen);
      uOutLen += uSufLen;
    }
  }
  else
  {
    size_t uSepCnt = bf_rmnt__calc_sep_eols(pcEx, uBomLen, uExistingLen);
    size_t uS = 0u;
    if (uExistingLen > 0u)
    {
      memcpy(pcOut, pcEx, uExistingLen);
      uOutLen += uExistingLen;
    }
    for (uS = 0u; uS < uSepCnt; uS++)
    {
      memcpy(pcOut + uOutLen, pcEol, uEolLen);
      uOutLen += uEolLen;
    }
    memcpy(pcOut + uOutLen, pcBlock, uBlockLen);
    uOutLen += uBlockLen;
  }
  pcOut[uOutLen] = '\0';
  dm_free_tag(pcBlock);

  *ppcOut = pcOut;
  *puOutLen = uOutLen;
  *pbChangedOut =
      ((uOutLen == uExistingLen) && ((0u == uOutLen) || (0 == memcmp(pcOut, pcEx, uOutLen))))
          ? DM_FALSE
          : DM_TRUE;
  return DM_OK;
}

/* ======================== 2. 路径归一化与纵深安全守卫（0 OS 宏） ======================== */

static void bf_rmnt__norm_path(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcSrc = pcIn;
  size_t uLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if ((NULL == pcSrc) || ('\0' == pcSrc[0]))
  {
    return;
  }
  bf_str_copy(pcOut, uCap, pcSrc);
  for (uI = 0u; '\0' != pcOut[uI]; uI++)
  {
    if ('\\' == pcOut[uI])
    {
      pcOut[uI] = '/';
    }
  }
  if (0 == strncmp(pcOut, "//?/", 4u))
  {
    memmove(pcOut, pcOut + 4u, strlen(pcOut + 4u) + 1u);
  }
  if ((0 != isalpha((unsigned char)pcOut[0])) && (':' == pcOut[1]))
  {
    pcOut[0] = (char)toupper((unsigned char)pcOut[0]);
  }
  uLen = strlen(pcOut);
  while ((uLen > 1u) && ('/' == pcOut[uLen - 1u]))
  {
    if ((3u == uLen) && (':' == pcOut[1]))
    {
      break;
    }
    pcOut[--uLen] = '\0';
  }
}

static bool_t bf_rmnt__is_under_root(dm_in const char *pcRootRaw, dm_in const char *pcTargetRaw)
{
  char acRoot[BF_RULES_MNT_PATH_CAP];
  char acTarget[BF_RULES_MNT_PATH_CAP];
  size_t uRLen = 0u;
  size_t uTLen = 0u;
  bool_t bWinDrive = DM_FALSE;
  size_t uI = 0u;

  bf_rmnt__norm_path(pcRootRaw, acRoot, sizeof(acRoot));
  bf_rmnt__norm_path(pcTargetRaw, acTarget, sizeof(acTarget));
  uRLen = strlen(acRoot);
  uTLen = strlen(acTarget);
  if ((0u == uRLen) || (uTLen < uRLen))
  {
    return DM_FALSE;
  }
  bWinDrive = ((uRLen >= 2u) && (0 != isalpha((unsigned char)acRoot[0])) && (':' == acRoot[1]))
                  ? DM_TRUE
                  : DM_FALSE;
  if (DM_TRUE == bWinDrive)
  {
    for (uI = 0u; uI < uRLen; uI++)
    {
      if (tolower((unsigned char)acRoot[uI]) != tolower((unsigned char)acTarget[uI]))
      {
        return DM_FALSE;
      }
    }
  }
  else if (0 != memcmp(acRoot, acTarget, uRLen))
  {
    return DM_FALSE;
  }
  if (uTLen == uRLen)
  {
    return DM_TRUE;
  }
  if (((1u == uRLen) && ('/' == acRoot[0])) || ((3u == uRLen) && (DM_TRUE == bWinDrive)))
  {
    return DM_TRUE;
  }
  return ('/' == acTarget[uRLen]) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_rmnt__has_dotdot(dm_in const char *pcPath)
{
  const char *pcP = pcPath;
  if (NULL == pcP)
  {
    return DM_TRUE;
  }
  while ('\0' != *pcP)
  {
    if (('.' == pcP[0]) && ('.' == pcP[1]))
    {
      bool_t bLeftOk =
          ((pcP == pcPath) || ('/' == pcP[-1]) || ('\\' == pcP[-1])) ? DM_TRUE : DM_FALSE;
      bool_t bRightOk =
          (('\0' == pcP[2]) || ('/' == pcP[2]) || ('\\' == pcP[2])) ? DM_TRUE : DM_FALSE;
      if ((DM_TRUE == bLeftOk) && (DM_TRUE == bRightOk))
      {
        return DM_TRUE;
      }
    }
    pcP++;
  }
  return DM_FALSE;
}

static bool_t bf_rmnt__has_agy_profiles(dm_in const char *pcPath)
{
  static const char s_acNeedle[] = "agy_profiles";
  const size_t uNLen = sizeof(s_acNeedle) - 1u;
  size_t uI = 0u;
  if (NULL == pcPath)
  {
    return DM_FALSE;
  }
  for (uI = 0u; '\0' != pcPath[uI]; uI++)
  {
    size_t uJ = 0u;
    while ((uJ < uNLen) && ('\0' != pcPath[uI + uJ]) &&
           (tolower((unsigned char)pcPath[uI + uJ]) == (int)s_acNeedle[uJ]))
    {
      uJ++;
    }
    if (uJ == uNLen)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_rmnt__is_symlink_or_reparse(dm_in const char *pcPath)
{
  dm_fs_st stReq;
  int iRc = 0;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_lstat(NULL, &stReq, pcPath, NULL);
  if ((0 == iRc) && (BF_RULES_MNT_MODE_LNK == (stReq.statbuf.st_mode & BF_RULES_MNT_MODE_MASK)))
  {
    dm_fs_req_cleanup(&stReq);
    return DM_TRUE;
  }
  dm_fs_req_cleanup(&stReq);

  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_readlink(NULL, &stReq, pcPath, NULL);
  dm_fs_req_cleanup(&stReq);
  return (0 == iRc) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_rmnt__realpath_norm(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap)
{
  dm_fs_st stReq;
  int iRc = 0;

  if ((NULL == pcIn) || ('\0' == pcIn[0]) || (NULL == pcOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_realpath(NULL, &stReq, pcIn, NULL);
  if ((0 == iRc) && (NULL != dm_fs_get_ptr(&stReq)))
  {
    bf_rmnt__norm_path((const char *)dm_fs_get_ptr(&stReq), pcOut, uCap);
    dm_fs_req_cleanup(&stReq);
    return ('\0' != pcOut[0]) ? DM_TRUE : DM_FALSE;
  }
  dm_fs_req_cleanup(&stReq);
  return DM_FALSE;
}

static int bf_rmnt__check_components_no_symlink(dm_in const char *pcBaseRoot,
                                                dm_in const char *pcTargetPath)
{
  char acBase[BF_RULES_MNT_PATH_CAP];
  char acTarget[BF_RULES_MNT_PATH_CAP];
  char acCur[BF_RULES_MNT_PATH_CAP];
  size_t uBLen = 0u;
  size_t uTLen = 0u;
  size_t uPos = 0u;

  bf_rmnt__norm_path(pcBaseRoot, acBase, sizeof(acBase));
  bf_rmnt__norm_path(pcTargetPath, acTarget, sizeof(acTarget));
  if (DM_TRUE == bf_rmnt__is_symlink_or_reparse(acBase))
  {
    return DM_PERM;
  }
  uBLen = strlen(acBase);
  uTLen = strlen(acTarget);
  if (DM_FALSE == bf_rmnt__is_under_root(acBase, acTarget))
  {
    return DM_PERM;
  }
  uPos = uBLen;
  while (uPos < uTLen)
  {
    size_t uEnd = uPos;
    while ((uEnd < uTLen) && ('/' == acTarget[uEnd]))
    {
      uEnd++;
    }
    while ((uEnd < uTLen) && ('/' != acTarget[uEnd]))
    {
      uEnd++;
    }
    if (uEnd >= sizeof(acCur))
    {
      return DM_OVERFLOW;
    }
    memcpy(acCur, acTarget, uEnd);
    acCur[uEnd] = '\0';
    if (DM_TRUE == bf_rmnt__is_symlink_or_reparse(acCur))
    {
      return DM_PERM;
    }
    uPos = uEnd;
  }
  return DM_OK;
}

static int bf_rmnt__validate_target(dm_in const char *pcExpectedRoot,
                                    dm_in const char *pcSandboxRootOpt,
                                    dm_in const char *pcParentDir, dm_in const char *pcTargetFile)
{
  dm_fs_st stFs;
  char acRealParent[BF_RULES_MNT_PATH_CAP];
  char acRealRoot[BF_RULES_MNT_PATH_CAP];
  char acRealSandbox[BF_RULES_MNT_PATH_CAP];
  int iRc = DM_OK;

  if ((NULL == pcExpectedRoot) || (NULL == pcParentDir) || (NULL == pcTargetFile) ||
      ('\0' == pcExpectedRoot[0]) || ('\0' == pcParentDir[0]) || ('\0' == pcTargetFile[0]))
  {
    return DM_INVALID;
  }
  if ((DM_TRUE == bf_rmnt__has_dotdot(pcExpectedRoot)) ||
      (DM_TRUE == bf_rmnt__has_dotdot(pcParentDir)) ||
      (DM_TRUE == bf_rmnt__has_dotdot(pcTargetFile)))
  {
    return DM_PERM;
  }
  if ((DM_TRUE == bf_rmnt__has_agy_profiles(pcExpectedRoot)) ||
      (DM_TRUE == bf_rmnt__has_agy_profiles(pcParentDir)) ||
      (DM_TRUE == bf_rmnt__has_agy_profiles(pcTargetFile)))
  {
    return DM_PERM;
  }
  if (DM_TRUE == bf_rmnt__is_symlink_or_reparse(pcParentDir))
  {
    return DM_PERM;
  }
  memset(&stFs, 0, sizeof(stFs));
  if (0 != dm_fs_lstat(NULL, &stFs, pcParentDir, NULL))
  {
    dm_fs_req_cleanup(&stFs);
    return DM_NOT_FOUND;
  }
  if (BF_RULES_MNT_MODE_DIR != (stFs.statbuf.st_mode & BF_RULES_MNT_MODE_MASK))
  {
    dm_fs_req_cleanup(&stFs);
    return DM_INVALID;
  }
  dm_fs_req_cleanup(&stFs);

  iRc = bf_rmnt__check_components_no_symlink(pcExpectedRoot, pcTargetFile);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if ((NULL != pcSandboxRootOpt) && ('\0' != pcSandboxRootOpt[0]))
  {
    iRc = bf_rmnt__check_components_no_symlink(pcSandboxRootOpt, pcTargetFile);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }

  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_lstat(NULL, &stFs, pcTargetFile, NULL))
  {
    uint32 u32Mode = (uint32)(stFs.statbuf.st_mode & BF_RULES_MNT_MODE_MASK);
    dm_fs_req_cleanup(&stFs);
    if (BF_RULES_MNT_MODE_REG != u32Mode)
    {
      return (BF_RULES_MNT_MODE_LNK == u32Mode) ? DM_PERM : DM_INVALID;
    }
  }
  else
  {
    dm_fs_req_cleanup(&stFs);
  }

  if ((DM_FALSE == bf_rmnt__realpath_norm(pcParentDir, acRealParent, sizeof(acRealParent))) ||
      (DM_FALSE == bf_rmnt__realpath_norm(pcExpectedRoot, acRealRoot, sizeof(acRealRoot))))
  {
    return DM_PERM;
  }
  if (DM_TRUE == bf_rmnt__has_agy_profiles(acRealParent))
  {
    return DM_PERM;
  }
  if (DM_FALSE == bf_rmnt__is_under_root(acRealRoot, acRealParent))
  {
    return DM_PERM;
  }
  if ((NULL != pcSandboxRootOpt) && ('\0' != pcSandboxRootOpt[0]))
  {
    if ((DM_FALSE ==
         bf_rmnt__realpath_norm(pcSandboxRootOpt, acRealSandbox, sizeof(acRealSandbox))) ||
        (DM_FALSE == bf_rmnt__is_under_root(acRealSandbox, acRealParent)))
    {
      return DM_PERM;
    }
  }
  return DM_OK;
}

/* ======================== 3. 单目标挂载与全厂商编排 ======================== */

static int bf_rmnt__mount_one_file(dm_in const char *pcVendor, dm_in const char *pcExpectedRoot,
                                   dm_in const char *pcSandboxOpt, dm_in const char *pcParentDir,
                                   dm_in const char *pcTargetFile, dm_in const char *pcContent,
                                   dm_in size_t uLen, dm_in int64 i64Rev)
{
  char *pcOld = NULL;
  size_t uOldLen = 0u;
  char *pcNew = NULL;
  size_t uNewLen = 0u;
  bool_t bChanged = DM_FALSE;
  int iRc = DM_OK;
  bf_dfx_ctx_st stDfx;

  iRc = bf_rmnt__validate_target(pcExpectedRoot, pcSandboxOpt, pcParentDir, pcTargetFile);
  if (DM_NOT_FOUND == iRc)
  {
    return DM_NOT_FOUND;
  }
  if (DM_OK != iRc)
  {
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = (DM_PERM == iRc) ? "RULES_SYMLINK_BLOCKED" : "RULES_MOUNT_SKIP";
    stDfx.i32Rc = iRc;
    BF_DFX_WARN_RL((DM_PERM == iRc) ? &g_stMntSymlinkRl : &g_stMntSkipRl, BF_DFX_RL_DEFAULT_WIN_MS,
                   5u, &stDfx, "vendor=%s rev=%lld rc=%d", pcVendor, (long long)i64Rev, iRc);
    return iRc;
  }

  iRc = dm_fs_read_file(pcTargetFile, BF_RULES_MNT_HOST_MAX_BYTES, &pcOld, &uOldLen);
  if ((DM_OK != iRc) && (DM_NOT_FOUND != iRc))
  {
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "RULES_MOUNT_SKIP";
    stDfx.i32Rc = iRc;
    BF_DFX_WARN_RL(&g_stMntSkipRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "vendor=%s rev=%lld rc=%d",
                   pcVendor, (long long)i64Rev, iRc);
    return iRc;
  }

  iRc = bf_acp_rules_merge_block(pcOld, uOldLen, pcContent, uLen, i64Rev, &pcNew, &uNewLen,
                                 &bChanged);
  if (NULL != pcOld)
  {
    dm_free(pcOld);
  }
  if (DM_OK != iRc)
  {
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "RULES_MOUNT_MALFORMED_MARKER";
    stDfx.i32Rc = iRc;
    BF_DFX_WARN_RL(&g_stMntMalformedRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "vendor=%s rev=%lld rc=%d", pcVendor, (long long)i64Rev, iRc);
    return iRc;
  }
  if (DM_FALSE == bChanged)
  {
    if (NULL != pcNew)
    {
      dm_free_tag(pcNew);
    }
    return DM_OK;
  }
  iRc = dm_fs_write_atomic(pcTargetFile, pcNew, uNewLen, 0600);
  dm_free_tag(pcNew);
  if (DM_OK != iRc)
  {
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "RULES_MOUNT_SKIP";
    stDfx.i32Rc = iRc;
    BF_DFX_WARN_RL(&g_stMntSkipRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "vendor=%s rev=%lld rc=%d",
                   pcVendor, (long long)i64Rev, iRc);
  }
  return iRc;
}

static bool_t bf_rmnt__resolve_vendor_paths(dm_in const char *pcSandboxOpt,
                                            dm_in const char *pcHomeBase,
                                            dm_in const char *pcEnvName, dm_in const char *pcSubDir,
                                            dm_in const char *pcFileName, dm_out char *pcRootOut,
                                            dm_in size_t uRootCap, dm_out char *pcDirOut,
                                            dm_in size_t uDirCap, dm_out char *pcFileOut,
                                            dm_in size_t uFileCap)
{
  char acP1[BF_RULES_MNT_PATH_CAP];
  bool_t bUseP1 = DM_FALSE;
  int iN = 0;

  if (DM_TRUE == bf_env_get(pcEnvName, acP1, sizeof(acP1)))
  {
    if ((NULL != pcSandboxOpt) && ('\0' != pcSandboxOpt[0]))
    {
      bUseP1 = bf_rmnt__is_under_root(pcSandboxOpt, acP1);
    }
    else
    {
      bUseP1 = DM_TRUE;
    }
  }
  if (DM_TRUE == bUseP1)
  {
    bf_str_copy(pcRootOut, uRootCap, acP1);
    bf_str_copy(pcDirOut, uDirCap, acP1);
  }
  else
  {
    if ((NULL == pcHomeBase) || ('\0' == pcHomeBase[0]))
    {
      return DM_FALSE;
    }
    bf_str_copy(pcRootOut, uRootCap, pcHomeBase);
    iN = snprintf(pcDirOut, uDirCap, "%s/%s", pcHomeBase, pcSubDir);
    if ((iN <= 0) || ((size_t)iN >= uDirCap))
    {
      return DM_FALSE;
    }
  }
  iN = snprintf(pcFileOut, uFileCap, "%s/%s", pcDirOut, pcFileName);
  return ((iN > 0) && ((size_t)iN < uFileCap)) ? DM_TRUE : DM_FALSE;
}

static void bf_rmnt__try_optional_appdata_rules(dm_in const char *pcVendor,
                                                dm_in const char *pcSandboxOpt,
                                                dm_in const char *pcContent, dm_in size_t uLen,
                                                dm_in int64 i64Rev)
{
  char acAppData[BF_RULES_MNT_PATH_CAP];
  char acRulesDir[BF_RULES_MNT_PATH_CAP];
  char acTarget[BF_RULES_MNT_PATH_CAP];
  int iN = 0;

  if (DM_TRUE != bf_env_get("ANTIGRAVITY_APP_DATA_DIR", acAppData, sizeof(acAppData)))
  {
    return;
  }
  if ((NULL != pcSandboxOpt) && ('\0' != pcSandboxOpt[0]) &&
      (DM_FALSE == bf_rmnt__is_under_root(pcSandboxOpt, acAppData)))
  {
    return;
  }
  iN = snprintf(acRulesDir, sizeof(acRulesDir), "%s/rules", acAppData);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acRulesDir)))
  {
    return;
  }
  iN = snprintf(acTarget, sizeof(acTarget), "%s/botflow_global.md", acRulesDir);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acTarget)))
  {
    return;
  }
  (void)bf_rmnt__mount_one_file(pcVendor, acAppData, pcSandboxOpt, acRulesDir, acTarget, pcContent,
                                uLen, i64Rev);
}

void bf_acp_rules_mount_apply(dm_in const char *pcContent, dm_in size_t uLen, dm_in int64 i64Rev,
                              dm_io void *pvUser)
{
  char acSandboxBuf[BF_RULES_MNT_PATH_CAP];
  char acHomeBuf[BF_RULES_MNT_PATH_CAP];
  const char *pcSandbox = NULL;
  const char *pcHome = NULL;
  uint32 u32I = 0u;
  (void)pvUser;

  if (DM_TRUE == bf_env_get("BOTFLOW_RULES_MOUNT_ROOT", acSandboxBuf, sizeof(acSandboxBuf)))
  {
    pcSandbox = acSandboxBuf;
    pcHome = acSandboxBuf;
  }
  else if ((DM_TRUE == bf_env_get("HOME", acHomeBuf, sizeof(acHomeBuf))) ||
           (DM_TRUE == bf_env_get("USERPROFILE", acHomeBuf, sizeof(acHomeBuf))))
  {
    pcHome = acHomeBuf;
  }

  for (u32I = 0u; u32I < BF_VENDOR_HARNESS_COUNT; u32I++)
  {
    const bf_vendor_harness_caps_st *pstHC = &g_astBfVendorHarnessCaps[u32I];
    uint32 u32Slot = pstHC->stRulesMount.u32MountOrder;
    char acRoot[BF_RULES_MNT_PATH_CAP];
    char acDir[BF_RULES_MNT_PATH_CAP];
    char acFile[BF_RULES_MNT_PATH_CAP];
    int iRc = DM_NOT_FOUND;

    if ((DM_TRUE != pstHC->stRulesMount.bEnabled) || (u32Slot >= 3u))
    {
      continue;
    }
    if (DM_TRUE == bf_rmnt__resolve_vendor_paths(
                       pcSandbox, pcHome, pstHC->stRulesMount.pcEnvVar,
                       pstHC->stRulesMount.pcSubDir, pstHC->stRulesMount.pcFileName, acRoot,
                       sizeof(acRoot), acDir, sizeof(acDir), acFile, sizeof(acFile)))
    {
      iRc = bf_rmnt__mount_one_file(pstHC->pcVendorID, acRoot, pcSandbox, acDir, acFile, pcContent,
                                    uLen, i64Rev);
    }
    if (DM_OK == iRc)
    {
      bf_rmnt__cache_set(u32Slot, pstHC->pcVendorID, "mounted", i64Rev, 0);
    }
    else if (DM_NOT_FOUND == iRc)
    {
      bf_rmnt__cache_set(u32Slot, pstHC->pcVendorID, "skipped_missing_dir", i64Rev, 0);
    }
    else
    {
      bf_rmnt__cache_set(u32Slot, pstHC->pcVendorID, "error", i64Rev, (int32)iRc);
    }
    if (DM_TRUE == pstHC->stRulesMount.bOptionalAppDataRules)
    {
      bf_rmnt__try_optional_appdata_rules(pstHC->pcVendorID, pcSandbox, pcContent, uLen, i64Rev);
    }
  }
}

uint32 bf_acp_rules_mount_get_status(dm_out bf_chat_rules_mount_stat_st *pastOut,
                                     dm_in uint32 u32Cap, dm_io void *pvUser)
{
  uint32 u32N = 0u;
  uint32 u32I = 0u;
  (void)pvUser;

  if ((NULL == pastOut) || (0u == u32Cap))
  {
    return 0u;
  }
  bf_rmnt__mu_ensure();
  dm_mutex_lock(&g_stMntMu);
  bf_rmnt__cache_init_defaults();
  u32N = (u32Cap < 3u) ? u32Cap : 3u;
  for (u32I = 0u; u32I < u32N; u32I++)
  {
    pastOut[u32I] = g_astMntCache[u32I];
  }
  dm_mutex_unlock(&g_stMntMu);
  return u32N;
}

static void bf_rmnt__probe_one_host(dm_in const char *pcExpectedRoot,
                                    dm_in const char *pcSandboxOpt, dm_in const char *pcParentDir,
                                    dm_in const char *pcTargetFile,
                                    dm_out bf_rules_host_tel_st *pstTel)
{
  char *pcOld = NULL;
  size_t uOldLen = 0u;
  bf_rules_scan_res_st stScan;

  memset(pstTel, 0, sizeof(*pstTel));
  if (DM_OK != bf_rmnt__validate_target(pcExpectedRoot, pcSandboxOpt, pcParentDir, pcTargetFile))
  {
    return;
  }
  if (DM_OK != dm_fs_read_file(pcTargetFile, BF_RULES_MNT_HOST_MAX_BYTES, &pcOld, &uOldLen))
  {
    return;
  }
  pstTel->bHostExists = DM_TRUE;
  pstTel->u64HostBytes = (uint64)uOldLen;
  if ((NULL != pcOld) && (uOldLen > 0u))
  {
    size_t uBom = ((uOldLen >= 3u) && (0xEFu == (uint8)pcOld[0]) && (0xBBu == (uint8)pcOld[1]) &&
                   (0xBFu == (uint8)pcOld[2]))
                      ? 3u
                      : 0u;
    if ((DM_OK == bf_rmnt__scan_markers(pcOld, uBom, uOldLen, &stScan)) &&
        (stScan.u32BeginCnt > 0u))
    {
      pstTel->bHasBotflowMarker = DM_TRUE;
    }
    pstTel->bHasDaoMarker = bf_rmnt__has_dao_block(pcOld, uOldLen);
  }
  if (NULL != pcOld)
  {
    dm_free(pcOld);
  }
}

static void bf_rmnt__probe_all_hosts_readonly(void)
{
  char acSandboxBuf[BF_RULES_MNT_PATH_CAP];
  char acHomeBuf[BF_RULES_MNT_PATH_CAP];
  const char *pcSandbox = NULL;
  const char *pcHome = NULL;
  uint32 u32I = 0u;

  if (DM_TRUE == bf_env_get("BOTFLOW_RULES_MOUNT_ROOT", acSandboxBuf, sizeof(acSandboxBuf)))
  {
    pcSandbox = acSandboxBuf;
    pcHome = acSandboxBuf;
  }
  else if ((DM_TRUE == bf_env_get("HOME", acHomeBuf, sizeof(acHomeBuf))) ||
           (DM_TRUE == bf_env_get("USERPROFILE", acHomeBuf, sizeof(acHomeBuf))))
  {
    pcHome = acHomeBuf;
  }
  for (u32I = 0u; u32I < BF_VENDOR_HARNESS_COUNT; u32I++)
  {
    const bf_vendor_harness_caps_st *pstHC = &g_astBfVendorHarnessCaps[u32I];
    uint32 u32Slot = pstHC->stRulesMount.u32MountOrder;
    char acRoot[BF_RULES_MNT_PATH_CAP];
    char acDir[BF_RULES_MNT_PATH_CAP];
    char acFile[BF_RULES_MNT_PATH_CAP];
    bf_rules_host_tel_st stTel;

    if ((DM_TRUE != pstHC->stRulesMount.bEnabled) || (u32Slot >= 3u))
    {
      continue;
    }
    memset(&stTel, 0, sizeof(stTel));
    if (DM_TRUE == bf_rmnt__resolve_vendor_paths(
                       pcSandbox, pcHome, pstHC->stRulesMount.pcEnvVar,
                       pstHC->stRulesMount.pcSubDir, pstHC->stRulesMount.pcFileName, acRoot,
                       sizeof(acRoot), acDir, sizeof(acDir), acFile, sizeof(acFile)))
    {
      bf_rmnt__probe_one_host(acRoot, pcSandbox, acDir, acFile, &stTel);
    }
    /* BF-878: agy 若 ~/.gemini/AGENTS.md 不存在，只读回退探测
     * ~/.gemini/config/plugins/dao/rules/AGENTS.md */
    if ((DM_FALSE == stTel.bHostExists) && (0 == strcmp(pstHC->pcVendorID, "agy")) &&
        (NULL != pcHome) && ('\0' != pcHome[0]))
    {
      char acDaoDir[BF_RULES_MNT_PATH_CAP];
      char acDaoFile[BF_RULES_MNT_PATH_CAP];
      if ((snprintf(acDaoDir, sizeof(acDaoDir), "%s/.gemini/config/plugins/dao/rules", pcHome) >
           0) &&
          (snprintf(acDaoFile, sizeof(acDaoFile), "%s/AGENTS.md", acDaoDir) > 0))
      {
        bf_rmnt__probe_one_host(pcHome, pcSandbox, acDaoDir, acDaoFile, &stTel);
      }
    }
    bf_rmnt__host_tel_set(u32Slot, &stTel);
  }
}

int bf_acp_rules_mount_rpc_telemetry(dm_in bf_acp_rpc_done_cb pfDone, dm_io void *pvDoneUser)
{
  bf_chat_rules_mount_stat_st astSt[3];
  bf_rules_host_tel_st astTel[3];
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  bf_rmnt__probe_all_hosts_readonly();
  bf_rmnt__mu_ensure();
  dm_mutex_lock(&g_stMntMu);
  bf_rmnt__cache_init_defaults();
  for (u32I = 0u; u32I < 3u; u32I++)
  {
    astSt[u32I] = g_astMntCache[u32I];
    astTel[u32I] = g_astMntHost[u32I];
  }
  dm_mutex_unlock(&g_stMntMu);

  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < 3u); u32I++)
  {
    char acTail[192];
    if (u32I > 0u)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"vendor\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, astSt[u32I].acVendor);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"status\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, astSt[u32I].acStatus);
    (void)snprintf(acTail, sizeof(acTail),
                   ",\"rev\":%lld,\"host_exists\":%s,\"host_bytes\":%llu,"
                   "\"has_botflow_marker\":%s,\"has_dao_marker\":%s}",
                   (long long)astSt[u32I].i64Rev,
                   (DM_TRUE == astTel[u32I].bHostExists) ? "true" : "false",
                   (unsigned long long)astTel[u32I].u64HostBytes,
                   (DM_TRUE == astTel[u32I].bHasBotflowMarker) ? "true" : "false",
                   (DM_TRUE == astTel[u32I].bHasDaoMarker) ? "true" : "false");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acTail);
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]");

  if (NULL != pfDone)
  {
    if ((DM_OK == iRc) && (NULL != pcBuf))
    {
      pfDone(DM_OK, pcBuf, uLen, pvDoneUser);
    }
    else
    {
      pfDone(DM_ALLOC, "[]", 2u, pvDoneUser);
    }
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
  return iRc;
}

void bf_acp_rules_mount_reset(void)
{
  if (DM_TRUE == g_bMntMuInit)
  {
    dm_mutex_lock(&g_stMntMu);
    memset(g_astMntCache, 0, sizeof(g_astMntCache));
    memset(g_astMntHost, 0, sizeof(g_astMntHost));
    g_bMntCacheReady = DM_FALSE;
    dm_mutex_unlock(&g_stMntMu);
    dm_mutex_destroy(&g_stMntMu);
    g_bMntMuInit = DM_FALSE;
  }
  memset(&g_stMntSkipRl, 0, sizeof(g_stMntSkipRl));
  memset(&g_stMntMalformedRl, 0, sizeof(g_stMntMalformedRl));
  memset(&g_stMntSymlinkRl, 0, sizeof(g_stMntSymlinkRl));
}
