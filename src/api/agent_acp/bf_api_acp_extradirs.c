/**
 ******************************************************************************
 * @file    bf_api_acp_extradirs.c
 * @brief   BF-668 extraDirs 去重缓存（git commondir / AGENTS.md+GEMINI.md 摘要）与
 *          Runner 附加目录收集（自 bf_api_acp_recovery.c 拆出保持单域内聚）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.edir"

#include "bf_api_acp_priv.h"
#include "common/bf_dfx_log.h"

#include <dm/fs_util.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

#define BF_ACP_EDIR_CACHE_CAP 32u
#define BF_ACP_EDIR_CACHE_TTL_MS 30000ULL
#define BF_ACP_EDIR_RULES_MAX_BYTES (256u * 1024u)

typedef struct bf_acp_stat_fp
{
  bool_t bExists;
  uint64 u64Mode;
  int64 i64MtimeSec;
  int64 i64MtimeNsec;
  uint64 u64Size;
} bf_acp_stat_fp_st;

typedef struct bf_acp_edir_probe
{
  bool_t bUsed;
  uint64 u64CheckedMonoMs;
  char acDirNorm[BF_WS_PATH_CAP];
  bf_acp_stat_fp_st astFp[3];
  char acCommonDirNorm[BF_WS_PATH_CAP];
  bool_t bHasRulesDigest;
  uint8 au8RulesSha256[DM_SHA256_DIGEST_SIZE];
} bf_acp_edir_probe_st;

static bf_dfx_rl_bucket_st g_stAcpExtraDirDedupRlBkt;
static bf_acp_edir_probe_st s_astEdirCache[BF_ACP_EDIR_CACHE_CAP];
static uint32 s_u32EdirCacheEpoch = 0u;
static uint32 s_u32EdirCacheNextEvict = 0u;

void bf_acp_extradirs_reset_cache(void)
{
  memset(s_astEdirCache, 0, sizeof(s_astEdirCache));
  s_u32EdirCacheEpoch = g_stAcpMgr.u32MgrEpoch;
  s_u32EdirCacheNextEvict = 0u;
}

static bool_t bf_acp__is_drive_prefix(dm_in const char *pcP)
{
  return ((NULL != pcP) &&
          (((pcP[0] >= 'a') && (pcP[0] <= 'z')) || ((pcP[0] >= 'A') && (pcP[0] <= 'Z'))) &&
          (':' == pcP[1]) && (('/' == pcP[2]) || ('\\' == pcP[2])))
             ? DM_TRUE
             : DM_FALSE;
}

static void bf_acp__path_norm(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[BF_WS_PATH_CAP];
  size_t auSegS[64], auSegL[64];
  uint32 u32SegCnt = 0u;
  size_t uPrefixLen = 0u, uLen = 0u, uI = 0u, uOut = 0u;
  dm_fs_st stReal;

  if ((NULL == pcOut) || (0u == uCap))
    return;
  pcOut[0] = '\0';
  if ((NULL == pcIn) || ('\0' == pcIn[0]))
    return;
  memset(&stReal, 0, sizeof(stReal));
  if ((0 == dm_fs_realpath(NULL, &stReal, pcIn, NULL)) && (NULL != stReal.ptr))
    bf_acp__copy_str(acTmp, sizeof(acTmp), (const char *)stReal.ptr);
  else
    bf_acp__copy_str(acTmp, sizeof(acTmp), pcIn);
  dm_fs_req_cleanup(&stReal);
  uLen = strlen(acTmp);
  for (uI = 0u; uI < uLen; uI++)
  {
    if ('\\' == acTmp[uI])
      acTmp[uI] = '/';
  }
  if ((uLen >= 3u) && (DM_TRUE == bf_acp__is_drive_prefix(acTmp)))
  {
    if ((acTmp[0] >= 'A') && (acTmp[0] <= 'Z'))
      acTmp[0] = (char)(acTmp[0] - 'A' + 'a');
    uPrefixLen = 3u;
  }
  else if ('/' == acTmp[0])
    uPrefixLen = 1u;
  for (uI = uPrefixLen; uI < uLen;)
  {
    size_t uS = 0u;
    size_t uL = 0u;
    while ((uI < uLen) && ('/' == acTmp[uI]))
      uI++;
    if (uI >= uLen)
      break;
    uS = uI;
    while ((uI < uLen) && ('/' != acTmp[uI]))
      uI++;
    uL = uI - uS;
    if ((1u == uL) && ('.' == acTmp[uS]))
      continue;
    if ((2u == uL) && ('.' == acTmp[uS]) && ('.' == acTmp[uS + 1u]))
    {
      if (u32SegCnt > 0u)
        u32SegCnt--;
      continue;
    }
    if (u32SegCnt < 64u)
    {
      auSegS[u32SegCnt] = uS;
      auSegL[u32SegCnt++] = uL;
    }
  }
  if ((uPrefixLen > 0u) && (uPrefixLen < uCap))
  {
    memcpy(pcOut, acTmp, uPrefixLen);
    uOut = uPrefixLen;
  }
  for (uI = 0u; uI < (size_t)u32SegCnt; uI++)
  {
    if ((uOut > uPrefixLen) && (uOut + 1u < uCap))
      pcOut[uOut++] = '/';
    if (uOut + auSegL[uI] < uCap)
    {
      memcpy(pcOut + uOut, acTmp + auSegS[uI], auSegL[uI]);
      uOut += auSegL[uI];
    }
  }
  pcOut[uOut] = '\0';
}

static void bf_acp__path_join_norm(dm_in const char *pcBaseDir, dm_in const char *pcRelOrAbs,
                                   dm_out char *pcOut, dm_in size_t uCap)
{
  char acRaw[BF_WS_PATH_CAP * 2u];
  bool_t bAbs = ((NULL != pcRelOrAbs) && (('/' == pcRelOrAbs[0]) || ('\\' == pcRelOrAbs[0]) ||
                                          (DM_TRUE == bf_acp__is_drive_prefix(pcRelOrAbs))))
                    ? DM_TRUE
                    : DM_FALSE;

  if ((NULL == pcOut) || (0u == uCap))
    return;
  pcOut[0] = '\0';
  if ((NULL == pcRelOrAbs) || ('\0' == pcRelOrAbs[0]))
    return;
  if ((DM_TRUE == bAbs) || (NULL == pcBaseDir) || ('\0' == pcBaseDir[0]))
  {
    bf_acp__path_norm(pcRelOrAbs, pcOut, uCap);
    return;
  }
  (void)snprintf(acRaw, sizeof(acRaw), "%s/%s", pcBaseDir, pcRelOrAbs);
  bf_acp__path_norm(acRaw, pcOut, uCap);
}

static int bf_acp__stat_mode_mtime(dm_in const char *pcPath, dm_out bf_acp_stat_fp_st *pstFpOut)
{
  dm_fs_st stFs;
  int iRc = -1;

  memset(pstFpOut, 0, sizeof(*pstFpOut));
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_NOT_FOUND;
  memset(&stFs, 0, sizeof(stFs));
  iRc = dm_fs_stat(NULL, &stFs, pcPath, NULL);
  if (iRc >= 0)
  {
    const dm_stat_st *pstS = dm_fs_get_statbuf(&stFs);
    pstFpOut->bExists = DM_TRUE;
    pstFpOut->u64Mode = (uint64)pstS->st_mode;
    pstFpOut->i64MtimeSec = (int64)pstS->st_mtim.tv_sec;
    pstFpOut->i64MtimeNsec = (int64)pstS->st_mtim.tv_nsec;
    pstFpOut->u64Size = (uint64)pstS->st_size;
  }
  dm_fs_req_cleanup(&stFs);
  return (iRc >= 0) ? DM_OK : DM_NOT_FOUND;
}

static bool_t bf_acp__fp_eq(dm_in const bf_acp_stat_fp_st *pstA,
                            dm_in const bf_acp_stat_fp_st *pstB)
{
  return ((pstA->bExists == pstB->bExists) && (pstA->u64Mode == pstB->u64Mode) &&
          (pstA->i64MtimeSec == pstB->i64MtimeSec) && (pstA->i64MtimeNsec == pstB->i64MtimeNsec) &&
          (pstA->u64Size == pstB->u64Size))
             ? DM_TRUE
             : DM_FALSE;
}

static void bf_acp__trim_line(dm_io char *pcStr)
{
  char *pcNl = (NULL != pcStr) ? strchr(pcStr, '\n') : NULL;
  size_t uL = 0u;
  if (NULL != pcNl)
    *pcNl = '\0';
  uL = (NULL != pcStr) ? strlen(pcStr) : 0u;
  while ((uL > 0u) &&
         (('\r' == pcStr[uL - 1u]) || (' ' == pcStr[uL - 1u]) || ('\t' == pcStr[uL - 1u])))
    pcStr[--uL] = '\0';
}

static void bf_acp__resolve_git_common_dir(dm_in const char *pcDirNorm,
                                           dm_in const bf_acp_stat_fp_st *pstGitFp,
                                           dm_out char *pcCommonOut, dm_in size_t uCap)
{
  char acPath[BF_WS_PATH_CAP + 24u];
  char acGitDirNorm[BF_WS_PATH_CAP];
  char *pcBuf = NULL;
  size_t uLen = 0u;

  pcCommonOut[0] = '\0';
  if (DM_FALSE == pstGitFp->bExists)
    return;
  if (0040000u == (pstGitFp->u64Mode & 0170000u))
  {
    bf_acp__path_join_norm(pcDirNorm, ".git", pcCommonOut, uCap);
    return;
  }
  if (0100000u != (pstGitFp->u64Mode & 0170000u))
    return;
  (void)snprintf(acPath, sizeof(acPath), "%s/.git", pcDirNorm);
  if ((DM_OK != dm_fs_read_file(acPath, 4096u, &pcBuf, &uLen)) || (NULL == pcBuf))
    return;
  bf_acp__trim_line(pcBuf);
  if (0 == strncmp(pcBuf, "gitdir:", 7u))
  {
    const char *pcP = pcBuf + 7u;
    while ((' ' == *pcP) || ('\t' == *pcP))
      pcP++;
    bf_acp__path_join_norm(pcDirNorm, pcP, acGitDirNorm, sizeof(acGitDirNorm));
  }
  else
    acGitDirNorm[0] = '\0';
  dm_free(pcBuf);
  if ('\0' == acGitDirNorm[0])
    return;
  (void)snprintf(acPath, sizeof(acPath), "%s/commondir", acGitDirNorm);
  pcBuf = NULL;
  if ((DM_OK == dm_fs_read_file(acPath, 1024u, &pcBuf, &uLen)) && (NULL != pcBuf))
  {
    bf_acp__trim_line(pcBuf);
    if ('\0' != pcBuf[0])
      bf_acp__path_join_norm(acGitDirNorm, pcBuf, pcCommonOut, uCap);
    dm_free(pcBuf);
  }
  if ('\0' == pcCommonOut[0])
    bf_acp__copy_str(pcCommonOut, uCap, acGitDirNorm);
}

static void bf_acp__dir_rules_digest(dm_in const char *pcDirNorm,
                                     dm_in const bf_acp_stat_fp_st *pstAgentsFp,
                                     dm_in const bf_acp_stat_fp_st *pstGeminiFp,
                                     dm_out bool_t *pbHasDigest,
                                     dm_out uint8 au8Sha256[DM_SHA256_DIGEST_SIZE])
{
  static const char *const s_apcNames[2] = {"AGENTS.md", "GEMINI.md"};
  static const char *const s_apcTags[2] = {"AGENTS:", "\0GEMINI:"};
  static const size_t s_auTagLens[2] = {7u, 8u};
  const bf_acp_stat_fp_st *apstFps[2] = {pstAgentsFp, pstGeminiFp};
  dm_sha256_ctx_t stSha;
  bool_t bAny = DM_FALSE;
  uint32 u32I = 0u;

  *pbHasDigest = DM_FALSE;
  memset(au8Sha256, 0, DM_SHA256_DIGEST_SIZE);
  dm_sha256_init(&stSha);
  for (u32I = 0u; u32I < 2u; u32I++)
  {
    (void)dm_sha256_update(&stSha, s_apcTags[u32I], s_auTagLens[u32I]);
    if ((DM_TRUE == apstFps[u32I]->bExists) && (0100000u == (apstFps[u32I]->u64Mode & 0170000u)) &&
        (apstFps[u32I]->u64Size > 0u))
    {
      char acPath[BF_WS_PATH_CAP + 24u];
      char *pcBuf = NULL;
      size_t uLen = 0u;
      (void)snprintf(acPath, sizeof(acPath), "%s/%s", pcDirNorm, s_apcNames[u32I]);
      if ((DM_OK == dm_fs_read_file(acPath, BF_ACP_EDIR_RULES_MAX_BYTES, &pcBuf, &uLen)) &&
          (NULL != pcBuf))
      {
        if (uLen > 0u)
        {
          (void)dm_sha256_update(&stSha, pcBuf, uLen);
          bAny = DM_TRUE;
        }
        dm_free(pcBuf);
      }
    }
  }
  if (DM_TRUE == bAny)
  {
    (void)dm_sha256_final(&stSha, au8Sha256);
    *pbHasDigest = DM_TRUE;
  }
}

static const bf_acp_edir_probe_st *bf_acp__edir_probe_cached(dm_in const char *pcDir,
                                                             dm_in uint32 u32PinnedMask)
{
  static const char *const s_apcSub[3] = {".git", "AGENTS.md", "GEMINI.md"};
  char acNorm[BF_WS_PATH_CAP], acSub[BF_WS_PATH_CAP + 24u];
  bf_acp_stat_fp_st stDirFp, astFp[3];
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint32 u32I = 0u;
  bf_acp_edir_probe_st *pstSlot = NULL;

  if (s_u32EdirCacheEpoch != g_stAcpMgr.u32MgrEpoch)
  {
    memset(s_astEdirCache, 0, sizeof(s_astEdirCache));
    s_u32EdirCacheEpoch = g_stAcpMgr.u32MgrEpoch;
    s_u32EdirCacheNextEvict = 0u;
  }
  bf_acp__path_norm(pcDir, acNorm, sizeof(acNorm));
  if ('\0' == acNorm[0])
    return NULL;
  (void)bf_acp__stat_mode_mtime(acNorm, &stDirFp);
  if ((DM_FALSE == stDirFp.bExists) || (0040000u != (stDirFp.u64Mode & 0170000u)))
    return NULL;
  for (u32I = 0u; u32I < 3u; u32I++)
  {
    (void)snprintf(acSub, sizeof(acSub), "%s/%s", acNorm, s_apcSub[u32I]);
    (void)bf_acp__stat_mode_mtime(acSub, &astFp[u32I]);
  }
  for (u32I = 0u; u32I < BF_ACP_EDIR_CACHE_CAP; u32I++)
  {
    bf_acp_edir_probe_st *pstE = &s_astEdirCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acDirNorm, acNorm)))
    {
      pstSlot = pstE;
      if (((u64Now - pstE->u64CheckedMonoMs) <= BF_ACP_EDIR_CACHE_TTL_MS) &&
          (DM_TRUE == bf_acp__fp_eq(&pstE->astFp[0], &astFp[0])) &&
          (DM_TRUE == bf_acp__fp_eq(&pstE->astFp[1], &astFp[1])) &&
          (DM_TRUE == bf_acp__fp_eq(&pstE->astFp[2], &astFp[2])))
        return pstE;
      break;
    }
    if ((NULL == pstSlot) && (DM_FALSE == pstE->bUsed))
      pstSlot = pstE;
  }
  if (NULL == pstSlot)
  {
    for (u32I = 0u; u32I < BF_ACP_EDIR_CACHE_CAP; u32I++)
    {
      uint32 u32Idx = (s_u32EdirCacheNextEvict++) % BF_ACP_EDIR_CACHE_CAP;
      if (0u == (u32PinnedMask & (1u << u32Idx)))
      {
        pstSlot = &s_astEdirCache[u32Idx];
        break;
      }
    }
    if (NULL == pstSlot)
      return NULL;
  }
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u64CheckedMonoMs = u64Now;
  bf_acp__copy_str(pstSlot->acDirNorm, sizeof(pstSlot->acDirNorm), acNorm);
  memcpy(pstSlot->astFp, astFp, sizeof(astFp));
  bf_acp__resolve_git_common_dir(acNorm, &astFp[0], pstSlot->acCommonDirNorm,
                                 sizeof(pstSlot->acCommonDirNorm));
  bf_acp__dir_rules_digest(acNorm, &astFp[1], &astFp[2], &pstSlot->bHasRulesDigest,
                           pstSlot->au8RulesSha256);
  return pstSlot;
}

static bool_t bf_acp__edir_is_dup_of(dm_in const bf_acp_edir_probe_st *pstA,
                                     dm_in const bf_acp_edir_probe_st *pstB)
{
  if ((NULL == pstA) || (NULL == pstB))
    return DM_FALSE;
  return ((0 == strcmp(pstA->acDirNorm, pstB->acDirNorm)) ||
          (('\0' != pstA->acCommonDirNorm[0]) &&
           (0 == strcmp(pstA->acCommonDirNorm, pstB->acCommonDirNorm))) ||
          ((DM_TRUE == pstA->bHasRulesDigest) && (DM_TRUE == pstB->bHasRulesDigest) &&
           (0 == memcmp(pstA->au8RulesSha256, pstB->au8RulesSha256, DM_SHA256_DIGEST_SIZE))))
             ? DM_TRUE
             : DM_FALSE;
}

static void
bf_acp__extra_dir_append_unique(dm_in const char *pcCwd, dm_in const char *pcPath,
                                dm_io char aacExtra[BF_ACP_EXTRA_DIRS_MAX][BF_WS_PATH_CAP],
                                dm_io const char *apcPtrs[BF_ACP_EXTRA_DIRS_MAX],
                                dm_io uint32 *pu32Cnt)
{
  char acDir[BF_WS_PATH_CAP];
  uint32 u32K = 0u;

  if ((NULL == pu32Cnt) || (*pu32Cnt >= BF_ACP_EXTRA_DIRS_MAX) ||
      (DM_FALSE == bf_acp__extract_parent_dir(pcPath, acDir, sizeof(acDir))) ||
      (DM_TRUE == bf_acp__path_has_dotdot_segment(acDir)))
  {
    return;
  }
  if (((NULL != pcCwd) && (DM_TRUE == bf_acp__path_is_same_or_under(pcCwd, acDir))) ||
      (DM_TRUE == bf_acp__path_is_under_managed_roots(acDir)))
  {
    return;
  }
  for (u32K = 0u; u32K < *pu32Cnt; u32K++)
  {
    if (DM_TRUE == bf_acp__path_is_same_or_under(aacExtra[u32K], acDir))
    {
      return;
    }
  }
  bf_acp__copy_str(aacExtra[*pu32Cnt], sizeof(aacExtra[0]), acDir);
  apcPtrs[*pu32Cnt] = aacExtra[*pu32Cnt];
  (*pu32Cnt)++;
}

uint32
bf_acp__collect_runner_extra_dirs(dm_in const bf_acp_turn_runner_st *pstRun,
                                  dm_out char aacExtra[BF_ACP_EXTRA_DIRS_MAX][BF_WS_PATH_CAP],
                                  dm_out const char *apcPtrs[BF_ACP_EXTRA_DIRS_MAX])
{
  char aacRaw[BF_WS_EXTRA_DIR_MAX][BF_WS_PATH_CAP];
  const bf_acp_edir_probe_st *apstKept[BF_ACP_EXTRA_DIRS_MAX + 1u];
  uint32 u32RawCnt = 0u, u32Cnt = 0u, u32KeptFpCnt = 0u, u32PinnedMask = 0u;
  uint32 u32SkippedDup = 0u, u32SkippedMissing = 0u, u32I = 0u, u32ACnt = 0u;
  bf_acp_attach_item_st *pastAtts = NULL;

  memset(aacExtra, 0, sizeof(char) * BF_ACP_EXTRA_DIRS_MAX * BF_WS_PATH_CAP);
  memset(apcPtrs, 0, sizeof(const char *) * BF_ACP_EXTRA_DIRS_MAX);
  memset(aacRaw, 0, sizeof(aacRaw));
  memset((void *)apstKept, 0, sizeof(apstKept));

  if ('\0' != pstRun->acCwd[0])
  {
    const bf_acp_edir_probe_st *pstCwdP = bf_acp__edir_probe_cached(pstRun->acCwd, 0u);
    if (NULL != pstCwdP)
    {
      apstKept[u32KeptFpCnt++] = pstCwdP;
      u32PinnedMask |= (1u << (uint32)(pstCwdP - s_astEdirCache));
    }
  }
  if (DM_OK == bf_ws_list_extra_dirs(pstRun->i64BotID, pstRun->acDeviceID, aacRaw, &u32RawCnt))
  {
    if (u32RawCnt > BF_WS_EXTRA_DIR_MAX)
      u32RawCnt = BF_WS_EXTRA_DIR_MAX;
    for (u32I = 0u; (u32I < u32RawCnt) && (u32Cnt < BF_ACP_EXTRA_DIRS_MAX); u32I++)
    {
      const bf_acp_edir_probe_st *pstCand = bf_acp__edir_probe_cached(aacRaw[u32I], u32PinnedMask);
      bool_t bDup = DM_FALSE;
      uint32 u32K = 0u;
      if (NULL == pstCand)
      {
        u32SkippedMissing++;
        continue;
      }
      for (u32K = 0u; (u32K < u32KeptFpCnt) && (DM_FALSE == bDup); u32K++)
        bDup = bf_acp__edir_is_dup_of(pstCand, apstKept[u32K]);
      if (DM_TRUE == bDup)
      {
        u32SkippedDup++;
        continue;
      }
      bf_acp__copy_str(aacExtra[u32Cnt], sizeof(aacExtra[0]), aacRaw[u32I]);
      apcPtrs[u32Cnt] = aacExtra[u32Cnt];
      u32Cnt++;
      if (u32KeptFpCnt < (uint32)ARRAY_SIZE(apstKept))
      {
        apstKept[u32KeptFpCnt++] = pstCand;
        u32PinnedMask |= (1u << (uint32)(pstCand - s_astEdirCache));
      }
    }
  }
  if ((u32SkippedDup + u32SkippedMissing) > 0u)
  {
    bf_dfx_ctx_st stDfx = {0};
    stDfx.pcOp = "EXTRADIR_DEDUP";
    stDfx.i64ConvID = pstRun->i64ConvID;
    stDfx.i64BotID = pstRun->i64BotID;
    stDfx.i64TurnID = pstRun->i64TurnID;
    BF_DFX_INFO_RL(&g_stAcpExtraDirDedupRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                   "kept=%u skipped_dup=%u skipped_missing=%u", (unsigned)u32Cnt,
                   (unsigned)u32SkippedDup, (unsigned)u32SkippedMissing);
  }
  if ((NULL == pstRun->pcDedupAttachJson) || (pstRun->uDedupAttachLen <= 2u) ||
      (u32Cnt >= BF_ACP_EXTRA_DIRS_MAX))
    return u32Cnt;
  pastAtts = (bf_acp_attach_item_st *)dm_calloc_tag(BF_ACP_ATTACH_MAX, sizeof(*pastAtts),
                                                    DM_MEM_TAG_SCENARIO);
  if (NULL == pastAtts)
    return u32Cnt;
  u32ACnt = bf_acp__parse_dedup_attachments(pstRun->pcDedupAttachJson, pastAtts, BF_ACP_ATTACH_MAX);
  for (u32I = 0u; (u32I < u32ACnt) && (u32Cnt < BF_ACP_EXTRA_DIRS_MAX); u32I++)
  {
    bf_acp__extra_dir_append_unique(pstRun->acCwd, pastAtts[u32I].acPath, aacExtra, apcPtrs,
                                    &u32Cnt);
  }
  dm_free_tag(pastAtts);
  return u32Cnt;
}
