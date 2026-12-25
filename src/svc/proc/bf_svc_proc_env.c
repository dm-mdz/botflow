/**
 ******************************************************************************
 * @file    bf_svc_proc_env.c
 * @brief   M1 环境变量安全构建与释放擦零（白名单 + 8 项密钥黑名单 + SSH_AUTH_SOCK 豁免 +
 * 硬体积上限）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.proc"

#include "bf_svc_proc.h"
#include "bf_mem_tags.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/crypto.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>
#include <dm/screen.h>

#include <stdio.h>
#include <string.h>

#define BF_PROC_E_BIN_MISSING (-201003)
#define BF_PROC_E_BAD_CWD (-201006)

#define BF__PROC_ENV_MAX_ENTRIES 256u
#define BF__PROC_ENV_MAX_ITEM_BYTES 8192u
#define BF__PROC_ENV_MAX_PATH_BYTES 32768u
#define BF__PROC_ENV_MAX_TOTAL_BYTES 65536u
#define BF__PROC_PATH_CAP 1024u

static char bf__env_ascii_upper(dm_in char cCh)
{
  if ((cCh >= 'a') && (cCh <= 'z'))
  {
    return (char)(cCh - ('a' - 'A'));
  }
  return cCh;
}

static bool_t bf__env_ieq_n(dm_in const char *pcA, dm_in size_t uLenA, dm_in const char *pcB)
{
  size_t uLenB = strlen(pcB);
  size_t uIdx = 0u;

  if (uLenA != uLenB)
  {
    return DM_FALSE;
  }
  for (uIdx = 0u; uIdx < uLenA; uIdx++)
  {
    if (bf__env_ascii_upper(pcA[uIdx]) != bf__env_ascii_upper(pcB[uIdx]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t bf__env_ieq_nn(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uLen)
{
  size_t uIdx = 0u;

  for (uIdx = 0u; uIdx < uLen; uIdx++)
  {
    if (bf__env_ascii_upper(pcA[uIdx]) != bf__env_ascii_upper(pcB[uIdx]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t bf__env_icontains_n(dm_in const char *pcHay, dm_in size_t uHayLen,
                                  dm_in const char *pcNeedle)
{
  size_t uNeedleLen = strlen(pcNeedle);
  size_t uIdx = 0u;

  if ((0u == uNeedleLen) || (uNeedleLen > uHayLen))
  {
    return DM_FALSE;
  }
  for (uIdx = 0u; uIdx <= (uHayLen - uNeedleLen); uIdx++)
  {
    if (DM_TRUE == bf__env_ieq_nn(pcHay + uIdx, pcNeedle, uNeedleLen))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf__env_is_whitelisted(dm_in const char *pcKey, dm_in size_t uKeyLen)
{
  static const char *const s_apcAllow[] = {
      /* POSIX */
      "PATH", "HOME", "USER", "LOGNAME", "SHELL", "LANG", "LC_ALL", "LC_CTYPE", "LC_COLLATE",
      "LC_MESSAGES", "LC_MONETARY", "LC_NUMERIC", "LC_TIME", "TMPDIR", "TERM", "COLORTERM",
      "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "SSH_AUTH_SOCK",
      /* Windows */
      "SYSTEMROOT", "WINDIR", "COMSPEC", "USERPROFILE", "HOMEDRIVE", "HOMEPATH", "APPDATA",
      "LOCALAPPDATA", "PROGRAMDATA", "PROGRAMFILES", "PROGRAMFILES(X86)", "TEMP", "TMP", "PATHEXT",
      "USERNAME", "COMPUTERNAME", "NUMBER_OF_PROCESSORS", "OS", "SYSTEMDRIVE", "PSMODULEPATH",
      /* Proxy & Runtime */
      "HTTP_PROXY", "HTTPS_PROXY", "NO_PROXY", "ALL_PROXY", "PYTHONUNBUFFERED"};
  size_t uIdx = 0u;

  for (uIdx = 0u; uIdx < ARRAY_SIZE(s_apcAllow); uIdx++)
  {
    if (DM_TRUE == bf__env_ieq_n(pcKey, uKeyLen, s_apcAllow[uIdx]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf__env_is_secret_key(dm_in const char *pcKey, dm_in size_t uKeyLen)
{
  static const char *const s_apcDeny[] = {"KEY",    "TOKEN", "SECRET",     "PASSWORD",
                                          "PASSWD", "AUTH",  "CREDENTIAL", "COOKIE"};
  size_t uIdx = 0u;

  if (DM_TRUE == bf__env_ieq_n(pcKey, uKeyLen, "SSH_AUTH_SOCK"))
  {
    return DM_FALSE;
  }
  for (uIdx = 0u; uIdx < ARRAY_SIZE(s_apcDeny); uIdx++)
  {
    if (DM_TRUE == bf__env_icontains_n(pcKey, uKeyLen, s_apcDeny[uIdx]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int bf__env_check_entry_len(dm_in const char *pcKey, dm_in size_t uKeyLen,
                                   dm_in size_t uEntryLen)
{
  size_t uLim = bf__env_ieq_n(pcKey, uKeyLen, "PATH") ? BF__PROC_ENV_MAX_PATH_BYTES
                                                      : BF__PROC_ENV_MAX_ITEM_BYTES;
  if (uEntryLen > uLim)
  {
    return DM_OVERFLOW;
  }
  return DM_OK;
}

static int bf__env_upsert_entry(dm_io char **ppcArr, dm_io size_t *puCount, dm_io size_t *puBytes,
                                dm_in const char *pcEntry, dm_in size_t uKeyLen)
{
  size_t uEntryLen = strlen(pcEntry);
  size_t uIdx = 0u;
  bool_t bWinEnv = (0 == strcmp(dm_os_platform_tag(), "windows")) ? DM_TRUE : DM_FALSE;
  char *pcCopy = NULL;
  int iRc = DM_OK;

  iRc = bf__env_check_entry_len(pcEntry, uKeyLen, uEntryLen);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  for (uIdx = 0u; uIdx < *puCount; uIdx++)
  {
    const char *pcEq = strchr(ppcArr[uIdx], '=');
    size_t uCurKeyLen = (NULL != pcEq) ? (size_t)(pcEq - ppcArr[uIdx]) : 0u;
    bool_t bKeyMatch = DM_FALSE;
    if (uCurKeyLen == uKeyLen)
    {
      bKeyMatch = (DM_TRUE == bWinEnv)
                      ? bf__env_ieq_nn(ppcArr[uIdx], pcEntry, uKeyLen)
                      : ((0 == memcmp(ppcArr[uIdx], pcEntry, uKeyLen)) ? DM_TRUE : DM_FALSE);
    }
    if (DM_TRUE == bKeyMatch)
    {
      size_t uOldLen = strlen(ppcArr[uIdx]) + 1u;
      size_t uNewTotal = (*puBytes - uOldLen) + uEntryLen + 1u;
      if (uNewTotal > BF__PROC_ENV_MAX_TOTAL_BYTES)
      {
        return DM_OVERFLOW;
      }
      pcCopy = (char *)dm_malloc_tag(uEntryLen + 1u, BF_MEM_TAG_PROC);
      if (NULL == pcCopy)
      {
        return DM_ALLOC;
      }
      memcpy(pcCopy, pcEntry, uEntryLen + 1u);
      dm_crypto_zero(ppcArr[uIdx], strlen(ppcArr[uIdx]));
      dm_free_tag(ppcArr[uIdx]);
      ppcArr[uIdx] = pcCopy;
      *puBytes = uNewTotal;
      return DM_OK;
    }
  }

  if ((*puCount >= BF__PROC_ENV_MAX_ENTRIES) ||
      ((*puBytes + uEntryLen + 1u) > BF__PROC_ENV_MAX_TOTAL_BYTES))
  {
    return DM_OVERFLOW;
  }
  pcCopy = (char *)dm_malloc_tag(uEntryLen + 1u, BF_MEM_TAG_PROC);
  if (NULL == pcCopy)
  {
    return DM_ALLOC;
  }
  memcpy(pcCopy, pcEntry, uEntryLen + 1u);
  ppcArr[*puCount] = pcCopy;
  (*puCount)++;
  ppcArr[*puCount] = NULL;
  *puBytes += uEntryLen + 1u;
  return DM_OK;
}

static int bf__env_ensure_default(dm_io char **ppcOut, dm_io size_t *puCount, dm_io size_t *puBytes,
                                  dm_in const char *pcKey, dm_in const char *pcKv)
{
  size_t uChk = 0u;
  for (uChk = 0u; uChk < *puCount; uChk++)
  {
    const char *pcEq = strchr(ppcOut[uChk], '=');
    size_t uKeyLen = (NULL != pcEq) ? (size_t)(pcEq - ppcOut[uChk]) : 0u;
    if (DM_TRUE == bf__env_ieq_n(ppcOut[uChk], uKeyLen, pcKey))
    {
      return DM_OK;
    }
  }
  return bf__env_upsert_entry(ppcOut, puCount, puBytes, pcKv, strlen(pcKey));
}

int proc_env_build(dm_in const char *const *ppcAdd, dm_in bool_t bPty, dm_out char ***pppcEnv)
{
  char **ppcOut = NULL;
  dm_env_item_st *pstHost = NULL;
  int iHostCount = 0;
  size_t uCount = 0u;
  size_t uBytes = 0u;
  int iIdx = 0;
  int iRc = DM_OK;

  if (NULL == pppcEnv)
  {
    return DM_INVALID;
  }
  *pppcEnv = NULL;

  ppcOut = (char **)dm_calloc_tag(BF__PROC_ENV_MAX_ENTRIES + 1u, sizeof(char *), BF_MEM_TAG_PROC);
  if (NULL == ppcOut)
  {
    return DM_ALLOC;
  }

  if (0 == dm_os_environ(&pstHost, &iHostCount))
  {
    for (iIdx = 0; iIdx < iHostCount; iIdx++)
    {
      const char *pcName = pstHost[iIdx].name;
      const char *pcVal = pstHost[iIdx].value;
      size_t uNameLen = 0u;
      size_t uValLen = 0u;
      size_t uEntryLen = 0u;
      char *pcTmp = NULL;

      if ((NULL == pcName) || ('\0' == pcName[0]) || (NULL == pcVal))
      {
        continue;
      }
      uNameLen = strlen(pcName);
      if ((DM_FALSE == bf__env_is_whitelisted(pcName, uNameLen)) ||
          (DM_TRUE == bf__env_is_secret_key(pcName, uNameLen)))
      {
        continue;
      }
      uValLen = strlen(pcVal);
      uEntryLen = uNameLen + 1u + uValLen;
      iRc = bf__env_check_entry_len(pcName, uNameLen, uEntryLen);
      if (DM_OK != iRc)
      {
        dm_os_free_environ(pstHost, iHostCount);
        proc_env_free(ppcOut);
        return iRc;
      }
      pcTmp = (char *)dm_malloc_tag(uEntryLen + 1u, BF_MEM_TAG_PROC);
      if (NULL == pcTmp)
      {
        dm_os_free_environ(pstHost, iHostCount);
        proc_env_free(ppcOut);
        return DM_ALLOC;
      }
      memcpy(pcTmp, pcName, uNameLen);
      pcTmp[uNameLen] = '=';
      memcpy(pcTmp + uNameLen + 1u, pcVal, uValLen + 1u);
      iRc = bf__env_upsert_entry(ppcOut, &uCount, &uBytes, pcTmp, uNameLen);
      dm_crypto_zero(pcTmp, uEntryLen);
      dm_free_tag(pcTmp);
      if (DM_OK != iRc)
      {
        dm_os_free_environ(pstHost, iHostCount);
        proc_env_free(ppcOut);
        return iRc;
      }
    }
    dm_os_free_environ(pstHost, iHostCount);
  }

  if (NULL != ppcAdd)
  {
    size_t uAddIdx = 0u;
    for (uAddIdx = 0u; NULL != ppcAdd[uAddIdx]; uAddIdx++)
    {
      const char *pcEntry = ppcAdd[uAddIdx];
      const char *pcEq = strchr(pcEntry, '=');
      size_t uKeyLen = 0u;

      if ((NULL == pcEq) || (pcEq == pcEntry))
      {
        proc_env_free(ppcOut);
        return DM_INVALID;
      }
      uKeyLen = (size_t)(pcEq - pcEntry);
      iRc = bf__env_upsert_entry(ppcOut, &uCount, &uBytes, pcEntry, uKeyLen);
      if (DM_OK != iRc)
      {
        proc_env_free(ppcOut);
        return iRc;
      }
    }
  }

  iRc = bf__env_ensure_default(ppcOut, &uCount, &uBytes, "PYTHONUNBUFFERED", "PYTHONUNBUFFERED=1");
  if (DM_OK != iRc)
  {
    proc_env_free(ppcOut);
    return iRc;
  }

  if (DM_TRUE == bPty)
  {
    iRc = bf__env_ensure_default(ppcOut, &uCount, &uBytes, "TERM", "TERM=xterm-256color");
    if (DM_OK != iRc)
    {
      proc_env_free(ppcOut);
      return iRc;
    }
  }

  *pppcEnv = ppcOut;
  return DM_OK;
}

void proc_env_free(dm_io char **ppcEnv)
{
  size_t uIdx = 0u;

  if (NULL == ppcEnv)
  {
    return;
  }
  for (uIdx = 0u; NULL != ppcEnv[uIdx]; uIdx++)
  {
    dm_crypto_zero(ppcEnv[uIdx], strlen(ppcEnv[uIdx]));
    dm_free_tag(ppcEnv[uIdx]);
  }
  dm_free_tag(ppcEnv);
  return;
}

/* ============================ 路径预检、可执行解析与隔离短命令 ============================ */

int bf__proc_check_cwd(dm_in const char *pcCwd)
{
  dm_fs_st stReq;
  int iStatRc = 0;
  uint32 u32Type = 0u;

  if ((NULL == pcCwd) || ('\0' == pcCwd[0]))
  {
    return DM_OK;
  }
  memset(&stReq, 0, sizeof(stReq));
  iStatRc = dm_fs_stat(NULL, &stReq, pcCwd, NULL);
  u32Type = (0 == iStatRc) ? (uint32)(stReq.statbuf.st_mode & S_IFMT) : 0u;
  dm_fs_req_cleanup(&stReq);
  if ((0 != iStatRc) || (S_IFDIR != u32Type))
  {
    return BF_PROC_E_BAD_CWD;
  }
  return DM_OK;
}

static bool_t bf__proc_is_exec_file(dm_in const char *pcPath, dm_in bool_t bWinStyle)
{
  dm_fs_st stReq;
  int iStatRc = 0;
  uint64 u64Mode = 0u;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stReq, 0, sizeof(stReq));
  iStatRc = dm_fs_stat(NULL, &stReq, pcPath, NULL);
  u64Mode = (0 == iStatRc) ? (uint64)stReq.statbuf.st_mode : 0u;
  dm_fs_req_cleanup(&stReq);
  if ((0 != iStatRc) || (S_IFREG != (uint32)(u64Mode & (uint64)S_IFMT)))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bWinStyle)
  {
    return DM_TRUE;
  }
  return (0u != (u64Mode & 0111ull)) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__proc_path_has_drive_or_semi(dm_in const char *pcPath)
{
  if (NULL == pcPath)
  {
    return DM_FALSE;
  }
  if ((NULL != strchr(pcPath, ';')) || (NULL != strchr(pcPath, '\\')))
  {
    return DM_TRUE;
  }
  if (('\0' != pcPath[0]) && (':' == pcPath[1]) && (('/' == pcPath[2]) || ('\\' == pcPath[2])))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf__proc_has_win_exec_ext(dm_in const char *pcPath, dm_in size_t uLen)
{
  static const char *const s_apcWinExts[] = {".exe", ".cmd", ".bat", ".com"};
  size_t uI = 0u;

  if (uLen < 4u)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < ARRAY_SIZE(s_apcWinExts); uI++)
  {
    if (DM_TRUE == bf__env_ieq_nn(pcPath + uLen - 4u, s_apcWinExts[uI], 4u))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf__proc_try_exact_exec(dm_in const char *pcBase, dm_in size_t uBaseLen,
                                      dm_in bool_t bWinStyle, dm_out char *pcResolved,
                                      dm_in size_t uCap)
{
  if (DM_TRUE == bf__proc_is_exec_file(pcBase, bWinStyle))
  {
    if ((uBaseLen + 1u) > uCap)
    {
      return DM_FALSE;
    }
    memcpy(pcResolved, pcBase, uBaseLen + 1u);
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf__proc_try_pathext(dm_in const char *pcBase, dm_in const char *pcPathext,
                                   dm_in bool_t bWinStyle, dm_out char *pcResolved,
                                   dm_in size_t uCap)
{
  size_t uBaseLen = strlen(pcBase);
  bool_t bHasWinExt = DM_FALSE;
  const char *pcExts = NULL;
  const char *pcCur = NULL;

  if (DM_FALSE == bWinStyle)
  {
    return bf__proc_try_exact_exec(pcBase, uBaseLen, DM_FALSE, pcResolved, uCap);
  }
  bHasWinExt = bf__proc_has_win_exec_ext(pcBase, uBaseLen);
  if ((DM_TRUE == bHasWinExt) &&
      (DM_TRUE == bf__proc_try_exact_exec(pcBase, uBaseLen, DM_TRUE, pcResolved, uCap)))
  {
    return DM_TRUE;
  }

  pcExts = ((NULL != pcPathext) && ('\0' != pcPathext[0])) ? pcPathext : ".EXE;.CMD;.BAT;.COM";
  pcCur = pcExts;
  while (NULL != pcCur)
  {
    const char *pcExt = pcCur;
    const char *pcNext = strchr(pcCur, ';');
    size_t uExtLen = (NULL != pcNext) ? (size_t)(pcNext - pcCur) : strlen(pcCur);
    int iN = 0;
    size_t uK = 0u;
    bool_t bChanged = DM_FALSE;

    pcCur = (NULL != pcNext) ? (pcNext + 1) : NULL;
    if ((0u == uExtLen) || ((uBaseLen + uExtLen + 1u) > uCap))
    {
      continue;
    }
    iN = snprintf(pcResolved, uCap, "%s%.*s", pcBase, (int)uExtLen, pcExt);
    if ((iN <= 0) || ((size_t)iN >= uCap))
    {
      continue;
    }
    if (DM_TRUE == bf__proc_is_exec_file(pcResolved, DM_TRUE))
    {
      return DM_TRUE;
    }
    /* 大小写敏感文件系统兼容（同时探测小写后缀如 .exe/.cmd/.bat） */
    for (uK = uBaseLen; uK < (size_t)iN; uK++)
    {
      if ((pcResolved[uK] >= 'A') && (pcResolved[uK] <= 'Z'))
      {
        pcResolved[uK] = (char)(pcResolved[uK] + ('a' - 'A'));
        bChanged = DM_TRUE;
      }
    }
    if ((DM_TRUE == bChanged) && (DM_TRUE == bf__proc_is_exec_file(pcResolved, DM_TRUE)))
    {
      return DM_TRUE;
    }
  }
  if (DM_FALSE == bHasWinExt)
  {
    return bf__proc_try_exact_exec(pcBase, uBaseLen, DM_TRUE, pcResolved, uCap);
  }
  return DM_FALSE;
}

int bf__proc_resolve_program(dm_in const char *pcProgram, dm_out char *pcResolved,
                             dm_in size_t uCap)
{
  size_t uProgLen = 0u;
  char *pcPathEnv = NULL;
  char acPathext[256];
  size_t uPathextSize = sizeof(acPathext);
  bool_t bHasPathext = DM_FALSE;
  bool_t bIsWinHost = (0 == strcmp(dm_os_platform_tag(), "windows")) ? DM_TRUE : DM_FALSE;
  bool_t bWinStyle = DM_FALSE;
  size_t uPathSize = BF__PROC_ENV_MAX_PATH_BYTES + 1u;
  char cSep = ':';
  const char *pcCur = NULL;
  int iRc = 0;

  if ((NULL == pcProgram) || ('\0' == pcProgram[0]))
  {
    return BF_PROC_E_BIN_MISSING;
  }
  acPathext[0] = '\0';
  if ((0 == dm_os_getenv("PATHEXT", acPathext, &uPathextSize)) && ('\0' != acPathext[0]))
  {
    bHasPathext = DM_TRUE;
  }
  bWinStyle = (DM_TRUE == bIsWinHost) || (DM_TRUE == bHasPathext) ||
              bf__proc_path_has_drive_or_semi(pcProgram);

  uProgLen = strlen(pcProgram);
  if ((NULL != strchr(pcProgram, '/')) || (NULL != strchr(pcProgram, '\\')))
  {
    if (DM_TRUE == bf__proc_try_pathext(pcProgram, acPathext, bWinStyle, pcResolved, uCap))
    {
      return DM_OK;
    }
    return ((uProgLen + 1u) > uCap) ? DM_OVERFLOW : BF_PROC_E_BIN_MISSING;
  }

  pcPathEnv = (char *)dm_malloc_tag(uPathSize, BF_MEM_TAG_PROC);
  if (NULL == pcPathEnv)
  {
    return DM_ALLOC;
  }
  iRc = dm_os_getenv("PATH", pcPathEnv, &uPathSize);
  if (0 != iRc)
  {
    dm_free_tag(pcPathEnv);
    return BF_PROC_E_BIN_MISSING;
  }

  if ((DM_TRUE == bIsWinHost) || (DM_TRUE == bHasPathext) ||
      (DM_TRUE == bf__proc_path_has_drive_or_semi(pcPathEnv)))
  {
    bWinStyle = DM_TRUE;
    cSep = ';';
  }
  pcCur = pcPathEnv;
  while (NULL != pcCur)
  {
    const char *pcNext = strchr(pcCur, cSep);
    size_t uDirLen = (NULL != pcNext) ? (size_t)(pcNext - pcCur) : strlen(pcCur);
    while ((uDirLen > 1u) && (('/' == pcCur[uDirLen - 1u]) || ('\\' == pcCur[uDirLen - 1u])))
    {
      uDirLen--;
    }
    if ((uDirLen > 0u) && ((uDirLen + 1u + uProgLen + 1u) <= BF__PROC_PATH_CAP))
    {
      char acCand[BF__PROC_PATH_CAP];
      char cDirSep = (DM_TRUE == bIsWinHost) ? '\\' : '/';
      int iN =
          snprintf(acCand, sizeof(acCand), "%.*s%c%s", (int)uDirLen, pcCur, cDirSep, pcProgram);
      if ((iN > 0) && ((size_t)iN < sizeof(acCand)) &&
          (DM_TRUE == bf__proc_try_pathext(acCand, acPathext, bWinStyle, pcResolved, uCap)))
      {
        dm_free_tag(pcPathEnv);
        return DM_OK;
      }
    }
    pcCur = (NULL != pcNext) ? (pcNext + 1) : NULL;
  }

  dm_free_tag(pcPathEnv);
  return BF_PROC_E_BIN_MISSING;
}

static int bf__proc_run_isolated_work(dm_in const dm_proc_opt_st *pstOpt, dm_out char *pcOut,
                                      dm_in size_t uCap, dm_out size_t *puOutLen,
                                      dm_out dm_proc_res_st *pstRes)
{
  return dm_proc_run_isolated(pstOpt, pcOut, uCap, puOutLen, pstRes);
}

int proc_run_isolated(dm_in const dm_proc_opt_st *pstOpt, dm_out char *pcOut, dm_in size_t uCap,
                      dm_out size_t *puOutLen, dm_out dm_proc_res_st *pstRes)
{
  char acResolved[BF__PROC_PATH_CAP];
  dm_proc_opt_st stEff;
  char **ppcSafeEnv = NULL;
  int iRc = DM_OK;

  if (DM_TRUE == dm_in_loop())
  {
    BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "PROC_RUN_ON_MAIN_LOOP", .i32Rc = DM_PERM}), NULL);
    return DM_PERM;
  }
  if ((NULL == pstOpt) || (NULL == pstOpt->pcExe) || ('\0' == pstOpt->pcExe[0]) || (NULL == pstRes))
  {
    return DM_INVALID;
  }

  iRc = bf__proc_check_cwd(pstOpt->pcCwd);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf__proc_resolve_program(pstOpt->pcExe, acResolved, sizeof(acResolved));
  if (DM_OK != iRc)
  {
    return iRc;
  }

  stEff = *pstOpt;
  stEff.pcExe = acResolved;
  if (NULL == stEff.ppcEnv)
  {
    iRc = proc_env_build(NULL, DM_FALSE, &ppcSafeEnv);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    stEff.ppcEnv = (const char *const *)ppcSafeEnv;
  }

  iRc = bf__proc_run_isolated_work(&stEff, pcOut, uCap, puOutLen, pstRes);
  if (NULL != ppcSafeEnv)
  {
    proc_env_free(ppcSafeEnv);
  }
  return iRc;
}

/* ============================ 同模块内部字符串与 JSON 缓冲辅助 ============================ */

char *bf__dup_str_tag(dm_in const char *pcSrc)
{
  size_t uLen = 0u;
  char *pcCopy = NULL;

  if (NULL == pcSrc)
  {
    return NULL;
  }
  uLen = strlen(pcSrc);
  pcCopy = (char *)dm_malloc_tag(uLen + 1u, BF_MEM_TAG_PROC);
  if (NULL == pcCopy)
  {
    return NULL;
  }
  memcpy(pcCopy, pcSrc, uLen + 1u);
  return pcCopy;
}

char **bf__dup_strv_tag(dm_in const char *const *ppcSrc)
{
  size_t uCount = 0u;
  size_t uIdx = 0u;
  char **ppcOut = NULL;

  if (NULL == ppcSrc)
  {
    return NULL;
  }
  while (NULL != ppcSrc[uCount])
  {
    uCount++;
  }
  ppcOut = (char **)dm_calloc_tag(uCount + 1u, sizeof(char *), BF_MEM_TAG_PROC);
  if (NULL == ppcOut)
  {
    return NULL;
  }
  for (uIdx = 0u; uIdx < uCount; uIdx++)
  {
    ppcOut[uIdx] = bf__dup_str_tag(ppcSrc[uIdx]);
    if (NULL == ppcOut[uIdx])
    {
      size_t uClean = 0u;
      for (uClean = 0u; uClean < uIdx; uClean++)
      {
        dm_crypto_zero(ppcOut[uClean], strlen(ppcOut[uClean]));
        dm_free_tag(ppcOut[uClean]);
      }
      dm_free_tag(ppcOut);
      return NULL;
    }
  }
  ppcOut[uCount] = NULL;
  return ppcOut;
}

void bf__free_strv_tag(dm_io char **ppcVec, dm_in bool_t bZero)
{
  size_t uIdx = 0u;

  if (NULL == ppcVec)
  {
    return;
  }
  for (uIdx = 0u; NULL != ppcVec[uIdx]; uIdx++)
  {
    if (DM_TRUE == bZero)
    {
      dm_crypto_zero(ppcVec[uIdx], strlen(ppcVec[uIdx]));
    }
    dm_free_tag(ppcVec[uIdx]);
  }
  dm_free_tag(ppcVec);
  return;
}

void bf__copy_label(dm_out char acDst[48], dm_in const char *pcLabel, dm_in const char *pcProgram)
{
  const char *pcSrc = pcLabel;

  if ((NULL == pcSrc) || ('\0' == pcSrc[0]))
  {
    pcSrc = (NULL != pcProgram) ? pcProgram : "proc";
    if ('\0' != pcSrc[0])
    {
      const char *pcSlash1 = strrchr(pcSrc, '/');
      const char *pcSlash2 = strrchr(pcSrc, '\\');
      const char *pcBase = pcSlash1;
      if ((NULL != pcSlash2) && ((NULL == pcBase) || (pcSlash2 > pcBase)))
      {
        pcBase = pcSlash2;
      }
      if ((NULL != pcBase) && ('\0' != pcBase[1]))
      {
        pcSrc = pcBase + 1;
      }
    }
  }
  bf_str_copy(acDst, 48u, pcSrc);
  return;
}
