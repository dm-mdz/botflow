/**
 ******************************************************************************
 * @file    bf_svc_catalog_probe_env.c
 * @brief   M6 CLI 探针子进程环境构建器（0 OS 宏）：
 *          将目标可执行文件所在目录前置注入子进程 PATH，确保 macOS .app 极简
 *          GUI PATH 下 #!/usr/bin/env node 等脚本型 CLI（如 codex / dsh）可找到同目录运行时。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.catalog.probe"

#include "../proc/bf_svc_proc.h"
#include "bf_svc_catalog_priv.h"
#include "bf_svc_usage_priv.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define BF_CAT_ENV_PATH_CAP 32768u

static bool_t cat__path_contains_dir(dm_in const char *pcPathList, dm_in char cSep,
                                     dm_in const char *pcDir, dm_in size_t uDirLen)
{
  const char *pcCur = pcPathList;

  if ((NULL == pcPathList) || (NULL == pcDir) || (0u == uDirLen))
  {
    return DM_FALSE;
  }
  while ('\0' != *pcCur)
  {
    const char *pcEnd = strchr(pcCur, cSep);
    size_t uSegLen = (NULL != pcEnd) ? (size_t)(pcEnd - pcCur) : strlen(pcCur);
    if ((uSegLen == uDirLen) && (0 == memcmp(pcCur, pcDir, uDirLen)))
    {
      return DM_TRUE;
    }
    if (NULL == pcEnd)
    {
      break;
    }
    pcCur = pcEnd + 1;
  }
  return DM_FALSE;
}

static void cat__path_append_seg(dm_io char *pcBuf, dm_in size_t uCap, dm_io size_t *puPos,
                                 dm_in char cSep, dm_in const char *pcSeg, dm_in size_t uSegLen)
{
  size_t uNeed = 0u;
  bool_t bAddSep = DM_FALSE;

  if ((NULL == pcBuf) || (NULL == puPos) || (NULL == pcSeg) || (0u == uSegLen))
  {
    return;
  }
  bAddSep = (*puPos > 5u) ? DM_TRUE : DM_FALSE;
  uNeed = uSegLen + ((DM_TRUE == bAddSep) ? 1u : 0u);
  if ((*puPos + uNeed + 1u) > uCap)
  {
    return;
  }
  if (DM_TRUE == bAddSep)
  {
    pcBuf[(*puPos)++] = cSep;
  }
  memcpy(pcBuf + *puPos, pcSeg, uSegLen);
  *puPos += uSegLen;
  pcBuf[*puPos] = '\0';
}

static bool_t cat__extract_exe_dir(dm_in const char *pcExe, dm_out size_t *puDirLenOut)
{
  const char *pcS1 = NULL;
  const char *pcS2 = NULL;
  const char *pcSlash = NULL;
  size_t uDirLen = 0u;

  if ((NULL == pcExe) || ('\0' == pcExe[0]) || (NULL == puDirLenOut))
  {
    return DM_FALSE;
  }
  pcS1 = strrchr(pcExe, '/');
  pcS2 = strrchr(pcExe, '\\');
  pcSlash = pcS1;
  if ((NULL != pcS2) && ((NULL == pcSlash) || (pcS2 > pcSlash)))
  {
    pcSlash = pcS2;
  }
  if ((NULL == pcSlash) || (pcSlash <= pcExe))
  {
    return DM_FALSE;
  }
  uDirLen = (size_t)(pcSlash - pcExe);
  while ((uDirLen > 1u) && (('/' == pcExe[uDirLen - 1u]) || ('\\' == pcExe[uDirLen - 1u])) &&
         !((3u == uDirLen) && (':' == pcExe[1])))
  {
    uDirLen--;
  }
  *puDirLenOut = uDirLen;
  return (uDirLen > 0u) ? DM_TRUE : DM_FALSE;
}

static void cat__append_posix_fallbacks(dm_io char *pcNewPath, dm_in size_t uCap,
                                        dm_io size_t *puPos, dm_in char cSep)
{
  static const char *const s_apcPosixFallbacks[] = {"/opt/homebrew/bin", "/usr/local/bin",
                                                    "/usr/bin", "/bin"};
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcPosixFallbacks); u32I++)
  {
    const char *pcFb = s_apcPosixFallbacks[u32I];
    size_t uFbLen = strlen(pcFb);
    if (DM_FALSE == cat__path_contains_dir(pcNewPath + 5u, cSep, pcFb, uFbLen))
    {
      cat__path_append_seg(pcNewPath, uCap, puPos, cSep, pcFb, uFbLen);
    }
  }
}

bool_t cat__build_probe_path_for_exe(dm_in const char *pcExe, dm_out char *pcOut, dm_in size_t uCap)
{
  bool_t bWin = (0 == strcmp(dm_os_platform_tag(), "windows")) ? DM_TRUE : DM_FALSE;
  char cSep = (DM_TRUE == bWin) ? ';' : ':';
  char *pcOldPath = NULL;
  size_t uOldLen = BF_CAT_ENV_PATH_CAP;
  size_t uDirLen = 0u;
  size_t uPos = 0u;
  bool_t bHasOld = DM_FALSE;

  if ((NULL == pcOut) || (uCap < 8u) || (DM_FALSE == cat__extract_exe_dir(pcExe, &uDirLen)))
  {
    return DM_FALSE;
  }
  pcOldPath = (char *)dm_calloc_tag(1u, BF_CAT_ENV_PATH_CAP, DM_MEM_TAG_SCENARIO);
  if (NULL == pcOldPath)
  {
    return DM_FALSE;
  }
  bHasOld = (DM_OK == dm_os_getenv("PATH", pcOldPath, &uOldLen)) ? DM_TRUE : DM_FALSE;
  memcpy(pcOut, "PATH=", 5u);
  uPos = 5u;
  pcOut[uPos] = '\0';
  cat__path_append_seg(pcOut, uCap, &uPos, cSep, pcExe, uDirLen);
  if ((DM_TRUE == bHasOld) && ('\0' != pcOldPath[0]))
  {
    cat__path_append_seg(pcOut, uCap, &uPos, cSep, pcOldPath, strlen(pcOldPath));
  }
  if (DM_FALSE == bWin)
  {
    cat__append_posix_fallbacks(pcOut, uCap, &uPos, cSep);
  }
  dm_free_tag(pcOldPath);
  return DM_TRUE;
}

int cat__build_probe_env_for_exe(dm_in const char *pcExe, dm_out char ***pppcEnvOut)
{
  const char *apcAdd[7];
  uint32 u32AddCnt = 0u;
  char acCodexHomeVal[512];
  char acCodexHomeEnv[544];
  size_t uCodexHomeLen = sizeof(acCodexHomeVal);
  char *pcNewPath = NULL;
  int iRc = DM_OK;

  apcAdd[u32AddCnt++] = "BROWSER=/usr/bin/true";
  apcAdd[u32AddCnt++] = "NO_BROWSER=1";
  apcAdd[u32AddCnt++] = "CI=1";
  apcAdd[u32AddCnt++] = "AGY_CLI_DISABLE_AUTO_UPDATE=true";

  memset(acCodexHomeVal, 0, sizeof(acCodexHomeVal));
  memset(acCodexHomeEnv, 0, sizeof(acCodexHomeEnv));
  if ((DM_OK == dm_os_getenv("CODEX_HOME", acCodexHomeVal, &uCodexHomeLen)) &&
      (uCodexHomeLen > 0u) && (uCodexHomeLen < sizeof(acCodexHomeVal)) &&
      ('\0' != acCodexHomeVal[0]) && (NULL == strchr(acCodexHomeVal, '\r')) &&
      (NULL == strchr(acCodexHomeVal, '\n')))
  {
    (void)snprintf(acCodexHomeEnv, sizeof(acCodexHomeEnv), "CODEX_HOME=%s", acCodexHomeVal);
    apcAdd[u32AddCnt++] = acCodexHomeEnv;
  }

  if ((NULL != pcExe) && ('\0' != pcExe[0]))
  {
    pcNewPath = (char *)dm_calloc_tag(1u, BF_CAT_ENV_PATH_CAP, DM_MEM_TAG_SCENARIO);
    if ((NULL != pcNewPath) &&
        (DM_TRUE == cat__build_probe_path_for_exe(pcExe, pcNewPath, BF_CAT_ENV_PATH_CAP)))
    {
      apcAdd[u32AddCnt++] = pcNewPath;
    }
  }
  apcAdd[u32AddCnt] = NULL;
  iRc = proc_env_build(apcAdd, DM_FALSE, pppcEnvOut);
  if (NULL != pcNewPath)
  {
    dm_free_tag(pcNewPath);
  }
  dm_crypto_zero(acCodexHomeVal, sizeof(acCodexHomeVal));
  dm_crypto_zero(acCodexHomeEnv, sizeof(acCodexHomeEnv));
  return iRc;
}
