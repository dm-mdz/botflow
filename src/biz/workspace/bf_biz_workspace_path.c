/**
 ******************************************************************************
 * @file    bf_biz_workspace_path.c
 * @brief   B1 路径安全校验、异系统路径检测、规范化、工作区越界拦截及
 *          stages_json / home_modules_json 校验清洗实现（0 OS 宏、0 裸分配）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.workspace"

#include "bf_biz_workspace_priv.h"
#include "common/bf_common_util.h"

#include <dm/fs_util.h>

#include <stdio.h>
#include <string.h>

/* ======================== 基础安全字符与 JSON 拼接工具 ======================== */

static bool_t ws__is_alpha(dm_in char cCh)
{
  return (((cCh >= 'A') && (cCh <= 'Z')) || ((cCh >= 'a') && (cCh <= 'z'))) ? DM_TRUE : DM_FALSE;
}

static bool_t ws__str_ieq_n(dm_in const char *pcA, dm_in size_t uLenA, dm_in const char *pcB)
{
  size_t uI = 0u;
  size_t uLenB = 0u;

  if ((NULL == pcA) || (NULL == pcB))
  {
    return DM_FALSE;
  }
  uLenB = strlen(pcB);
  if (uLenA != uLenB)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uLenA; uI++)
  {
    if (bf_ascii_lower(pcA[uI]) != bf_ascii_lower(pcB[uI]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

bool_t ws__str_ieq(dm_in const char *pcA, dm_in const char *pcB)
{
  if ((NULL == pcA) || (NULL == pcB))
  {
    return DM_FALSE;
  }
  return ws__str_ieq_n(pcA, strlen(pcA), pcB);
}

bool_t ws__is_mobile_os(dm_in const char *pcOs)
{
  if ((NULL == pcOs) || ('\0' == pcOs[0]))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == ws__str_ieq(pcOs, "android")) || (DM_TRUE == ws__str_ieq(pcOs, "ios")) ||
      (DM_TRUE == ws__str_ieq(pcOs, "harmony")) || (DM_TRUE == ws__str_ieq(pcOs, "mobile")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t ws__host_is_win(void)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);

  memset(acTmp, 0, sizeof(acTmp));
  if ((0 == dm_os_tmpdir(acTmp, &uLen)) && (DM_TRUE == ws__is_alpha(acTmp[0])) && (':' == acTmp[1]))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t ws__is_win_os(dm_in const char *pcOs)
{
  if ((NULL == pcOs) || ('\0' == pcOs[0]))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == ws__str_ieq(pcOs, "win")) || (DM_TRUE == ws__str_ieq(pcOs, "windows")) ||
      (DM_TRUE == ws__str_ieq(pcOs, "win32")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t ws__is_mac_os(dm_in const char *pcOs)
{
  if ((NULL == pcOs) || ('\0' == pcOs[0]))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == ws__str_ieq(pcOs, "mac")) || (DM_TRUE == ws__str_ieq(pcOs, "macos")) ||
      (DM_TRUE == ws__str_ieq(pcOs, "darwin")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t ws__is_posix_os(dm_in const char *pcOs)
{
  if ((DM_TRUE == ws__is_mac_os(pcOs)) || (DM_TRUE == ws__str_ieq(pcOs, "linux")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static const char *ws__norm_os_tag(dm_in const char *pcOs)
{
  if (DM_TRUE == ws__is_win_os(pcOs))
  {
    return "win";
  }
  if (DM_TRUE == ws__is_mac_os(pcOs))
  {
    return "mac";
  }
  if (DM_TRUE == ws__str_ieq(pcOs, "linux"))
  {
    return "linux";
  }
  return pcOs;
}

bool_t ws__is_local_target_os(dm_in const char *pcTargetOs)
{
  if ((NULL == pcTargetOs) || ('\0' == pcTargetOs[0]))
  {
    return DM_TRUE;
  }
  if (('\0' == g_stWsMgr.acLocalOs[0]) || (DM_TRUE == ws__str_ieq(g_stWsMgr.acLocalOs, "desktop")))
  {
    bool_t bHostWin = ws__host_is_win();
    if (DM_TRUE == ws__is_win_os(pcTargetOs))
    {
      return bHostWin;
    }
    if (DM_TRUE == ws__is_posix_os(pcTargetOs))
    {
      return (DM_TRUE == bHostWin) ? DM_FALSE : DM_TRUE;
    }
    return DM_FALSE;
  }
  return ws__str_ieq(ws__norm_os_tag(pcTargetOs), ws__norm_os_tag(g_stWsMgr.acLocalOs));
}

bool_t ws__append_str(dm_io char *pcBuf, dm_in size_t uCap, dm_io size_t *puPos,
                      dm_in const char *pcText)
{
  size_t uLen = 0u;

  if ((NULL == pcBuf) || (NULL == puPos) || (NULL == pcText) || (0u == uCap))
  {
    return DM_FALSE;
  }
  uLen = strlen(pcText);
  if ((*puPos >= uCap) || (uLen >= (uCap - *puPos)))
  {
    return DM_FALSE;
  }
  if (uLen > 0u)
  {
    memcpy(pcBuf + *puPos, pcText, uLen);
    *puPos += uLen;
  }
  pcBuf[*puPos] = '\0';
  return DM_TRUE;
}

bool_t ws__append_json_escaped(dm_io char *pcBuf, dm_in size_t uCap, dm_io size_t *puPos,
                               dm_in const char *pcText)
{
  size_t uI = 0u;
  char acHex[8];

  if (DM_FALSE == ws__append_str(pcBuf, uCap, puPos, "\""))
  {
    return DM_FALSE;
  }
  if (NULL != pcText)
  {
    for (uI = 0u; '\0' != pcText[uI]; uI++)
    {
      unsigned char u8Ch = (unsigned char)pcText[uI];
      const char *pcEsc = NULL;
      char acOne[2];

      if ('"' == u8Ch)
      {
        pcEsc = "\\\"";
      }
      else if ('\\' == u8Ch)
      {
        pcEsc = "\\\\";
      }
      else if ('\b' == u8Ch)
      {
        pcEsc = "\\b";
      }
      else if ('\f' == u8Ch)
      {
        pcEsc = "\\f";
      }
      else if ('\n' == u8Ch)
      {
        pcEsc = "\\n";
      }
      else if ('\r' == u8Ch)
      {
        pcEsc = "\\r";
      }
      else if ('\t' == u8Ch)
      {
        pcEsc = "\\t";
      }
      else if (u8Ch < 0x20u)
      {
        (void)snprintf(acHex, sizeof(acHex), "\\u%04x", (unsigned)u8Ch);
        pcEsc = acHex;
      }
      else
      {
        acOne[0] = (char)u8Ch;
        acOne[1] = '\0';
        pcEsc = acOne;
      }
      if (DM_FALSE == ws__append_str(pcBuf, uCap, puPos, pcEsc))
      {
        return DM_FALSE;
      }
    }
  }
  return ws__append_str(pcBuf, uCap, puPos, "\"");
}

/* ======================== 路径安全校验与规范化（04 册 §1.3） ======================== */

static bool_t ws__is_win_reserved_seg(dm_in const char *pcSeg, dm_in size_t uLen)
{
  static const char *const s_apcReserved[] = {
      "CON",  "PRN",  "AUX",  "NUL",  "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7",
      "COM8", "COM9", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
  size_t uStem = uLen;
  size_t uI = 0u;

  for (uI = 0u; uI < uLen; uI++)
  {
    if ('.' == pcSeg[uI])
    {
      uStem = uI;
      break;
    }
  }
  while ((uStem > 0u) && ((' ' == pcSeg[uStem - 1u]) || ('.' == pcSeg[uStem - 1u])))
  {
    uStem--;
  }
  if (0u == uStem)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < ARRAY_SIZE(s_apcReserved); uI++)
  {
    if (DM_TRUE == ws__str_ieq_n(pcSeg, uStem, s_apcReserved[uI]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t ws__is_unc_or_device_prefix(dm_in const char *pcPath, dm_in size_t uLen)
{
  if (uLen >= 2u)
  {
    if ((('\\' == pcPath[0]) && ('\\' == pcPath[1])) || (('/' == pcPath[0]) && ('/' == pcPath[1])))
    {
      return DM_TRUE;
    }
  }
  if ((uLen >= 4u) && ('\\' == pcPath[0]) && ('\\' == pcPath[1]) &&
      (('?' == pcPath[2]) || ('.' == pcPath[2])) && ('\\' == pcPath[3]))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void ws__normalize_slashes_inplace(dm_io char *pcPath)
{
  size_t uLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return;
  }
  for (uI = 0u; '\0' != pcPath[uI]; uI++)
  {
    if ('\\' == pcPath[uI])
    {
      pcPath[uI] = '/';
    }
  }
  if ((pcPath[0] >= 'a') && (pcPath[0] <= 'z') && (':' == pcPath[1]))
  {
    pcPath[0] = (char)(pcPath[0] - ('a' - 'A'));
  }
  uLen = strlen(pcPath);
  while ((uLen > 1u) && ('/' == pcPath[uLen - 1u]))
  {
    if ((3u == uLen) && (':' == pcPath[1]))
    {
      break;
    }
    pcPath[--uLen] = '\0';
  }
}

static int ws__probe_local_dir(dm_io bf_ws_check_res_st *pstRes)
{
  dm_fs_st stStat;
  dm_fs_st stReal;
  int iRc = 0;
  uint32 u32Type = 0u;

  memset(&stStat, 0, sizeof(stStat));
  iRc = dm_fs_stat(NULL, &stStat, pstRes->acNormPath, NULL);
  if (0 == iRc)
  {
    u32Type = (uint32)(stStat.statbuf.st_mode & S_IFMT);
    dm_fs_req_cleanup(&stStat);
    if (S_IFDIR != u32Type)
    {
      pstRes->bExists = DM_FALSE;
      pstRes->iErr = BF_WS_E_PATH_INVALID;
      return BF_WS_E_PATH_INVALID;
    }
    pstRes->bExists = DM_TRUE;
    memset(&stReal, 0, sizeof(stReal));
    if ((0 == dm_fs_realpath(NULL, &stReal, pstRes->acNormPath, NULL)) && (NULL != stReal.ptr))
    {
      bf_str_copy(pstRes->acNormPath, sizeof(pstRes->acNormPath), (const char *)stReal.ptr);
      ws__normalize_slashes_inplace(pstRes->acNormPath);
    }
    dm_fs_req_cleanup(&stReal);
    pstRes->iErr = DM_OK;
    return DM_OK;
  }
  dm_fs_req_cleanup(&stStat);
  pstRes->bExists = DM_FALSE;
  pstRes->iErr = DM_OK;
  return DM_OK;
}

static int ws__norm_segments_in_place(dm_in const char *pcRawPath, dm_in size_t uStart,
                                      dm_in size_t uEnd, dm_in bool_t bWinDrive, dm_out char *pcOut,
                                      dm_in size_t uOutCap)
{
  size_t uOutPos = 0u;
  size_t uI = 0u;

  memset(pcOut, 0, uOutCap);
  if (DM_TRUE == bWinDrive)
  {
    char cDrive = pcRawPath[uStart];
    if ((cDrive >= 'a') && (cDrive <= 'z'))
    {
      cDrive = (char)(cDrive - ('a' - 'A'));
    }
    pcOut[0] = cDrive;
    pcOut[1] = ':';
    pcOut[2] = '/';
    uOutPos = 3u;
    uI = uStart + 3u;
  }
  else
  {
    pcOut[0] = '/';
    uOutPos = 1u;
    uI = uStart + 1u;
  }

  while (uI < uEnd)
  {
    size_t uSegStart = 0u;
    size_t uSegLen = 0u;

    while ((uI < uEnd) && (('/' == pcRawPath[uI]) || ('\\' == pcRawPath[uI])))
    {
      uI++;
    }
    if (uI >= uEnd)
    {
      break;
    }
    uSegStart = uI;
    while ((uI < uEnd) && ('/' != pcRawPath[uI]) && ('\\' != pcRawPath[uI]))
    {
      uI++;
    }
    uSegLen = uI - uSegStart;

    if ((2u == uSegLen) && ('.' == pcRawPath[uSegStart]) && ('.' == pcRawPath[uSegStart + 1u]))
    {
      return BF_WS_E_PATH_INVALID;
    }
    if ((1u == uSegLen) && ('.' == pcRawPath[uSegStart]))
    {
      continue;
    }
    if (DM_TRUE == ws__is_win_reserved_seg(pcRawPath + uSegStart, uSegLen))
    {
      return BF_WS_E_PATH_FORBIDDEN;
    }
    if (((DM_TRUE == bWinDrive) && (uOutPos > 3u)) || ((DM_FALSE == bWinDrive) && (uOutPos > 1u)))
    {
      if ((uOutPos + 1u) >= uOutCap)
      {
        return BF_WS_E_PATH_INVALID;
      }
      pcOut[uOutPos++] = '/';
    }
    if ((uOutPos + uSegLen) >= uOutCap)
    {
      return BF_WS_E_PATH_INVALID;
    }
    memcpy(pcOut + uOutPos, pcRawPath + uSegStart, uSegLen);
    uOutPos += uSegLen;
    pcOut[uOutPos] = '\0';
  }
  return DM_OK;
}

int bf_ws_validate_and_norm_dir_n(dm_in const char *pcRawPath, dm_in size_t uRawLen,
                                  dm_in const char *pcTargetOs, dm_out bf_ws_check_res_st *pstRes)
{
  size_t uI = 0u;
  size_t uStart = 0u;
  size_t uEnd = 0u;
  bool_t bWinDrive = DM_FALSE;
  bool_t bPosixAbs = DM_FALSE;
  bool_t bTargetWin = DM_FALSE;
  bool_t bTargetPosix = DM_FALSE;
  char acOut[BF_WS_PATH_CAP];
  int iRc = DM_OK;

  if (NULL == pstRes)
  {
    return DM_INVALID;
  }
  memset(pstRes, 0, sizeof(*pstRes));

  if ((NULL == pcRawPath) || (0u == uRawLen) || (uRawLen >= BF_WS_PATH_CAP))
  {
    pstRes->iErr = BF_WS_E_PATH_INVALID;
    return BF_WS_E_PATH_INVALID;
  }

  /* 1. 强检 NUL、控制字符与 URL 编码穿越 (%2e / %2f / %5c) */
  for (uI = 0u; uI < uRawLen; uI++)
  {
    unsigned char u8Ch = (unsigned char)pcRawPath[uI];
    if ((0u == u8Ch) || (u8Ch < 0x20u) || (0x7Fu == u8Ch))
    {
      pstRes->iErr = BF_WS_E_PATH_INVALID;
      return BF_WS_E_PATH_INVALID;
    }
    if (('%' == pcRawPath[uI]) && ((uI + 2u) < uRawLen))
    {
      char c1 = bf_ascii_lower(pcRawPath[uI + 1u]);
      char c2 = bf_ascii_lower(pcRawPath[uI + 2u]);
      if ((('2' == c1) && (('e' == c2) || ('f' == c2))) || (('5' == c1) && ('c' == c2)))
      {
        pstRes->iErr = BF_WS_E_PATH_INVALID;
        return BF_WS_E_PATH_INVALID;
      }
    }
  }

  /* 去除首尾空白 */
  uStart = 0u;
  uEnd = uRawLen;
  while ((uStart < uEnd) && ((' ' == pcRawPath[uStart]) || ('\t' == pcRawPath[uStart])))
    uStart++;
  while ((uEnd > uStart) && ((' ' == pcRawPath[uEnd - 1u]) || ('\t' == pcRawPath[uEnd - 1u])))
    uEnd--;
  if (uStart >= uEnd)
  {
    pstRes->iErr = BF_WS_E_PATH_INVALID;
    return BF_WS_E_PATH_INVALID;
  }

  /* 2. 拒绝 UNC 网络路径及设备命名空间 */
  if (DM_TRUE == ws__is_unc_or_device_prefix(pcRawPath + uStart, uEnd - uStart))
  {
    pstRes->iErr = BF_WS_E_PATH_FORBIDDEN;
    return BF_WS_E_PATH_FORBIDDEN;
  }

  /* 3. 识别路径风格并做异系统检测 */
  if (((uEnd - uStart) >= 2u) && (DM_TRUE == ws__is_alpha(pcRawPath[uStart])) &&
      (':' == pcRawPath[uStart + 1u]))
  {
    bWinDrive = DM_TRUE;
  }
  else if ('/' == pcRawPath[uStart])
  {
    bPosixAbs = DM_TRUE;
  }

  if ((NULL != pcTargetOs) && ('\0' != pcTargetOs[0]))
  {
    if (DM_TRUE == ws__is_win_os(pcTargetOs))
      bTargetWin = DM_TRUE;
    else if (DM_TRUE == ws__is_posix_os(pcTargetOs))
      bTargetPosix = DM_TRUE;
  }

  if (((DM_TRUE == bTargetWin) && (DM_TRUE == bPosixAbs)) ||
      ((DM_TRUE == bTargetPosix) && (DM_TRUE == bWinDrive)))
  {
    pstRes->bIsCrossOs = DM_TRUE;
    pstRes->iErr = BF_WS_E_CROSS_OS_PATH;
    return BF_WS_E_CROSS_OS_PATH;
  }

  /* 必须为绝对路径 */
  if (DM_TRUE == bWinDrive)
  {
    if (((uEnd - uStart) < 3u) ||
        (('/' != pcRawPath[uStart + 2u]) && ('\\' != pcRawPath[uStart + 2u])))
    {
      pstRes->iErr = BF_WS_E_PATH_INVALID;
      return BF_WS_E_PATH_INVALID;
    }
  }
  else if (DM_FALSE == bPosixAbs)
  {
    pstRes->iErr = BF_WS_E_PATH_INVALID;
    return BF_WS_E_PATH_INVALID;
  }

  /* 4. 按段规范化，拦截 '..' 与保留设备名 */
  iRc = ws__norm_segments_in_place(pcRawPath, uStart, uEnd, bWinDrive, acOut, sizeof(acOut));
  if (DM_OK != iRc)
  {
    pstRes->iErr = iRc;
    return iRc;
  }
  bf_str_copy(pstRes->acNormPath, sizeof(pstRes->acNormPath), acOut);

  /* 5. 若为本机目标 OS，执行目录探测与 realpath 规范化 */
  if (DM_TRUE == ws__is_local_target_os(pcTargetOs))
  {
    return ws__probe_local_dir(pstRes);
  }
  pstRes->bExists = DM_FALSE;
  pstRes->iErr = DM_OK;
  return DM_OK;
}

int bf_ws_validate_and_norm_dir(dm_in const char *pcRawPath, dm_in const char *pcTargetOs,
                                dm_out bf_ws_check_res_st *pstRes)
{
  if (NULL == pcRawPath)
  {
    if (NULL != pstRes)
    {
      memset(pstRes, 0, sizeof(*pstRes));
      pstRes->iErr = BF_WS_E_PATH_INVALID;
    }
    return BF_WS_E_PATH_INVALID;
  }
  return bf_ws_validate_and_norm_dir_n(pcRawPath, strlen(pcRawPath), pcTargetOs, pstRes);
}

/* ======================== 工作区越界检查（防 symlink 逃逸） ======================== */

static void ws__realpath_best_effort(dm_in const char *pcNormPath, dm_out char *pcOut,
                                     dm_in size_t uCap)
{
  dm_fs_st stReal;
  char acPrefix[BF_WS_PATH_CAP];
  const char *pcTail = NULL;
  size_t uLen = 0u;

  bf_str_copy(pcOut, uCap, pcNormPath);
  ws__normalize_slashes_inplace(pcOut);
  memset(&stReal, 0, sizeof(stReal));
  if ((0 == dm_fs_realpath(NULL, &stReal, pcOut, NULL)) && (NULL != stReal.ptr))
  {
    bf_str_copy(pcOut, uCap, (const char *)stReal.ptr);
    ws__normalize_slashes_inplace(pcOut);
    dm_fs_req_cleanup(&stReal);
    return;
  }
  dm_fs_req_cleanup(&stReal);

  /* 目标尚不存在时，沿父目录向上求最长存在目录的 realpath 并拼接尾段 */
  bf_str_copy(acPrefix, sizeof(acPrefix), pcOut);
  uLen = strlen(acPrefix);
  while (uLen > 1u)
  {
    size_t uCut = uLen;
    while ((uCut > 0u) && ('/' != acPrefix[uCut - 1u]))
    {
      uCut--;
    }
    if (uCut <= 1u)
    {
      break;
    }
    acPrefix[uCut - 1u] = '\0';
    memset(&stReal, 0, sizeof(stReal));
    if ((0 == dm_fs_realpath(NULL, &stReal, acPrefix, NULL)) && (NULL != stReal.ptr))
    {
      pcTail = pcNormPath + (uCut - 1u);
      (void)snprintf(pcOut, uCap, "%s%s", (const char *)stReal.ptr, pcTail);
      ws__normalize_slashes_inplace(pcOut);
      dm_fs_req_cleanup(&stReal);
      return;
    }
    dm_fs_req_cleanup(&stReal);
    uLen = uCut - 1u;
  }
}

bool_t ws__path_is_under_root(dm_in const char *pcRoot, dm_in const char *pcCandidate)
{
  char acRootNorm[DM_FS_PATH_MAX];
  char acCandNorm[DM_FS_PATH_MAX];
  size_t uRootLen = 0u;
  size_t uCandLen = 0u;
  bool_t bWinDrive = DM_FALSE;
  size_t uI = 0u;

  if ((NULL == pcRoot) || ('\0' == pcRoot[0]) || (NULL == pcCandidate) || ('\0' == pcCandidate[0]))
  {
    return DM_FALSE;
  }
  if ((DM_OK != dm_fs_path_normalize(pcRoot, acRootNorm, sizeof(acRootNorm))) ||
      (DM_OK != dm_fs_path_normalize(pcCandidate, acCandNorm, sizeof(acCandNorm))))
  {
    return DM_FALSE;
  }
  uRootLen = strlen(acRootNorm);
  uCandLen = strlen(acCandNorm);
  if (uCandLen < uRootLen)
  {
    return DM_FALSE;
  }
  bWinDrive = ((uRootLen >= 3u) && (DM_TRUE == ws__is_alpha(acRootNorm[0])) &&
               (':' == acRootNorm[1]) && ('/' == acRootNorm[2]))
                  ? DM_TRUE
                  : DM_FALSE;
  if (DM_TRUE == bWinDrive)
  {
    for (uI = 0u; uI < uRootLen; uI++)
    {
      if (bf_ascii_lower(acRootNorm[uI]) != bf_ascii_lower(acCandNorm[uI]))
      {
        return DM_FALSE;
      }
    }
  }
  else if (0 != memcmp(acRootNorm, acCandNorm, uRootLen))
  {
    return DM_FALSE;
  }
  if ((uCandLen == uRootLen) || ('/' == acCandNorm[uRootLen]) ||
      ((1u == uRootLen) && ('/' == acRootNorm[0])) || ((DM_TRUE == bWinDrive) && (3u == uRootLen)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t ws__match_root_and_copy(dm_in const char *pcRootDir, dm_in const char *pcCandReal,
                                      dm_out char *pcRealOut, dm_in size_t uCap)
{
  char acRootReal[BF_WS_PATH_CAP];

  ws__realpath_best_effort(pcRootDir, acRootReal, sizeof(acRootReal));
  if (DM_FALSE == ws__path_is_under_root(acRootReal, pcCandReal))
  {
    return DM_FALSE;
  }
  if ((NULL != pcRealOut) && (uCap > 0u))
  {
    bf_str_copy(pcRealOut, uCap, pcCandReal);
  }
  return DM_TRUE;
}

int bf_ws_check_path_in_workspace(dm_in const char *pcProjUID, dm_in int64 i64BotID,
                                  dm_in const char *pcDeviceID, dm_in const char *pcCandidatePath,
                                  dm_out char *pcRealOut, dm_in size_t uCap)
{
  bf_ws_check_res_st stChk;
  char acCandReal[BF_WS_PATH_CAP];
  char acRootDir[BF_WS_PATH_CAP];
  char aacExtras[BF_WS_EXTRA_DIR_MAX][BF_WS_PATH_CAP];
  uint32 u32ExtraCnt = 0u;
  uint32 u32I = 0u;
  bool_t bExists = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pcProjUID) || ('\0' == pcProjUID[0]) || (NULL == pcCandidatePath) ||
      ('\0' == pcCandidatePath[0]))
  {
    return BF_WS_E_PATH_INVALID;
  }

  /* 候选路径可能是文件而非目录，先按路径规范化但不因文件类型拒 */
  memset(&stChk, 0, sizeof(stChk));
  iRc = bf_ws_validate_and_norm_dir_n(pcCandidatePath, strlen(pcCandidatePath), "non_local_skip",
                                      &stChk);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  ws__realpath_best_effort(stChk.acNormPath, acCandReal, sizeof(acCandReal));

  /* 检查项目主工作目录 */
  memset(acRootDir, 0, sizeof(acRootDir));
  if ((DM_OK ==
       bf_ws_resolve_local_dir(pcProjUID, pcDeviceID, acRootDir, sizeof(acRootDir), &bExists)) &&
      ('\0' != acRootDir[0]) &&
      (DM_TRUE == ws__match_root_and_copy(acRootDir, acCandReal, pcRealOut, uCap)))
  {
    return DM_OK;
  }

  if (i64BotID <= 0)
  {
    return BF_WS_E_PATH_FORBIDDEN;
  }

  /* 检查该 Bot 该设备的独立工作目录覆盖（BF-539，优先于 extra_dirs） */
  memset(acRootDir, 0, sizeof(acRootDir));
  if ((DM_OK ==
       ws__botdir_resolve_by_id(i64BotID, pcDeviceID, acRootDir, sizeof(acRootDir), &bExists)) &&
      ('\0' != acRootDir[0]) &&
      (DM_TRUE == ws__match_root_and_copy(acRootDir, acCandReal, pcRealOut, uCap)))
  {
    return DM_OK;
  }

  /* 检查该 Bot 该设备的附加工作目录白名单 */
  memset(aacExtras, 0, sizeof(aacExtras));
  if (DM_OK == bf_ws_list_extra_dirs(i64BotID, pcDeviceID, aacExtras, &u32ExtraCnt))
  {
    for (u32I = 0u; u32I < u32ExtraCnt; u32I++)
    {
      if (DM_TRUE == ws__match_root_and_copy(aacExtras[u32I], acCandReal, pcRealOut, uCap))
      {
        return DM_OK;
      }
    }
  }

  return BF_WS_E_PATH_FORBIDDEN;
}

/* ======================== stages_json 与 home_modules_json 校验清洗 ======================== */

static const char *ws__skip_ws(dm_in const char *pcStr)
{
  while ((NULL != pcStr) &&
         ((' ' == *pcStr) || ('\t' == *pcStr) || ('\r' == *pcStr) || ('\n' == *pcStr)))
  {
    pcStr++;
  }
  return pcStr;
}

static int ws__parse_stage_item(dm_in const dm_json_val_t *pstRoot, dm_in uint32 u32Idx,
                                dm_out bf_proj_stage_st *pstOut, dm_out bool_t *pbEnd)
{
  char acPtr[48];
  const char *pcName = NULL;
  const char *pcStatus = NULL;
  const char *pcNext = NULL;
  int64 i64RawDone = -1;
  int64 i64RawTotal = -1;

  *pbEnd = DM_FALSE;
  memset(pstOut, 0, sizeof(*pstOut));
  (void)snprintf(acPtr, sizeof(acPtr), "/%u/name", (unsigned)u32Idx);
  pcName = dm_json_str(pstRoot, acPtr, NULL);
  if (NULL == pcName)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "/%u/title", (unsigned)u32Idx);
    pcName = dm_json_str(pstRoot, acPtr, NULL);
  }
  (void)snprintf(acPtr, sizeof(acPtr), "/%u/done", (unsigned)u32Idx);
  i64RawDone = dm_json_int(pstRoot, acPtr, -1);
  (void)snprintf(acPtr, sizeof(acPtr), "/%u/total", (unsigned)u32Idx);
  i64RawTotal = dm_json_int(pstRoot, acPtr, -1);
  (void)snprintf(acPtr, sizeof(acPtr), "/%u/status", (unsigned)u32Idx);
  pcStatus = dm_json_str(pstRoot, acPtr, NULL);

  if (NULL == pcName)
  {
    if ((-1 == i64RawDone) && (-1 == i64RawTotal) && (NULL == pcStatus))
    {
      *pbEnd = DM_TRUE;
    }
    return DM_NOT_FOUND;
  }
  if (0u == ws__trim_copy(pstOut->acName, sizeof(pstOut->acName), pcName))
  {
    return DM_NOT_FOUND;
  }
  if ((-1 == i64RawDone) && (-1 == i64RawTotal) && (NULL != pcStatus))
  {
    if (0 == strcmp(pcStatus, "done"))
    {
      pstOut->u32Done = 1u;
      pstOut->u32Total = 1u;
    }
    else if ((0 == strcmp(pcStatus, "doing")) || (0 == strcmp(pcStatus, "todo")))
    {
      pstOut->u32Done = 0u;
      pstOut->u32Total = 1u;
    }
  }
  else
  {
    pstOut->u32Done = (i64RawDone > 0) ? (uint32)i64RawDone : 0u;
    pstOut->u32Total = (i64RawTotal > 0) ? (uint32)i64RawTotal : 0u;
  }
  (void)snprintf(acPtr, sizeof(acPtr), "/%u/next_step", (unsigned)u32Idx);
  pcNext = dm_json_str(pstRoot, acPtr, NULL);
  if (NULL == pcNext)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "/%u/nextStep", (unsigned)u32Idx);
    pcNext = dm_json_str(pstRoot, acPtr, NULL);
  }
  if (NULL == pcNext)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "/%u/next", (unsigned)u32Idx);
    pcNext = dm_json_str(pstRoot, acPtr, "");
  }
  bf_str_copy(pstOut->acNextStep, sizeof(pstOut->acNextStep), pcNext);
  return DM_OK;
}

int bf_ws_sanitize_stages_json(dm_in const char *pcRawJson, dm_out char *pcOutJson,
                               dm_in size_t uOutCap, dm_out uint32 *pu32ValidCount)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iJsonErr = DM_OK;
  uint32 u32Idx = 0u;
  uint32 u32Valid = 0u;
  size_t uPos = 0u;
  const char *pcTrimmed = NULL;

  if ((NULL == pcRawJson) || (NULL == pcOutJson) || (uOutCap < 4u))
  {
    return DM_INVALID;
  }
  pcTrimmed = ws__skip_ws(pcRawJson);
  if ('[' != pcTrimmed[0])
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read(pcRawJson, strlen(pcRawJson), BF_WS_STAGES_JSON_CAP, &iJsonErr);
  if (NULL == pstDoc)
  {
    return (DM_OVERFLOW == iJsonErr) ? DM_OVERFLOW : DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  pcOutJson[0] = '\0';
  if (DM_FALSE == ws__append_str(pcOutJson, uOutCap, &uPos, "["))
  {
    dm_json_doc_free(pstDoc);
    return DM_OVERFLOW;
  }

  for (u32Idx = 0u; u32Idx < 64u; u32Idx++)
  {
    bf_proj_stage_st stItem;
    bool_t bEnd = DM_FALSE;
    char acNumBuf[96];

    if (DM_OK != ws__parse_stage_item(pstRoot, u32Idx, &stItem, &bEnd))
    {
      if (DM_TRUE == bEnd)
      {
        break;
      }
      continue;
    }
    if (u32Valid >= BF_WS_STAGES_MAX)
    {
      dm_json_doc_free(pstDoc);
      return DM_RANGE;
    }

    if ((u32Valid > 0u) && (DM_FALSE == ws__append_str(pcOutJson, uOutCap, &uPos, ",")))
    {
      dm_json_doc_free(pstDoc);
      return DM_OVERFLOW;
    }
    if (DM_FALSE == ws__append_str(pcOutJson, uOutCap, &uPos, "{\"name\":"))
    {
      dm_json_doc_free(pstDoc);
      return DM_OVERFLOW;
    }
    if (DM_FALSE == ws__append_json_escaped(pcOutJson, uOutCap, &uPos, stItem.acName))
    {
      dm_json_doc_free(pstDoc);
      return DM_OVERFLOW;
    }
    (void)snprintf(acNumBuf, sizeof(acNumBuf),
                   ",\"done\":%u,\"total\":%u,\"next_step\":", (unsigned)stItem.u32Done,
                   (unsigned)stItem.u32Total);
    if ((DM_FALSE == ws__append_str(pcOutJson, uOutCap, &uPos, acNumBuf)) ||
        (DM_FALSE == ws__append_json_escaped(pcOutJson, uOutCap, &uPos, stItem.acNextStep)) ||
        (DM_FALSE == ws__append_str(pcOutJson, uOutCap, &uPos, "}")))
    {
      dm_json_doc_free(pstDoc);
      return DM_OVERFLOW;
    }
    u32Valid++;
  }

  dm_json_doc_free(pstDoc);
  if (DM_FALSE == ws__append_str(pcOutJson, uOutCap, &uPos, "]"))
  {
    return DM_OVERFLOW;
  }
  if (NULL != pu32ValidCount)
  {
    *pu32ValidCount = u32Valid;
  }
  return DM_OK;
}

int bf_ws_validate_home_modules_json(dm_in const char *pcRawJson, dm_out char *pcOutJson,
                                     dm_in size_t uOutCap)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iJsonErr = DM_OK;
  uint32 u32Idx = 0u;
  uint32 u32Valid = 0u;
  size_t uPos = 0u;
  const char *pcTrimmed = NULL;

  if ((NULL == pcRawJson) || (NULL == pcOutJson) || (uOutCap < 4u))
  {
    return DM_INVALID;
  }
  pcTrimmed = ws__skip_ws(pcRawJson);
  if ('[' != pcTrimmed[0])
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read(pcRawJson, strlen(pcRawJson), BF_WS_HOME_MOD_JSON_CAP, &iJsonErr);
  if (NULL == pstDoc)
  {
    return (DM_OVERFLOW == iJsonErr) ? DM_OVERFLOW : DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  pcOutJson[0] = '\0';
  if (DM_FALSE == ws__append_str(pcOutJson, uOutCap, &uPos, "["))
  {
    dm_json_doc_free(pstDoc);
    return DM_OVERFLOW;
  }

  for (u32Idx = 0u; u32Idx <= BF_WS_HOME_MOD_MAX; u32Idx++)
  {
    char acPtr[24];
    const char *pcItem = NULL;
    char acClean[64];

    (void)snprintf(acPtr, sizeof(acPtr), "/%u", (unsigned)u32Idx);
    pcItem = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcItem)
    {
      break;
    }
    if (u32Valid >= BF_WS_HOME_MOD_MAX)
    {
      dm_json_doc_free(pstDoc);
      return DM_RANGE;
    }
    if (0u == ws__trim_copy(acClean, sizeof(acClean), pcItem))
    {
      continue;
    }
    if ((u32Valid > 0u) && (DM_FALSE == ws__append_str(pcOutJson, uOutCap, &uPos, ",")))
    {
      dm_json_doc_free(pstDoc);
      return DM_OVERFLOW;
    }
    if (DM_FALSE == ws__append_json_escaped(pcOutJson, uOutCap, &uPos, acClean))
    {
      dm_json_doc_free(pstDoc);
      return DM_OVERFLOW;
    }
    u32Valid++;
  }

  dm_json_doc_free(pstDoc);
  if (0u == u32Valid)
  {
    return DM_INVALID;
  }
  if (DM_FALSE == ws__append_str(pcOutJson, uOutCap, &uPos, "]"))
  {
    return DM_OVERFLOW;
  }
  return DM_OK;
}

void ws__cache_mgr_upsert(dm_in int64 i64ProjID, dm_in int64 i64ManagerBotID)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;
  if (i64ProjID <= 0)
  {
    return;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_WS_MAX; u32I++)
  {
    bf__ws_mgr_cache_ent_st *pstE = &g_stWsMgr.astMgrCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ProjID == i64ProjID))
    {
      if (i64ManagerBotID <= 0)
      {
        memset(pstE, 0, sizeof(*pstE));
      }
      else
      {
        pstE->i64ManagerBotID = i64ManagerBotID;
      }
      if (DM_TRUE == g_stWsMgr.bCacheMuInited)
      {
        dm_mutex_unlock(&g_stWsMgr.stCacheMu);
      }
      return;
    }
    if ((DM_FALSE == pstE->bUsed) && (i32Free < 0))
    {
      i32Free = (int32)u32I;
    }
  }
  if ((i64ManagerBotID > 0) && (i32Free >= 0))
  {
    g_stWsMgr.astMgrCache[i32Free].bUsed = DM_TRUE;
    g_stWsMgr.astMgrCache[i32Free].i64ProjID = i64ProjID;
    g_stWsMgr.astMgrCache[i32Free].i64ManagerBotID = i64ManagerBotID;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

void ws__cache_mgr_remove(dm_in int64 i64ProjID)
{
  ws__cache_mgr_upsert(i64ProjID, 0);
}

bool_t bf_ws_is_manager_bot(dm_in int64 i64ProjIDOpt, dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  bool_t bHit = DM_FALSE;
  if (i64BotID <= 0)
  {
    return DM_FALSE;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_WS_MAX; u32I++)
  {
    const bf__ws_mgr_cache_ent_st *pstE = &g_stWsMgr.astMgrCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ManagerBotID == i64BotID) &&
        ((i64ProjIDOpt <= 0) || (pstE->i64ProjID == i64ProjIDOpt)))
    {
      bHit = DM_TRUE;
      break;
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
  return bHit;
}

int64 bf_ws_manager_bot_id(dm_in int64 i64ProjID)
{
  uint32 u32I = 0u;
  int64 i64Mgr = 0;

  if (i64ProjID <= 0)
  {
    return 0;
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  for (u32I = 0u; u32I < BF_WS__CACHE_WS_MAX; u32I++)
  {
    const bf__ws_mgr_cache_ent_st *pstE = &g_stWsMgr.astMgrCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ProjID == i64ProjID))
    {
      i64Mgr = pstE->i64ManagerBotID;
      break;
    }
  }
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
  return i64Mgr;
}

bool_t ws__is_managed_workspaces_path(dm_in const char *pcPath)
{
  char acPrefix[BF_WS_PATH_CAP];
  size_t uPrefLen = 0u;
  int iN = 0;

  if ((NULL == pcPath) || ('\0' == pcPath[0]) || ('\0' == g_stWsMgr.acBackupDir[0]))
  {
    return DM_FALSE;
  }
  if (NULL != strstr(pcPath, ".."))
  {
    return DM_FALSE;
  }
  iN = snprintf(acPrefix, sizeof(acPrefix), "%s/workspaces", g_stWsMgr.acBackupDir);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acPrefix)))
  {
    return DM_FALSE;
  }
  uPrefLen = (size_t)iN;
  if (0 != strncmp(pcPath, acPrefix, uPrefLen))
  {
    return DM_FALSE;
  }
  return (('\0' == pcPath[uPrefLen]) || ('/' == pcPath[uPrefLen]) || ('\\' == pcPath[uPrefLen]))
             ? DM_TRUE
             : DM_FALSE;
}

bool_t ws__ensure_demo_dir(dm_out char *pcOut, dm_in size_t uCap)
{
  int iN = 0;

  if ((NULL == pcOut) || (0u == uCap) || ('\0' == g_stWsMgr.acBackupDir[0]))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  iN = snprintf(pcOut, uCap, "%s/workspaces/demo", g_stWsMgr.acBackupDir);
  if ((iN <= 0) || ((size_t)iN >= uCap))
  {
    pcOut[0] = '\0';
    return DM_FALSE;
  }
  return (DM_OK == dm_fs_mkdir_p(pcOut, 0755)) ? DM_TRUE : DM_FALSE;
}

bool_t ws__is_legacy_tmp_demo_dir(dm_in const char *pcWorkDir)
{
  if ((NULL == pcWorkDir) || ('\0' == pcWorkDir[0]))
  {
    return DM_FALSE;
  }
  return ((0 == strcmp(pcWorkDir, "/tmp/demo")) || (0 == strcmp(pcWorkDir, "/tmp/botflow-demo")) ||
          (0 == strcmp(pcWorkDir, "/tmp/botflow_demo")))
             ? DM_TRUE
             : DM_FALSE;
}
