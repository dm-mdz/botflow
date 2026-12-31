/**
 ******************************************************************************
 * @file    bf_acp_adapter_codex.c
 * @brief   BF-693 / BF-687 Layer-3 Codex App-Server Adapter:
 *          nested sessions/YYYY/MM/DD/rollout-*-<threadId>.jsonl lookup,
 *          native modelContextWindow vs fallback separation, and
 *          compaction_zero_tokens_is_unknown policy guard (pure DM FS, 0 OS macros).
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.adapter.codex"

#include "bf_acp_adapter.h"
#include "common/bf_common_util.h"

#include <dm/fs_util.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_CODEX_DATE_SCAN_MAX 32u

static bool_t bf_codex__path_exists(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_FALSE;
  memset(&stFs, 0, sizeof(stFs));
  bOk = (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL)) ? DM_TRUE : DM_FALSE;
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

static bool_t bf_codex__is_digits_len(dm_in const char *pcName, dm_in size_t uExpectedLen)
{
  size_t uI = 0u;

  if ((NULL == pcName) || (strlen(pcName) != uExpectedLen))
    return DM_FALSE;
  for (uI = 0u; uI < uExpectedLen; uI++)
  {
    if (!isdigit((unsigned char)pcName[uI]))
      return DM_FALSE;
  }
  return DM_TRUE;
}

static uint32 bf_codex__scan_sorted_digit_dirs(dm_in const char *pcDir, dm_in size_t uDigitLen,
                                               dm_out char aacNames[BF_CODEX_DATE_SCAN_MAX][8])
{
  dm_fs_st stScan;
  dm_dirent_st stEnt;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  uint32 u32J = 0u;

  memset(&stScan, 0, sizeof(stScan));
  if (dm_fs_scandir(NULL, &stScan, pcDir, 0, NULL) < 0)
  {
    dm_fs_req_cleanup(&stScan);
    return 0u;
  }
  while ((u32Cnt < BF_CODEX_DATE_SCAN_MAX) && (0 == dm_fs_scandir_next(&stScan, &stEnt)))
  {
    if ((NULL == stEnt.name) || (DM_FALSE == bf_codex__is_digits_len(stEnt.name, uDigitLen)))
      continue;
    bf_acp__copy_str(aacNames[u32Cnt++], sizeof(aacNames[0]), stEnt.name);
  }
  dm_fs_req_cleanup(&stScan);

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    for (u32J = u32I + 1u; u32J < u32Cnt; u32J++)
    {
      if (strcmp(aacNames[u32J], aacNames[u32I]) > 0)
      {
        char acTmp[8];
        memcpy(acTmp, aacNames[u32I], sizeof(acTmp));
        memcpy(aacNames[u32I], aacNames[u32J], sizeof(acTmp));
        memcpy(aacNames[u32J], acTmp, sizeof(acTmp));
      }
    }
  }
  return u32Cnt;
}

static bool_t bf_codex__match_rollout_name(dm_in const char *pcName, dm_in const char *pcThreadID)
{
  size_t uNameLen = 0u;
  size_t uIdLen = 0u;
  size_t uSufLen = 0u;

  if ((NULL == pcName) || (NULL == pcThreadID))
    return DM_FALSE;
  uNameLen = strlen(pcName);
  uIdLen = strlen(pcThreadID);
  if ((uNameLen == (uIdLen + 6u)) && (0 == memcmp(pcName, pcThreadID, uIdLen)) &&
      (0 == strcmp(pcName + uIdLen, ".jsonl")))
    return DM_TRUE;
  uSufLen = 1u + uIdLen + 6u;
  if ((uNameLen <= (8u + uSufLen)) || (0 != memcmp(pcName, "rollout-", 8u)))
    return DM_FALSE;
  return (('-' == pcName[uNameLen - uSufLen]) &&
          (0 == memcmp(pcName + (uNameLen - uSufLen) + 1u, pcThreadID, uIdLen)) &&
          (0 == strcmp(pcName + uNameLen - 6u, ".jsonl")))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_codex__scan_day_dir(dm_in const char *pcDayDir, dm_in const char *pcThreadID,
                                     dm_out char *pcPathOut, dm_in size_t uCap)
{
  dm_fs_st stScan;
  dm_dirent_st stEnt;
  char acBestName[256];
  bool_t bFound = DM_FALSE;

  acBestName[0] = '\0';
  memset(&stScan, 0, sizeof(stScan));
  if (dm_fs_scandir(NULL, &stScan, pcDayDir, 0, NULL) < 0)
  {
    dm_fs_req_cleanup(&stScan);
    return DM_FALSE;
  }
  while (0 == dm_fs_scandir_next(&stScan, &stEnt))
  {
    if ((NULL == stEnt.name) || (DM_FALSE == bf_codex__match_rollout_name(stEnt.name, pcThreadID)))
      continue;
    if ((DM_FALSE == bFound) || (strcmp(stEnt.name, acBestName) > 0))
    {
      bf_acp__copy_str(acBestName, sizeof(acBestName), stEnt.name);
      bFound = DM_TRUE;
    }
  }
  dm_fs_req_cleanup(&stScan);
  if (DM_TRUE == bFound)
  {
    int iN = snprintf(pcPathOut, uCap, "%s/%s", pcDayDir, acBestName);
    return ((iN > 0) && ((size_t)iN < uCap)) ? DM_TRUE : DM_FALSE;
  }
  return DM_FALSE;
}

static bool_t bf_codex__scan_nested_dir(dm_in const char *pcBaseDir, dm_in uint32 u32Depth,
                                        dm_in const char *pcThreadID, dm_out char *pcPathOut,
                                        dm_in size_t uCap)
{
  char aacSubs[BF_CODEX_DATE_SCAN_MAX][8];
  size_t uDigLen = (0u == u32Depth) ? 4u : 2u;
  uint32 u32Cnt = bf_codex__scan_sorted_digit_dirs(pcBaseDir, uDigLen, aacSubs);
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    char acChild[1024];
    int iN = snprintf(acChild, sizeof(acChild), "%s/%s", pcBaseDir, aacSubs[u32I]);
    if ((iN <= 0) || ((size_t)iN >= sizeof(acChild)))
      continue;
    if (2u == u32Depth)
    {
      if (DM_TRUE == bf_codex__scan_day_dir(acChild, pcThreadID, pcPathOut, uCap))
        return DM_TRUE;
    }
    else if (DM_TRUE ==
             bf_codex__scan_nested_dir(acChild, u32Depth + 1u, pcThreadID, pcPathOut, uCap))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_codex__is_safe_thread_id(dm_in const char *pcThreadID)
{
  size_t uI = 0u;

  if ((NULL == pcThreadID) || ('\0' == pcThreadID[0]))
    return DM_FALSE;
  if ((0 == strcmp(pcThreadID, ".")) || (0 == strcmp(pcThreadID, "..")))
    return DM_FALSE;
  for (uI = 0u; '\0' != pcThreadID[uI]; uI++)
  {
    unsigned char u8Ch = (unsigned char)pcThreadID[uI];
    if ((uI >= 160u) || (u8Ch < 0x20u) || (0x7Fu == u8Ch) || ('/' == pcThreadID[uI]) ||
        ('\\' == pcThreadID[uI]))
      return DM_FALSE;
    if (('.' == pcThreadID[uI]) && ('.' == pcThreadID[uI + 1u]))
      return DM_FALSE;
  }
  return DM_TRUE;
}

bool_t bf_acp_adapter_codex_find_rollout(dm_in const char *pcSessionsRoot,
                                         dm_in const char *pcThreadID, dm_out char *pcPathOut,
                                         dm_in size_t uCap)
{
  int iN = 0;

  if ((NULL == pcSessionsRoot) || ('\0' == pcSessionsRoot[0]) || (NULL == pcPathOut) ||
      (0u == uCap))
    return DM_FALSE;
  pcPathOut[0] = '\0';
  if (DM_FALSE == bf_codex__is_safe_thread_id(pcThreadID))
    return DM_FALSE;

  if (DM_TRUE == bf_codex__scan_nested_dir(pcSessionsRoot, 0u, pcThreadID, pcPathOut, uCap))
    return DM_TRUE;

  iN = snprintf(pcPathOut, uCap, "%s/%s.jsonl", pcSessionsRoot, pcThreadID);
  if ((iN > 0) && ((size_t)iN < uCap) && (DM_TRUE == bf_codex__path_exists(pcPathOut)))
    return DM_TRUE;
  pcPathOut[0] = '\0';
  return DM_FALSE;
}

static bool_t bf_codex__resolve_transcript_path(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                                dm_in const char *pcSessID,
                                                dm_in const char *pcDataDirOpt,
                                                dm_out char *pcPathOut, dm_in size_t uCap)
{
  char acEnv[896];
  char acSessionsRoot[1024];
  int iN = 0;

  (void)pstCaps;
  (void)pcDataDirOpt;
  if ((DM_FALSE == bf_codex__is_safe_thread_id(pcSessID)) || (NULL == pcPathOut) || (0u == uCap))
    return DM_FALSE;
  pcPathOut[0] = '\0';
  if (DM_TRUE == bf_env_get("CODEX_HOME", acEnv, sizeof(acEnv)))
  {
    iN = snprintf(acSessionsRoot, sizeof(acSessionsRoot), "%s/sessions", acEnv);
  }
  else
  {
    if ((DM_TRUE != bf_env_get("HOME", acEnv, sizeof(acEnv))) &&
        (DM_TRUE != bf_env_get("USERPROFILE", acEnv, sizeof(acEnv))))
      return DM_FALSE;
    iN = snprintf(acSessionsRoot, sizeof(acSessionsRoot), "%s/.codex/sessions", acEnv);
  }
  if ((iN <= 0) || ((size_t)iN >= sizeof(acSessionsRoot)))
    return DM_FALSE;
  if (DM_TRUE == bf_acp_adapter_codex_find_rollout(acSessionsRoot, pcSessID, pcPathOut, uCap))
    return DM_TRUE;
  iN = snprintf(pcPathOut, uCap, "%s/%s.jsonl", acSessionsRoot, pcSessID);
  return ((iN > 0) && ((size_t)iN < uCap)) ? DM_TRUE : DM_FALSE;
}

static int bf_codex__fill_extra_cmd_args(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                         dm_in const bf_cat_perm_mode_st *pstPerm,
                                         dm_in const char *pcServiceTier,
                                         dm_io bf_acp_cmd_spec_st *pstOut)
{
  (void)pstCaps;
  (void)pstPerm;
  if (NULL == pstOut)
    return DM_INVALID;
  if ((NULL == pcServiceTier) || ('\0' == pcServiceTier[0]))
    return DM_OK;
  if ((0 != strcmp(pcServiceTier, "default")) && (0 != strcmp(pcServiceTier, "fast")) &&
      (0 != strcmp(pcServiceTier, "flex")))
    return DM_INVALID;
  bf_acp__copy_str(pstOut->acServiceTier, sizeof(pstOut->acServiceTier), pcServiceTier);
  return DM_OK;
}

static bool_t bf_codex__is_ma_assign(dm_in const char *pcTok, dm_in size_t uLen)
{
  if ((uLen >= 2u) && (('"' == pcTok[0]) || ('\'' == pcTok[0])))
  {
    pcTok++;
    uLen--;
  }
  return (((uLen >= 21u) && (0 == strncmp(pcTok, "features.multi_agent=", 21u))) ||
          ((uLen >= 24u) && (0 == strncmp(pcTok, "features.multi_agent_v2=", 24u))))
             ? DM_TRUE
             : DM_FALSE;
}

static const char *bf_codex__next_tok(dm_in const char *pcP, dm_out const char **ppcTok,
                                      dm_out size_t *puLen)
{
  const char *pcStart = NULL;
  while ((NULL != pcP) && ((' ' == *pcP) || ('\t' == *pcP) || ('\r' == *pcP) || ('\n' == *pcP)))
    pcP++;
  if ((NULL == pcP) || ('\0' == *pcP))
  {
    *ppcTok = NULL;
    *puLen = 0u;
    return pcP;
  }
  pcStart = pcP;
  while (('\0' != *pcP) && (' ' != *pcP) && ('\t' != *pcP) && ('\r' != *pcP) && ('\n' != *pcP))
    pcP++;
  *ppcTok = pcStart;
  *puLen = (size_t)(pcP - pcStart);
  return pcP;
}

static void bf_codex__append_tok(dm_io char *pcOut, dm_in size_t uCap, dm_io size_t *puLen,
                                 dm_in const char *pcTok, dm_in size_t uTokLen)
{
  if ((*puLen + 1u + uTokLen) >= uCap)
    return;
  pcOut[(*puLen)++] = ' ';
  memcpy(pcOut + *puLen, pcTok, uTokLen);
  *puLen += uTokLen;
  pcOut[*puLen] = '\0';
}

static void bf_codex__resolve_guard_launch(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                           dm_in bool_t bRestrictSubagents,
                                           dm_in const char *pcExtraFlagsIn,
                                           dm_out char *pcExtraOut, dm_in size_t uExtraCap,
                                           dm_out char *pcEnvEntryOut, dm_in size_t uEnvCap)
{
  static const char s_acMand[] = "-c features.multi_agent=false -c features.multi_agent_v2=false";
  const size_t uMandLen = sizeof(s_acMand) - 1u;
  const uint32 u32OptCap = (BF_ACP_CMD_ARGS_MAX > 5u) ? (BF_ACP_CMD_ARGS_MAX - 5u) : 0u;
  const char *pcP = (NULL != pcExtraFlagsIn) ? pcExtraFlagsIn : "";
  size_t uOutLen = uMandLen;
  uint32 u32OptToks = 0u;

  (void)pstCaps;
  (void)bRestrictSubagents;
  if ((NULL != pcEnvEntryOut) && (uEnvCap > 0u))
    pcEnvEntryOut[0] = '\0';
  if ((NULL == pcExtraOut) || (0u == uExtraCap))
    return;
  if (uExtraCap <= uMandLen)
  {
    bf_acp__copy_str(pcExtraOut, uExtraCap, s_acMand);
    return;
  }
  memcpy(pcExtraOut, s_acMand, uMandLen + 1u);

  while (('\0' != *pcP) && (u32OptToks < u32OptCap))
  {
    const char *pcTok = NULL;
    size_t uTokLen = 0u;
    pcP = bf_codex__next_tok(pcP, &pcTok, &uTokLen);
    if (NULL == pcTok)
      break;
    if (((uTokLen > 3u) && (0 == memcmp(pcTok, "-c=", 3u)) &&
         (DM_TRUE == bf_codex__is_ma_assign(pcTok + 3u, uTokLen - 3u))) ||
        ((uTokLen > 9u) && (0 == memcmp(pcTok, "--config=", 9u)) &&
         (DM_TRUE == bf_codex__is_ma_assign(pcTok + 9u, uTokLen - 9u))))
      continue;
    if (((2u == uTokLen) && (0 == memcmp(pcTok, "-c", 2u))) ||
        ((8u == uTokLen) && (0 == memcmp(pcTok, "--config", 8u))))
    {
      const char *pcNext = NULL;
      size_t uNextLen = 0u;
      const char *pcAfter = bf_codex__next_tok(pcP, &pcNext, &uNextLen);
      if (NULL == pcNext)
        break;
      if (DM_TRUE == bf_codex__is_ma_assign(pcNext, uNextLen))
      {
        pcP = pcAfter;
        continue;
      }
      if (((u32OptToks + 2u) > u32OptCap) || ((uOutLen + 2u + uTokLen + uNextLen) >= uExtraCap))
        break;
      bf_codex__append_tok(pcExtraOut, uExtraCap, &uOutLen, pcTok, uTokLen);
      bf_codex__append_tok(pcExtraOut, uExtraCap, &uOutLen, pcNext, uNextLen);
      u32OptToks += 2u;
      pcP = pcAfter;
      continue;
    }
    if ((uOutLen + 1u + uTokLen) >= uExtraCap)
      break;
    bf_codex__append_tok(pcExtraOut, uExtraCap, &uOutLen, pcTok, uTokLen);
    u32OptToks++;
  }
}

static void bf_codex__apply_handshake_caps(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                           dm_io bf_acp_proc_st *pstProc,
                                           dm_in const dm_json_val_t *pstRoot)
{
  (void)pstCaps;
  (void)pstRoot;
  if (NULL == pstProc)
    return;
  pstProc->stCaps.bCapImage = DM_TRUE;
  pstProc->stCaps.bCapExtraDirs = DM_TRUE;
  pstProc->stCaps.bCapResume = DM_TRUE;
  pstProc->stCaps.bCapLoadSession = DM_TRUE;
  pstProc->stCaps.bCapNativeCompact = DM_FALSE;
  pstProc->stCaps.bCapMux = pstProc->bSharedMux;
  pstProc->stCaps.bCapSteer = DM_TRUE;
  bf_acp__codex_send_initialized(pstProc);
}

static void bf_codex__resolve_context_window(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                             dm_in uint64 u64NativeWindow,
                                             dm_in bool_t bExplicitZeroWin,
                                             dm_in uint64 u64CatalogWindow,
                                             dm_out bf_acp_context_window_res_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  if ((u64NativeWindow > 0u) && (DM_TRUE == pstCaps->stCtxPolicy.bTrustNativeWindow))
  {
    pstOut->u64EffectiveWindow = u64NativeWindow;
    pstOut->bIsNative = DM_TRUE;
    pstOut->bWindowKnown = DM_TRUE;
    return;
  }
  if (DM_TRUE == bExplicitZeroWin)
    return;
  if (u64CatalogWindow > 0u)
  {
    pstOut->u64EffectiveWindow = u64CatalogWindow;
    pstOut->bWindowKnown = DM_TRUE;
    return;
  }
  if (pstCaps->stCtxPolicy.u64DefaultFallbackWindow > 0u)
  {
    pstOut->u64EffectiveWindow = pstCaps->stCtxPolicy.u64DefaultFallbackWindow;
    pstOut->bWindowKnown = DM_TRUE;
  }
}

static void bf_codex__eval_post_compaction(dm_in const bf_vendor_harness_caps_st *pstCaps,
                                           dm_in uint32 u32PrevCompacts,
                                           dm_in uint64 u64AfterTokens,
                                           dm_out bf_acp_compaction_eval_st *pstOut)
{
  uint32 u32Limit = (pstCaps->stCtxPolicy.u32MaxNativeCompactionsBeforeShift > 0u)
                        ? pstCaps->stCtxPolicy.u32MaxNativeCompactionsBeforeShift
                        : BF_ACP_COMPACT_RED_CNT;

  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->u32NextCompactCount = u32PrevCompacts + 1u;
  pstOut->bContextKnown =
      ((0u == u64AfterTokens) && (DM_TRUE == pstCaps->stCtxPolicy.bCompactionZeroTokensIsUnknown))
          ? DM_FALSE
          : DM_TRUE;
  pstOut->bShouldShift = (pstOut->u32NextCompactCount >= u32Limit) ? DM_TRUE : DM_FALSE;
}

static const bf_acp_adapter_vtbl_st g_stAcpCodexAdapter = {
    "codex_app_server",
    bf_codex__fill_extra_cmd_args,
    bf_codex__resolve_transcript_path,
    NULL,
    NULL,
    bf_codex__resolve_guard_launch,
    NULL,
    bf_codex__apply_handshake_caps,
    bf_codex__resolve_context_window,
    bf_codex__eval_post_compaction,
};

const bf_acp_adapter_vtbl_st *bf_acp_adapter__codex_vtbl(void)
{
  return &g_stAcpCodexAdapter;
}
