/**
 ******************************************************************************
 * @file    bf_svc_catalog_probe.c
 * @brief   M6 跨平台可执行文件 PATH 发现与本地 CLI 探测（0 OS 宏）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.catalog.probe"

#include "bf_svc_catalog_priv.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/mem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_CAT_PATH_ENV_CAP 32768u

static void cat__norm_bin_base(dm_in const char *pcBinOrPath, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcSlash1 = NULL;
  const char *pcSlash2 = NULL;
  const char *pcBase = NULL;
  size_t uLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if ((NULL == pcBinOrPath) || ('\0' == pcBinOrPath[0]))
  {
    return;
  }
  pcSlash1 = strrchr(pcBinOrPath, '/');
  pcSlash2 = strrchr(pcBinOrPath, '\\');
  pcBase = pcSlash1;
  if ((NULL != pcSlash2) && ((NULL == pcBase) || (pcSlash2 > pcBase)))
  {
    pcBase = pcSlash2;
  }
  pcBase = (NULL != pcBase) ? (pcBase + 1) : pcBinOrPath;
  uLen = strlen(pcBase);
  if (uLen >= uCap)
  {
    uLen = uCap - 1u;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    char cCh = pcBase[uI];
    if ((cCh >= 'A') && (cCh <= 'Z'))
    {
      cCh = (char)(cCh + ('a' - 'A'));
    }
    pcOut[uI] = cCh;
  }
  pcOut[uLen] = '\0';
  if ((uLen > 4u) &&
      ((0 == strcmp(pcOut + uLen - 4u, ".exe")) || (0 == strcmp(pcOut + uLen - 4u, ".cmd")) ||
       (0 == strcmp(pcOut + uLen - 4u, ".bat"))))
  {
    pcOut[uLen - 4u] = '\0';
  }
}

static bool_t cat__is_vendor_cli_bin(dm_in const char *pcBin)
{
  char acNorm[128];
  uint32 u32V = 0u;
  uint32 u32B = 0u;

  cat__norm_bin_base(pcBin, acNorm, sizeof(acNorm));
  if ('\0' == acNorm[0])
  {
    return DM_FALSE;
  }
  if ((0 == strcmp(acNorm, "claude-agent-acp")) || (0 == strcmp(acNorm, "codex-acp")))
  {
    return DM_TRUE;
  }
  for (u32V = 0u; u32V < (uint32)BF_VENDOR_COUNT; u32V++)
  {
    const bf_cat_vendor_st *pstV = &g_astBfVendors[u32V];
    if ((NULL != pstV->pcID) && (0 == strcmp(acNorm, pstV->pcID)))
    {
      return DM_TRUE;
    }
    for (u32B = 0u; u32B < pstV->u32ProbeBinCount; u32B++)
    {
      if ((NULL != pstV->apcProbeBins[u32B]) && (0 == strcmp(acNorm, pstV->apcProbeBins[u32B])))
      {
        return DM_TRUE;
      }
    }
  }
  return DM_FALSE;
}

/* ======================== 跨平台可执行文件 PATH 发现（0 OS 宏） ======================== */

static bool_t cat__file_is_regular(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  int iRc = 0;
  bool_t bOk = DM_FALSE;

  memset(&stFs, 0, sizeof(stFs));
  iRc = dm_fs_stat(NULL, &stFs, pcPath, NULL);
  if (0 == iRc)
  {
    uint64 u64Mode = (uint64)dm_fs_get_statbuf(&stFs)->st_mode;
    if (0100000u == (u64Mode & 0170000u))
    {
      bOk = DM_TRUE;
    }
  }
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

static bool_t cat__ascii_ends_with_ci(dm_in const char *pcStr, dm_in const char *pcSuffix)
{
  size_t uStrLen = 0u;
  size_t uSufLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcStr) || (NULL == pcSuffix))
    return DM_FALSE;
  uStrLen = strlen(pcStr);
  uSufLen = strlen(pcSuffix);
  if (uStrLen < uSufLen)
    return DM_FALSE;
  for (uI = 0u; uI < uSufLen; uI++)
  {
    char cA = pcStr[uStrLen - uSufLen + uI];
    char cB = pcSuffix[uI];
    if ((cA >= 'A') && (cA <= 'Z'))
      cA = (char)(cA + ('a' - 'A'));
    if ((cB >= 'A') && (cB <= 'Z'))
      cB = (char)(cB + ('a' - 'A'));
    if (cA != cB)
      return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t cat__is_ascii_alpha(dm_in char cCh)
{
  return (((cCh >= 'A') && (cCh <= 'Z')) || ((cCh >= 'a') && (cCh <= 'z'))) ? DM_TRUE : DM_FALSE;
}

static void cat__norm_win_slashes(dm_io char *pcStr)
{
  size_t uK = 0u;

  if ((NULL == pcStr) || (0 != strcmp(dm_os_platform_tag(), "windows")))
  {
    return;
  }
  for (uK = 0u; '\0' != pcStr[uK]; uK++)
  {
    if ('/' == pcStr[uK])
    {
      pcStr[uK] = '\\';
    }
  }
}

static bool_t cat__try_bin_path(dm_in const char *pcBasePath, dm_out char *pcOut, dm_in size_t uCap)
{
  static const char *const s_apcPosixExts[] = {"", ".exe", ".cmd", ".bat"};
  static const char *const s_apcWinExts[] = {".exe", ".cmd", ".bat", ""};
  const char *const *ppcExts = s_apcPosixExts;
  char acCand[1024];
  size_t uBaseLen = 0u;
  bool_t bHasExt = DM_FALSE;
  bool_t bWinPreferExt = DM_FALSE;
  uint32 u32I = 0u;

  if ((NULL == pcBasePath) || ('\0' == pcBasePath[0]))
    return DM_FALSE;
  uBaseLen = strlen(pcBasePath);
  bHasExt = ((DM_TRUE == cat__ascii_ends_with_ci(pcBasePath, ".exe")) ||
             (DM_TRUE == cat__ascii_ends_with_ci(pcBasePath, ".cmd")) ||
             (DM_TRUE == cat__ascii_ends_with_ci(pcBasePath, ".bat")))
                ? DM_TRUE
                : DM_FALSE;
  if (DM_TRUE == bHasExt)
  {
    if (DM_TRUE == cat__file_is_regular(pcBasePath))
    {
      bf_str_copy(pcOut, uCap, pcBasePath);
      cat__norm_win_slashes(pcOut);
      return DM_TRUE;
    }
    return DM_FALSE;
  }

  bWinPreferExt = ((0 == strcmp(dm_os_platform_tag(), "windows")) ||
                   ((uBaseLen >= 2u) && (':' == pcBasePath[1]) &&
                    (DM_TRUE == cat__is_ascii_alpha(pcBasePath[0]))))
                      ? DM_TRUE
                      : DM_FALSE;
  if (DM_TRUE == bWinPreferExt)
  {
    ppcExts = s_apcWinExts;
  }

  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcPosixExts); u32I++)
  {
    size_t uExtLen = strlen(ppcExts[u32I]);
    if ((uBaseLen + uExtLen) >= sizeof(acCand))
      continue;
    memcpy(acCand, pcBasePath, uBaseLen);
    if (uExtLen > 0u)
      memcpy(acCand + uBaseLen, ppcExts[u32I], uExtLen);
    acCand[uBaseLen + uExtLen] = '\0';
    if (DM_TRUE == cat__file_is_regular(acCand))
    {
      cat__norm_win_slashes(acCand);
      bf_str_copy(pcOut, uCap, acCand);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t cat__try_bin_in_dir(dm_in const char *pcDir, dm_in size_t uDirLen, dm_in const char *pcBin,
                           dm_out char *pcOut, dm_in size_t uCap)
{
  char acBase[1024];
  size_t uBinLen = 0u;
  size_t uNeedSlash = 1u;

  if ((NULL == pcDir) || (0u == uDirLen) || (NULL == pcBin) || ('\0' == pcBin[0]))
  {
    return DM_FALSE;
  }
  while ((uDirLen > 1u) && (('/' == pcDir[uDirLen - 1u]) || ('\\' == pcDir[uDirLen - 1u])) &&
         !((3u == uDirLen) && (':' == pcDir[1])))
  {
    uDirLen--;
  }
  if (('/' == pcDir[uDirLen - 1u]) || ('\\' == pcDir[uDirLen - 1u]))
  {
    uNeedSlash = 0u;
  }
  uBinLen = strlen(pcBin);
  if ((uDirLen + uNeedSlash + uBinLen) >= sizeof(acBase))
  {
    return DM_FALSE;
  }
  memcpy(acBase, pcDir, uDirLen);
  if (1u == uNeedSlash)
  {
    acBase[uDirLen] = (0 == strcmp(dm_os_platform_tag(), "windows")) ? '\\' : '/';
  }
  memcpy(acBase + uDirLen + uNeedSlash, pcBin, uBinLen);
  acBase[uDirLen + uNeedSlash + uBinLen] = '\0';
  return cat__try_bin_path(acBase, pcOut, uCap);
}

static const char *cat__find_path_sep(dm_in const char *pcCur)
{
  const char *pcSep = pcCur;
  bool_t bInQuote = DM_FALSE;

  while ('\0' != *pcSep)
  {
    if ('"' == *pcSep)
    {
      bInQuote = (DM_TRUE == bInQuote) ? DM_FALSE : DM_TRUE;
      pcSep++;
      continue;
    }
    if ((DM_FALSE == bInQuote) && (';' == *pcSep))
    {
      break;
    }
    if ((DM_FALSE == bInQuote) && (':' == *pcSep))
    {
      if ((pcSep == (pcCur + 1)) && (DM_TRUE == cat__is_ascii_alpha(pcCur[0])) &&
          (('/' == pcSep[1]) || ('\\' == pcSep[1])))
      {
        pcSep++;
        continue;
      }
      break;
    }
    pcSep++;
  }
  return pcSep;
}

static bool_t cat__search_path_list(dm_in const char *pcPathList, dm_in const char *pcBin,
                                    dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcCur = pcPathList;

  if ((NULL == pcCur) || ('\0' == *pcCur))
  {
    return DM_FALSE;
  }
  while ('\0' != *pcCur)
  {
    const char *pcSep = cat__find_path_sep(pcCur);
    const char *pcSeg = pcCur;
    size_t uSegLen = (size_t)(pcSep - pcCur);
    if ((uSegLen >= 2u) && ('"' == pcSeg[0]) && ('"' == pcSeg[uSegLen - 1u]))
    {
      pcSeg++;
      uSegLen -= 2u;
    }
    if ((uSegLen > 0u) && (DM_TRUE == cat__try_bin_in_dir(pcSeg, uSegLen, pcBin, pcOut, uCap)))
    {
      return DM_TRUE;
    }
    pcCur = ('\0' != *pcSep) ? (pcSep + 1) : pcSep;
  }
  return DM_FALSE;
}

static int cat__cmp_ver_str(dm_in const char *pcA, dm_in const char *pcB)
{
  const char *pA = (NULL != pcA) ? pcA : "";
  const char *pB = (NULL != pcB) ? pcB : "";
  if (('v' == *pA) || ('V' == *pA))
    pA++;
  if (('v' == *pB) || ('V' == *pB))
    pB++;
  while (('\0' != *pA) || ('\0' != *pB))
  {
    unsigned long ulA = 0u, ulB = 0u;
    while (('\0' != *pA) && ((*pA < '0') || (*pA > '9')))
      pA++;
    while (('\0' != *pB) && ((*pB < '0') || (*pB > '9')))
      pB++;
    if (('\0' == *pA) && ('\0' == *pB))
      break;
    while ((*pA >= '0') && (*pA <= '9'))
    {
      ulA = (ulA * 10u) + (unsigned long)(*pA - '0');
      pA++;
    }
    while ((*pB >= '0') && (*pB <= '9'))
    {
      ulB = (ulB * 10u) + (unsigned long)(*pB - '0');
      pB++;
    }
    if (ulA != ulB)
      return (ulA > ulB) ? 1 : -1;
  }
  return strcmp((NULL != pcA) ? pcA : "", (NULL != pcB) ? pcB : "");
}

static bool_t cat__try_nvm_bin(dm_in const char *pcHome, dm_in size_t uH, dm_in const char *pcBin,
                               dm_out char *pcOut, dm_in size_t uCap)
{
  char acNvmDir[768];
  dm_fs_st stScan;
  dm_dirent_st stEnt;
  char acBestVer[64];
  char acBestPath[512];
  int iN = 0;

  memset(acBestVer, 0, sizeof(acBestVer));
  memset(acBestPath, 0, sizeof(acBestPath));
  iN = snprintf(acNvmDir, sizeof(acNvmDir), "%.*s/.nvm/versions/node", (int)uH, pcHome);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acNvmDir)))
    return DM_FALSE;

  memset(&stScan, 0, sizeof(stScan));
  if (dm_fs_scandir(NULL, &stScan, acNvmDir, 0, NULL) < 0)
  {
    dm_fs_req_cleanup(&stScan);
    return DM_FALSE;
  }
  while (0 == dm_fs_scandir_next(&stScan, &stEnt))
  {
    char acBinDir[896];
    char acCand[512];
    if ((NULL == stEnt.name) || ('.' == stEnt.name[0]))
      continue;
    iN = snprintf(acBinDir, sizeof(acBinDir), "%s/%s/bin", acNvmDir, stEnt.name);
    if ((iN <= 0) || ((size_t)iN >= sizeof(acBinDir)))
      continue;
    if (DM_TRUE == cat__try_bin_in_dir(acBinDir, (size_t)iN, pcBin, acCand, sizeof(acCand)))
    {
      if (('\0' == acBestVer[0]) || (cat__cmp_ver_str(stEnt.name, acBestVer) > 0))
      {
        bf_str_copy(acBestVer, sizeof(acBestVer), stEnt.name);
        bf_str_copy(acBestPath, sizeof(acBestPath), acCand);
      }
    }
  }
  dm_fs_req_cleanup(&stScan);
  if ('\0' != acBestPath[0])
  {
    bf_str_copy(pcOut, uCap, acBestPath);
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void cat__scan_ide_ext_bin_root(dm_in const char *pcBinRoot, dm_in const char *pcVer,
                                       dm_io char *pcBestVer, dm_in size_t uVerCap,
                                       dm_io char *pcBestPath, dm_in size_t uPathCap)
{
  dm_fs_st stBinScan;
  dm_dirent_st stBinEnt;

  memset(&stBinScan, 0, sizeof(stBinScan));
  if (dm_fs_scandir(NULL, &stBinScan, pcBinRoot, 0, NULL) < 0)
  {
    dm_fs_req_cleanup(&stBinScan);
    return;
  }
  while (0 == dm_fs_scandir_next(&stBinScan, &stBinEnt))
  {
    char acPlatDir[1024];
    char acCand[512];
    int iN = 0;

    if ((NULL == stBinEnt.name) || ('.' == stBinEnt.name[0]))
    {
      continue;
    }
    iN = snprintf(acPlatDir, sizeof(acPlatDir), "%s/%s", pcBinRoot, stBinEnt.name);
    if ((iN <= 0) || ((size_t)iN >= sizeof(acPlatDir)))
    {
      continue;
    }
    if (DM_TRUE != cat__try_bin_in_dir(acPlatDir, (size_t)iN, "codex", acCand, sizeof(acCand)))
    {
      continue;
    }
    if (('\0' == pcBestVer[0]) || (cat__cmp_ver_str(pcVer, pcBestVer) > 0))
    {
      bf_str_copy(pcBestVer, uVerCap, pcVer);
      bf_str_copy(pcBestPath, uPathCap, acCand);
    }
  }
  dm_fs_req_cleanup(&stBinScan);
}

static bool_t cat__try_ide_ext_codex(dm_in const char *pcHome, dm_in size_t uH, dm_out char *pcOut,
                                     dm_in size_t uCap)
{
  static const char *const s_apcExtRoots[] = {
      ".vscode/extensions",
      ".cursor/extensions",
      ".antigravity/extensions",
  };
  char acBestVer[96];
  char acBestPath[512];
  uint32 u32I = 0u;

  memset(acBestVer, 0, sizeof(acBestVer));
  memset(acBestPath, 0, sizeof(acBestPath));

  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcExtRoots); u32I++)
  {
    char acRoot[768];
    dm_fs_st stScan;
    dm_dirent_st stEnt;
    int iN = snprintf(acRoot, sizeof(acRoot), "%.*s/%s", (int)uH, pcHome, s_apcExtRoots[u32I]);
    if ((iN <= 0) || ((size_t)iN >= sizeof(acRoot)))
      continue;
    memset(&stScan, 0, sizeof(stScan));
    if (dm_fs_scandir(NULL, &stScan, acRoot, 0, NULL) < 0)
    {
      dm_fs_req_cleanup(&stScan);
      continue;
    }
    while (0 == dm_fs_scandir_next(&stScan, &stEnt))
    {
      char acBinRoot[896];
      const char *pcVer = NULL;
      if ((NULL == stEnt.name) || (0 != strncmp(stEnt.name, "openai.chatgpt-", 15u)))
        continue;
      pcVer = stEnt.name + 15u;
      iN = snprintf(acBinRoot, sizeof(acBinRoot), "%s/%s/bin", acRoot, stEnt.name);
      if ((iN <= 0) || ((size_t)iN >= sizeof(acBinRoot)))
        continue;
      cat__scan_ide_ext_bin_root(acBinRoot, pcVer, acBestVer, sizeof(acBestVer), acBestPath,
                                 sizeof(acBestPath));
    }
    dm_fs_req_cleanup(&stScan);
  }
  if ('\0' != acBestPath[0])
  {
    bf_str_copy(pcOut, uCap, acBestPath);
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t cat__try_home_subdirs(dm_in const char *pcHome, dm_in const char *pcBin,
                                    dm_out char *pcOut, dm_in size_t uCap)
{
  static const char *const s_apcHomeSubdirs[] = {
      ".local/bin",        ".cargo/bin",      ".bun/bin",   ".opencode/bin",       "Library/pnpm",
      ".local/share/pnpm", ".npm-global/bin", ".volta/bin", "AppData/Roaming/npm",
  };
  size_t uH = 0u;
  uint32 u32I = 0u;

  if ((NULL == pcHome) || ('\0' == pcHome[0]))
    return DM_FALSE;
  uH = strlen(pcHome);
  while ((uH > 1u) && (('/' == pcHome[uH - 1u]) || ('\\' == pcHome[uH - 1u])) &&
         !((3u == uH) && (':' == pcHome[1])))
  {
    uH--;
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcHomeSubdirs); u32I++)
  {
    char acDir[768];
    size_t uSubLen = strlen(s_apcHomeSubdirs[u32I]);
    size_t uNeedSlash = (('/' == pcHome[uH - 1u]) || ('\\' == pcHome[uH - 1u])) ? 0u : 1u;
    if ((uH + uNeedSlash + uSubLen) < sizeof(acDir))
    {
      memcpy(acDir, pcHome, uH);
      if (1u == uNeedSlash)
        acDir[uH] = '/';
      memcpy(acDir + uH + uNeedSlash, s_apcHomeSubdirs[u32I], uSubLen);
      acDir[uH + uNeedSlash + uSubLen] = '\0';
      if (DM_TRUE == cat__try_bin_in_dir(acDir, uH + uNeedSlash + uSubLen, pcBin, pcOut, uCap))
      {
        return DM_TRUE;
      }
    }
  }
  if (DM_TRUE == cat__try_nvm_bin(pcHome, uH, pcBin, pcOut, uCap))
  {
    return DM_TRUE;
  }
  if ((0 == strcmp(pcBin, "codex")) && (DM_TRUE == cat__try_ide_ext_codex(pcHome, uH, pcOut, uCap)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t cat__find_bin_in_path(dm_in const char *pcBin, dm_out char *pcOut, dm_in size_t uCap)
{
  static const char *const s_apcStdDirs[] = {
      "/opt/homebrew/bin",
      "/usr/local/bin",
  };
  char *pcPathEnv = NULL;
  char acHome[512];
  char acUserProfile[512];
  size_t uEnvLen = BF_CAT_PATH_ENV_CAP;
  size_t uHomeLen = sizeof(acHome);
  size_t uProfileLen = sizeof(acUserProfile);
  bool_t bFound = DM_FALSE;
  bool_t bOverrideOnly = DM_FALSE;
  uint32 u32I = 0u;

  if ((NULL == pcBin) || ('\0' == pcBin[0]) || (NULL == pcOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';

  /* 若传入已含路径分隔符，直接尝试原路径及跨平台可执行后缀（.exe/.cmd/.bat） */
  if (DM_TRUE == cat__has_path_sep(pcBin))
  {
    return cat__try_bin_path(pcBin, pcOut, uCap);
  }

  bOverrideOnly = catalog_cli_override_only_mode();
  if ((DM_TRUE == bOverrideOnly) && (DM_TRUE == cat__is_vendor_cli_bin(pcBin)))
  {
    return DM_FALSE;
  }

  /* 1. 优先搜索当前进程 PATH，随后检查可选附加目录 BOTFLOW_EXTRA_PATH */
  pcPathEnv = (char *)dm_calloc_tag(1u, BF_CAT_PATH_ENV_CAP, DM_MEM_TAG_SCENARIO);
  if (NULL != pcPathEnv)
  {
    if (DM_OK == dm_os_getenv("PATH", pcPathEnv, &uEnvLen))
    {
      bFound = cat__search_path_list(pcPathEnv, pcBin, pcOut, uCap);
    }
    if (DM_FALSE == bFound)
    {
      uEnvLen = BF_CAT_PATH_ENV_CAP;
      memset(pcPathEnv, 0, BF_CAT_PATH_ENV_CAP);
      if (DM_OK == dm_os_getenv("BOTFLOW_EXTRA_PATH", pcPathEnv, &uEnvLen))
      {
        bFound = cat__search_path_list(pcPathEnv, pcBin, pcOut, uCap);
      }
    }
    dm_free_tag(pcPathEnv);
  }
  if (DM_TRUE == bFound)
  {
    return DM_TRUE;
  }
  if (DM_TRUE == bOverrideOnly)
  {
    return DM_FALSE;
  }

  /* 2. 回退搜索用户标准 CLI 目录（经 DM dm_os_getenv("HOME") / "USERPROFILE"，零 OS 宏） */
  memset(acHome, 0, sizeof(acHome));
  if ((DM_OK == dm_os_getenv("HOME", acHome, &uHomeLen)) && ('\0' != acHome[0]))
  {
    if (DM_TRUE == cat__try_home_subdirs(acHome, pcBin, pcOut, uCap))
    {
      return DM_TRUE;
    }
  }
  memset(acUserProfile, 0, sizeof(acUserProfile));
  if ((DM_OK == dm_os_getenv("USERPROFILE", acUserProfile, &uProfileLen)) &&
      ('\0' != acUserProfile[0]) && (0 != strcmp(acUserProfile, acHome)))
  {
    if (DM_TRUE == cat__try_home_subdirs(acUserProfile, pcBin, pcOut, uCap))
    {
      return DM_TRUE;
    }
  }

  /* 3. 回退搜索常见系统/工具链目录 */
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcStdDirs); u32I++)
  {
    if (DM_TRUE ==
        cat__try_bin_in_dir(s_apcStdDirs[u32I], strlen(s_apcStdDirs[u32I]), pcBin, pcOut, uCap))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t cat__is_excluded_gemini_api_bin(dm_in const char *pcBinOrPath)
{
  char acNorm[128];

  cat__norm_bin_base(pcBinOrPath, acNorm, sizeof(acNorm));
  return (0 == strcmp(acNorm, "gemini-api")) ? DM_TRUE : DM_FALSE;
}

bool_t catalog_find_bin_in_path(dm_in const char *pcBin, dm_out char *pcOut, dm_in size_t uCap)
{
  return cat__find_bin_in_path(pcBin, pcOut, uCap);
}

static uint32 cat__resolve_window_by_model(dm_in const char *pcModel)
{
  if ((NULL == pcModel) || ('\0' == pcModel[0]))
  {
    return 0u;
  }
  if (DM_TRUE == bf_contains_ci(pcModel, "claude"))
  {
    return (DM_TRUE == bf_contains_ci(pcModel, "1m")) ? 1000000u : 200000u;
  }
  if ((DM_TRUE == bf_contains_ci(pcModel, "gemini")) ||
      (DM_TRUE == bf_contains_ci(pcModel, "neon")) ||
      (DM_TRUE == bf_contains_ci(pcModel, "carbon")))
  {
    return 1048576u;
  }
  if (DM_TRUE == bf_contains_ci(pcModel, "gpt-5.4"))
  {
    if ((DM_TRUE == bf_contains_ci(pcModel, "mini")) ||
        (DM_TRUE == bf_contains_ci(pcModel, "nano")))
    {
      return 400000u;
    }
    return 1000000u;
  }
  if (DM_TRUE == bf_contains_ci(pcModel, "gpt-5"))
  {
    return 400000u;
  }
  if (DM_TRUE == bf_contains_ci(pcModel, "gpt-4.1"))
  {
    return 1000000u;
  }
  if (DM_TRUE == bf_contains_ci(pcModel, "gpt-4o"))
  {
    return 128000u;
  }
  if ((DM_TRUE == bf_contains_ci(pcModel, "o3")) || (DM_TRUE == bf_contains_ci(pcModel, "o4")) ||
      (DM_TRUE == bf_contains_ci(pcModel, "codex")))
  {
    return 200000u;
  }
  if (DM_TRUE == bf_contains_ci(pcModel, "deepseek"))
  {
    return 131072u;
  }
  if (DM_TRUE == bf_contains_ci(pcModel, "qwen"))
  {
    if (DM_TRUE == bf_contains_ci(pcModel, "coder"))
    {
      return 262144u;
    }
    if (DM_TRUE == bf_contains_ci(pcModel, "3.7"))
    {
      return 1000000u;
    }
    return 983616u;
  }
  if ((DM_TRUE == bf_contains_ci(pcModel, "kimi")) ||
      (DM_TRUE == bf_contains_ci(pcModel, "moonshot")))
  {
    return 1048576u;
  }
  if (DM_TRUE == bf_contains_ci(pcModel, "glm"))
  {
    return (DM_TRUE == bf_contains_ci(pcModel, "5.3")) ? 1000000u : 1048576u;
  }
  if (DM_TRUE == bf_contains_ci(pcModel, "minimax"))
  {
    return 1000000u;
  }
  if ((DM_TRUE == bf_contains_ci(pcModel, "doubao")) ||
      (DM_TRUE == bf_contains_ci(pcModel, "ark-code")))
  {
    return (DM_TRUE == bf_contains_ci(pcModel, "seed")) ? 262144u : 256000u;
  }
  if (DM_TRUE == bf_contains_ci(pcModel, "grok"))
  {
    return 500000u;
  }
  return 0u;
}

uint32 catalog_resolve_context_window(dm_in const char *pcVendor, dm_in const char *pcModel)
{
  uint32 u32ByModel = 0u;

  if ((NULL != pcVendor) && ('\0' != pcVendor[0]) && (NULL != pcModel) && ('\0' != pcModel[0]))
  {
    const bf_cat_model_st *pstM = bf_cat_model_by_id(pcVendor, pcModel);
    if ((NULL != pstM) && (pstM->u32ContextWindow > 0u))
    {
      return pstM->u32ContextWindow;
    }
  }
  u32ByModel = cat__resolve_window_by_model(pcModel);
  if (u32ByModel > 0u)
  {
    return u32ByModel;
  }
  /* L2 svc/usage 严守 BF-ARCH-01（不反向包含 L4 bf_vendor_caps_gen.h），从同层声明式
   * bf_catalog_gen.h 默认模型窗口（与 schema/vendors.json default_fallback_window 1:1 对齐）解析 */
  if ((NULL != pcVendor) && ('\0' != pcVendor[0]))
  {
    const bf_cat_vendor_st *pstV = bf_cat_vendor_by_id(pcVendor);
    if ((NULL != pstV) && (NULL != pstV->pcDefaultModel) && ('\0' != pstV->pcDefaultModel[0]))
    {
      const bf_cat_model_st *pstDef = bf_cat_model_by_id(pcVendor, pstV->pcDefaultModel);
      if ((NULL != pstDef) && (pstDef->u32ContextWindow > 0u))
      {
        return pstDef->u32ContextWindow;
      }
      u32ByModel = cat__resolve_window_by_model(pstV->pcDefaultModel);
      if (u32ByModel > 0u)
      {
        return u32ByModel;
      }
    }
    u32ByModel = cat__resolve_window_by_model(pcVendor);
    if (u32ByModel > 0u)
    {
      return u32ByModel;
    }
  }
  return 200000u;
}
