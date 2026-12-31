/**
 ******************************************************************************
 * @file    fs_path.c
 * @brief   dm 跨平台路径规范化与根目录越权校验实现（纯 Layer 0 适配层调用，零 OS 宏）。
 ******************************************************************************
 */

#include <dm/fs_util.h>
#include <dm.h>

#include <string.h>

#define DM__FS_PATH_FLAG_MASK (DM_FS_PATH_ALLOW_NONEXISTENT | DM_FS_PATH_CASE_INSENSITIVE)
#define DM__FS_MAX_SEGS (DM_FS_PATH_MAX / 2u)

typedef struct dm__fs_seg
{
  const char *pcPtr;
  size_t uLen;
} dm__fs_seg_st;

static bool_t dm__fs_is_sep(dm_in char cCh)
{
  return (('/' == cCh) || ('\\' == cCh)) ? DM_TRUE : DM_FALSE;
}

static bool_t dm__fs_is_ascii_alpha(dm_in char cCh)
{
  return (((cCh >= 'A') && (cCh <= 'Z')) || ((cCh >= 'a') && (cCh <= 'z'))) ? DM_TRUE : DM_FALSE;
}

static char dm__fs_ascii_lower(dm_in char cCh)
{
  if ((cCh >= 'A') && (cCh <= 'Z'))
  {
    return (char)((cCh - 'A') + 'a');
  }
  return cCh;
}

static bool_t dm__fs_ascii_ieq_n(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uLen)
{
  size_t uIdx = 0u;

  for (uIdx = 0u; uIdx < uLen; uIdx++)
  {
    if (dm__fs_ascii_lower(pcA[uIdx]) != dm__fs_ascii_lower(pcB[uIdx]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static int dm__fs_map_path_err(dm_in int iFsRc)
{
  if (DM_ENOENT == iFsRc)
  {
    return DM_NOT_FOUND;
  }
  if ((DM_EACCES == iFsRc) || (DM_EPERM == iFsRc) || (DM_ELOOP == iFsRc))
  {
    return DM_PERM;
  }
  if ((DM_ENOTDIR == iFsRc) || (DM_EINVAL == iFsRc))
  {
    return DM_INVALID;
  }
  if (DM_ENAMETOOLONG == iFsRc)
  {
    return DM_OVERFLOW;
  }
  return DM_IO;
}

static bool_t dm__fs_is_device_prefix(dm_in const char *pcPath, dm_in size_t uLen)
{
  if ((uLen < 3u) || (DM_FALSE == dm__fs_is_sep(pcPath[0])) ||
      (DM_FALSE == dm__fs_is_sep(pcPath[1])))
  {
    return DM_FALSE;
  }
  if (('?' != pcPath[2]) && ('.' != pcPath[2]))
  {
    return DM_FALSE;
  }
  return ((3u == uLen) || (DM_TRUE == dm__fs_is_sep(pcPath[3]))) ? DM_TRUE : DM_FALSE;
}

static int dm__fs_parse_unc_prefix(dm_in const char *pcPath, dm_in size_t uLen,
                                   dm_out char *pcPrefix, dm_out size_t *puPrefixLen,
                                   dm_out size_t *puPos)
{
  size_t uPos = 2u;
  size_t uSrvStart = 0u;
  size_t uSrvLen = 0u;
  size_t uShrStart = 0u;
  size_t uShrLen = 0u;
  size_t uOut = 0u;

  uSrvStart = uPos;
  while ((uPos < uLen) && (DM_FALSE == dm__fs_is_sep(pcPath[uPos])))
  {
    uPos++;
  }
  uSrvLen = uPos - uSrvStart;
  if ((0u == uSrvLen) || ((1u == uSrvLen) && ('.' == pcPath[uSrvStart])) ||
      ((2u == uSrvLen) && ('.' == pcPath[uSrvStart]) && ('.' == pcPath[uSrvStart + 1u])))
  {
    return DM_INVALID;
  }
  if (uPos >= uLen)
  {
    return DM_INVALID; /* 残缺 UNC 根（"//srv"） */
  }
  while ((uPos < uLen) && (DM_TRUE == dm__fs_is_sep(pcPath[uPos])))
  {
    uPos++;
  }
  uShrStart = uPos;
  while ((uPos < uLen) && (DM_FALSE == dm__fs_is_sep(pcPath[uPos])))
  {
    uPos++;
  }
  uShrLen = uPos - uShrStart;
  if ((0u == uShrLen) || ((1u == uShrLen) && ('.' == pcPath[uShrStart])) ||
      ((2u == uShrLen) && ('.' == pcPath[uShrStart]) && ('.' == pcPath[uShrStart + 1u])))
  {
    return DM_INVALID;
  }

  uOut = 2u + uSrvLen + 1u + uShrLen;
  if (uOut >= DM_FS_PATH_MAX)
  {
    return DM_OVERFLOW;
  }
  pcPrefix[0] = '/';
  pcPrefix[1] = '/';
  memcpy(pcPrefix + 2u, pcPath + uSrvStart, uSrvLen);
  pcPrefix[2u + uSrvLen] = '/';
  memcpy(pcPrefix + 3u + uSrvLen, pcPath + uShrStart, uShrLen);
  pcPrefix[uOut] = '\0';
  *puPrefixLen = uOut;
  *puPos = uPos;
  return DM_OK;
}

static int dm__fs_parse_root(dm_in const char *pcPath, dm_in size_t uLen, dm_out char *pcPrefix,
                             dm_out size_t *puPrefixLen, dm_out size_t *puPos)
{
  if (DM_TRUE == dm__fs_is_device_prefix(pcPath, uLen))
  {
    return DM_INVALID;
  }
  if ((uLen >= 2u) && (DM_TRUE == dm__fs_is_ascii_alpha(pcPath[0])) && (':' == pcPath[1]))
  {
    if ((uLen < 3u) || (DM_FALSE == dm__fs_is_sep(pcPath[2])))
    {
      return DM_INVALID; /* 拒收 Windows 盘符相对路径如 "C:" / "C:foo" */
    }
    pcPrefix[0] = pcPath[0];
    pcPrefix[1] = ':';
    pcPrefix[2] = '/';
    pcPrefix[3] = '\0';
    *puPrefixLen = 3u;
    *puPos = 3u;
    return DM_OK;
  }
  if ((uLen >= 2u) && (DM_TRUE == dm__fs_is_sep(pcPath[0])) &&
      (DM_TRUE == dm__fs_is_sep(pcPath[1])))
  {
    if ((2u == uLen) || (DM_TRUE == dm__fs_is_sep(pcPath[2])))
    {
      pcPrefix[0] = '/';
      pcPrefix[1] = '\0';
      *puPrefixLen = 1u;
      *puPos = 2u;
      return DM_OK;
    }
    return dm__fs_parse_unc_prefix(pcPath, uLen, pcPrefix, puPrefixLen, puPos);
  }
  if (DM_TRUE == dm__fs_is_sep(pcPath[0]))
  {
    pcPrefix[0] = '/';
    pcPrefix[1] = '\0';
    *puPrefixLen = 1u;
    *puPos = 1u;
    return DM_OK;
  }
  pcPrefix[0] = '\0';
  *puPrefixLen = 0u;
  *puPos = 0u;
  return DM_OK;
}

int dm_fs_path_normalize(dm_in const char *pcPath, dm_out char *pcOut, dm_in size_t uCap)
{
  char acPrefix[DM_FS_PATH_MAX];
  char acTmp[DM_FS_PATH_MAX];
  dm__fs_seg_st astSegs[DM__FS_MAX_SEGS];
  size_t uInLen = 0u;
  size_t uPrefixLen = 0u;
  size_t uPos = 0u;
  size_t uSegCount = 0u;
  size_t uOutLen = 0u;
  size_t uIdx = 0u;
  int iRc = DM_OK;

  if ((NULL == pcPath) || ('\0' == pcPath[0]) || (NULL == pcOut) || (0u == uCap))
  {
    return DM_INVALID;
  }
  uInLen = strlen(pcPath);
  if (uInLen >= DM_FS_PATH_MAX)
  {
    return DM_OVERFLOW;
  }

  iRc = dm__fs_parse_root(pcPath, uInLen, acPrefix, &uPrefixLen, &uPos);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  while (uPos < uInLen)
  {
    size_t uSegStart = 0u;
    size_t uSegLen = 0u;

    while ((uPos < uInLen) && (DM_TRUE == dm__fs_is_sep(pcPath[uPos])))
    {
      uPos++;
    }
    if (uPos >= uInLen)
    {
      break;
    }
    uSegStart = uPos;
    while ((uPos < uInLen) && (DM_FALSE == dm__fs_is_sep(pcPath[uPos])))
    {
      uPos++;
    }
    uSegLen = uPos - uSegStart;

    if ((1u == uSegLen) && ('.' == pcPath[uSegStart]))
    {
      continue;
    }
    if ((2u == uSegLen) && ('.' == pcPath[uSegStart]) && ('.' == pcPath[uSegStart + 1u]))
    {
      if (0u == uSegCount)
      {
        return DM_INVALID; /* 试图越过起点根 */
      }
      uSegCount--;
      continue;
    }
    if (uSegCount >= DM__FS_MAX_SEGS)
    {
      return DM_OVERFLOW;
    }
    astSegs[uSegCount].pcPtr = pcPath + uSegStart;
    astSegs[uSegCount].uLen = uSegLen;
    uSegCount++;
  }

  if (uPrefixLen > 0u)
  {
    memcpy(acTmp, acPrefix, uPrefixLen);
    uOutLen = uPrefixLen;
  }
  if (0u == uSegCount)
  {
    if (0u == uPrefixLen)
    {
      acTmp[0] = '.';
      uOutLen = 1u;
    }
  }
  else
  {
    for (uIdx = 0u; uIdx < uSegCount; uIdx++)
    {
      size_t uNeedSep = ((uOutLen > 0u) && ('/' != acTmp[uOutLen - 1u])) ? 1u : 0u;
      if ((uOutLen + uNeedSep + astSegs[uIdx].uLen) >= DM_FS_PATH_MAX)
      {
        return DM_OVERFLOW;
      }
      if (1u == uNeedSep)
      {
        acTmp[uOutLen++] = '/';
      }
      memcpy(acTmp + uOutLen, astSegs[uIdx].pcPtr, astSegs[uIdx].uLen);
      uOutLen += astSegs[uIdx].uLen;
    }
  }

  acTmp[uOutLen] = '\0';
  if ((uOutLen + 1u) > uCap)
  {
    return DM_OVERFLOW;
  }
  memcpy(pcOut, acTmp, uOutLen + 1u);
  return DM_OK;
}

static int dm__fs_realpath_norm(dm_in const char *pcPath, dm_out char *pcOut, dm_in size_t uCap,
                                dm_out int *piRawFsRc)
{
  dm_fs_st stReq;
  const char *pcReal = NULL;
  int iFsRc = 0;
  int iRc = DM_OK;

  if ((NULL != pcOut) && (uCap > 0u))
  {
    pcOut[0] = '\0';
  }
  memset(&stReq, 0, sizeof(stReq));
  iFsRc = dm_fs_realpath(NULL, &stReq, pcPath, NULL);
  if (NULL != piRawFsRc)
  {
    *piRawFsRc = iFsRc;
  }
  if (0 != iFsRc)
  {
    dm_fs_req_cleanup(&stReq);
    return dm__fs_map_path_err(iFsRc);
  }
  pcReal = (const char *)dm_fs_get_ptr(&stReq);
  if (NULL == pcReal)
  {
    dm_fs_req_cleanup(&stReq);
    return DM_IO;
  }
  iRc = dm_fs_path_normalize(pcReal, pcOut, uCap);
  dm_fs_req_cleanup(&stReq);
  return iRc;
}

static int dm__fs_stat_copy(dm_in const char *pcPath, dm_out dm_stat_st *pstStatOut)
{
  dm_fs_st stReq;
  int iFsRc = 0;

  memset(pstStatOut, 0, sizeof(*pstStatOut));
  memset(&stReq, 0, sizeof(stReq));
  iFsRc = dm_fs_stat(NULL, &stReq, pcPath, NULL);
  if (0 != iFsRc)
  {
    dm_fs_req_cleanup(&stReq);
    return dm__fs_map_path_err(iFsRc);
  }
  *pstStatOut = *dm_fs_get_statbuf(&stReq);
  dm_fs_req_cleanup(&stReq);
  return DM_OK;
}

static int dm__fs_cand_check_and_join(dm_in const char *pcRootReal, dm_in const char *pcCandidate,
                                      dm_out char *pcJoined, dm_in size_t uCap)
{
  char acPrefix[DM_FS_PATH_MAX];
  char acNorm[DM_FS_PATH_MAX];
  size_t uCandLen = strlen(pcCandidate);
  size_t uPrefixLen = 0u;
  size_t uPos = 0u;
  size_t uRootLen = 0u;
  size_t uNormLen = 0u;
  int iRc = DM_OK;

  if (uCandLen >= DM_FS_PATH_MAX)
  {
    return DM_OVERFLOW;
  }
  iRc = dm__fs_parse_root(pcCandidate, uCandLen, acPrefix, &uPrefixLen, &uPos);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (uPos < uCandLen)
  {
    size_t uSegStart = 0u;
    size_t uSegLen = 0u;
    while ((uPos < uCandLen) && (DM_TRUE == dm__fs_is_sep(pcCandidate[uPos])))
    {
      uPos++;
    }
    if (uPos >= uCandLen)
    {
      break;
    }
    uSegStart = uPos;
    while ((uPos < uCandLen) && (DM_FALSE == dm__fs_is_sep(pcCandidate[uPos])))
    {
      uPos++;
    }
    uSegLen = uPos - uSegStart;
    if ((2u == uSegLen) && ('.' == pcCandidate[uSegStart]) && ('.' == pcCandidate[uSegStart + 1u]))
    {
      return DM_INVALID; /* 拒收任意原始 ".." 段 */
    }
  }

  iRc = dm_fs_path_normalize(pcCandidate, acNorm, sizeof(acNorm));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (uPrefixLen > 0u)
  {
    uNormLen = strlen(acNorm);
    if ((uNormLen + 1u) > uCap)
    {
      return DM_OVERFLOW;
    }
    memcpy(pcJoined, acNorm, uNormLen + 1u);
    return DM_OK;
  }

  uRootLen = strlen(pcRootReal);
  if ((1u == strlen(acNorm)) && ('.' == acNorm[0]))
  {
    if ((uRootLen + 1u) > uCap)
    {
      return DM_OVERFLOW;
    }
    memcpy(pcJoined, pcRootReal, uRootLen + 1u);
    return DM_OK;
  }
  uNormLen = strlen(acNorm);
  {
    size_t uNeedSep = ((uRootLen > 0u) && ('/' != pcRootReal[uRootLen - 1u])) ? 1u : 0u;
    if ((uRootLen + uNeedSep + uNormLen + 1u) > uCap)
    {
      return DM_OVERFLOW;
    }
    memcpy(pcJoined, pcRootReal, uRootLen + 1u);
    if (1u == uNeedSep)
    {
      pcJoined[uRootLen] = '/';
    }
    memcpy(pcJoined + uRootLen + uNeedSep, acNorm, uNormLen + 1u);
  }
  return DM_OK;
}

static size_t dm__fs_norm_root_min_len(dm_in const char *pcNormPath)
{
  char acPrefix[DM_FS_PATH_MAX];
  size_t uPrefixLen = 0u;
  size_t uPos = 0u;
  int iRc = dm__fs_parse_root(pcNormPath, strlen(pcNormPath), acPrefix, &uPrefixLen, &uPos);

  return (DM_OK == iRc) ? uPrefixLen : 0u;
}

static bool_t dm__fs_strip_last_seg(dm_io char *pcPath, dm_io size_t *puLen,
                                    dm_in size_t uRootMinLen)
{
  size_t uCur = *puLen;

  if (uCur <= uRootMinLen)
  {
    return DM_FALSE;
  }
  while (uCur > uRootMinLen)
  {
    uCur--;
    if ('/' == pcPath[uCur])
    {
      pcPath[uCur] = '\0';
      *puLen = uCur;
      return DM_TRUE;
    }
  }
  pcPath[uRootMinLen] = '\0';
  *puLen = uRootMinLen;
  return DM_TRUE;
}

/* R2-1: 统一完整目录段边界前置条件（精确分支与大小写后备分支共用，不满足立即 DM_PERM） */
static bool_t dm__fs_has_segment_boundary(dm_in const char *pcRoot, dm_in size_t uRootLen,
                                          dm_in const char *pcCand, dm_in size_t uCandLen)
{
  if (uCandLen < uRootLen)
  {
    return DM_FALSE;
  }
  if (uCandLen == uRootLen)
  {
    return DM_TRUE;
  }
  if ('/' == pcCand[uRootLen])
  {
    return DM_TRUE;
  }
  if ((uRootLen > 0u) && ('/' == pcRoot[uRootLen - 1u]))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static int dm__fs_verify_under_root(dm_in const char *pcRootReal, dm_in const dm_stat_st *pstRoot,
                                    dm_in const char *pcCandReal, dm_in uint32 u32Flags)
{
  size_t uRootLen = strlen(pcRootReal);
  size_t uCandLen = strlen(pcCandReal);
  bool_t bDriveOnlyDiff = DM_FALSE;
  char acPref[DM_FS_PATH_MAX];
  dm_stat_st stPrefStat;
  int iRc = DM_OK;

  if (DM_FALSE == dm__fs_has_segment_boundary(pcRootReal, uRootLen, pcCandReal, uCandLen))
  {
    return DM_PERM;
  }
  if (0 == memcmp(pcRootReal, pcCandReal, uRootLen))
  {
    return DM_OK;
  }
  if (DM_FALSE == dm__fs_ascii_ieq_n(pcRootReal, pcCandReal, uRootLen))
  {
    return DM_PERM;
  }
  if ((uRootLen >= 3u) && (':' == pcRootReal[1]) && ('/' == pcRootReal[2]) &&
      (0 == memcmp(pcRootReal + 1u, pcCandReal + 1u, uRootLen - 1u)))
  {
    bDriveOnlyDiff = DM_TRUE;
  }
  if ((0u == (u32Flags & DM_FS_PATH_CASE_INSENSITIVE)) && (DM_FALSE == bDriveOnlyDiff))
  {
    return DM_PERM;
  }
  if ((0u == pstRoot->st_ino) || (uRootLen >= sizeof(acPref)))
  {
    return DM_PERM;
  }

  memcpy(acPref, pcCandReal, uRootLen);
  acPref[uRootLen] = '\0';
  iRc = dm__fs_stat_copy(acPref, &stPrefStat);
  if (DM_OK != iRc)
  {
    return DM_PERM;
  }
  if ((S_IFDIR != (stPrefStat.st_mode & S_IFMT)) || (0u == stPrefStat.st_ino) ||
      (stPrefStat.st_dev != pstRoot->st_dev) || (stPrefStat.st_ino != pstRoot->st_ino))
  {
    return DM_PERM;
  }
  return DM_OK;
}

static int dm__fs_lstat_check_enoent(dm_in const char *pcProbe)
{
  dm_fs_st stLstat;
  int iFsRc = 0;

  memset(&stLstat, 0, sizeof(stLstat));
  iFsRc = dm_fs_lstat(NULL, &stLstat, pcProbe, NULL);
  dm_fs_req_cleanup(&stLstat);
  if (0 == iFsRc)
  {
    return DM_PERM; /* 节点存在但 realpath 报 ENOENT -> 悬空符号链接/损坏重解析点 */
  }
  if (DM_ENOENT == iFsRc)
  {
    return DM_OK; /* 明确不存在，允许继续向父目录回溯 */
  }
  return dm__fs_map_path_err(iFsRc); /* 非缺失错误立即失败闭环 */
}

static int dm__fs_resolve_nonexistent(dm_in const char *pcRootReal, dm_in const dm_stat_st *pstRoot,
                                      dm_in const char *pcJoined, dm_in uint32 u32Flags,
                                      dm_out char *pcFinal)
{
  char acProbe[DM_FS_PATH_MAX];
  char acAncReal[DM_FS_PATH_MAX];
  size_t uProbeLen = strlen(pcJoined);
  size_t uRootMinLen = dm__fs_norm_root_min_len(pcJoined);
  const char *pcTail = NULL;
  dm_stat_st stAncStat;
  int iRc = DM_OK;

  memcpy(acProbe, pcJoined, uProbeLen + 1u);
  iRc = dm__fs_lstat_check_enoent(acProbe);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  while (DM_TRUE == dm__fs_strip_last_seg(acProbe, &uProbeLen, uRootMinLen))
  {
    int iRawRc = 0;
    iRc = dm__fs_realpath_norm(acProbe, acAncReal, sizeof(acAncReal), &iRawRc);
    if (DM_OK == iRc)
    {
      iRc = dm__fs_stat_copy(acAncReal, &stAncStat);
      if (DM_OK != iRc)
      {
        return iRc;
      }
      if (S_IFDIR != (stAncStat.st_mode & S_IFMT))
      {
        return DM_INVALID; /* 祖先为普通文件而非目录 */
      }
      iRc = dm__fs_verify_under_root(pcRootReal, pstRoot, acAncReal, u32Flags);
      if (DM_OK != iRc)
      {
        return iRc;
      }
      pcTail = ('/' == pcJoined[uProbeLen]) ? (pcJoined + uProbeLen + 1u) : (pcJoined + uProbeLen);
      {
        size_t uAncLen = strlen(acAncReal);
        size_t uTailLen = strlen(pcTail);
        size_t uNeedSep = ((uAncLen > 0u) && ('/' != acAncReal[uAncLen - 1u])) ? 1u : 0u;
        if ((uAncLen + uNeedSep + uTailLen) >= DM_FS_PATH_MAX)
        {
          return DM_OVERFLOW;
        }
        memcpy(pcFinal, acAncReal, uAncLen + 1u);
        if (1u == uNeedSep)
        {
          pcFinal[uAncLen] = '/';
        }
        memcpy(pcFinal + uAncLen + uNeedSep, pcTail, uTailLen + 1u);
      }
      return DM_OK;
    }
    if (DM_ENOENT != iRawRc)
    {
      return iRc; /* R1-2: 非 DM_ENOENT 立即失败闭环，严禁上溯 */
    }
    iRc = dm__fs_lstat_check_enoent(acProbe);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  return DM_NOT_FOUND;
}

int dm_fs_is_under_root(dm_in const char *pcRootDir, dm_in const char *pcCandidate,
                        dm_in uint32 u32Flags, dm_out char *pcResolvedOut, dm_in size_t uOutCap)
{
  char acRootReal[DM_FS_PATH_MAX];
  char acJoined[DM_FS_PATH_MAX];
  char acFinal[DM_FS_PATH_MAX];
  dm_stat_st stRootStat;
  int iRawRc = 0;
  int iRc = DM_OK;

  if ((NULL == pcRootDir) || ('\0' == pcRootDir[0]) || (NULL == pcCandidate) ||
      ('\0' == pcCandidate[0]) || (0u != (u32Flags & ~DM__FS_PATH_FLAG_MASK)))
  {
    return DM_INVALID;
  }
  if (strlen(pcRootDir) >= DM_FS_PATH_MAX)
  {
    return DM_OVERFLOW;
  }

  iRc = dm__fs_realpath_norm(pcRootDir, acRootReal, sizeof(acRootReal), &iRawRc);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm__fs_stat_copy(acRootReal, &stRootStat);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (S_IFDIR != (stRootStat.st_mode & S_IFMT))
  {
    return DM_INVALID;
  }

  iRc = dm__fs_cand_check_and_join(acRootReal, pcCandidate, acJoined, sizeof(acJoined));
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = dm__fs_realpath_norm(acJoined, acFinal, sizeof(acFinal), &iRawRc);
  if (DM_OK == iRc)
  {
    iRc = dm__fs_verify_under_root(acRootReal, &stRootStat, acFinal, u32Flags);
  }
  else if (DM_ENOENT == iRawRc)
  {
    if (0u == (u32Flags & DM_FS_PATH_ALLOW_NONEXISTENT))
    {
      return DM_NOT_FOUND;
    }
    iRc = dm__fs_resolve_nonexistent(acRootReal, &stRootStat, acJoined, u32Flags, acFinal);
  }
  else
  {
    return iRc; /* R1-2: EACCES/EPERM/ELOOP/ENOTDIR/EIO/ENAMETOOLONG 立即失败闭环 */
  }

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (NULL != pcResolvedOut)
  {
    size_t uFinalLen = strlen(acFinal);
    if ((uFinalLen + 1u) > uOutCap)
    {
      return DM_OVERFLOW;
    }
    memcpy(pcResolvedOut, acFinal, uFinalLen + 1u);
  }
  return DM_OK;
}
