/**
 ******************************************************************************
 * @file    bf_biz_tool_preview.c
 * @brief   B4 3 次限次 CSPRNG 预览令牌签发/核销与托管附件落盘实现。
 *          从 bf_biz_tool_file.c 按聚合边界拆出，严守 BF-ARCH-01/03/04/05。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.preview"

#include "bf_biz_tool_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "svc/blob/bf_svc_blob.h"

#include <dm/codec.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* ============================ 3 次限次 CSPRNG 预览令牌 ============================ */

static int64 bf__tool_clamp_preview_ttl(dm_in int64 i64TtlOpt)
{
  if (i64TtlOpt <= 0)
  {
    return BF_PREVIEW_TOKEN_TTL_MS;
  }
  if (i64TtlOpt < 10000LL)
  {
    return 10000LL;
  }
  if (i64TtlOpt > 300000LL)
  {
    return 300000LL;
  }
  return i64TtlOpt;
}

static uint32 bf__tool_clamp_preview_uses(dm_in uint32 u32UsesOpt)
{
  if (0u == u32UsesOpt)
  {
    return BF_PREVIEW_TOKEN_MAX_USES;
  }
  if (u32UsesOpt > 8u)
  {
    return 8u;
  }
  return u32UsesOpt;
}

static int bf__tool_preview_token_mint_ex(dm_in int64 i64ProjID, dm_in const char *pcRealPath,
                                          dm_in const char *pcMimeHintOpt,
                                          dm_in const char *pcFileNameOpt, dm_in int64 i64TtlMsOpt,
                                          dm_in uint32 u32MaxUsesOpt, dm_in int64 i64NowMs,
                                          dm_out bf_tool_preview_token_st *pstOut)
{
  uint8 au8Rand[24];
  char acHex[49];
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  int64 i64Ttl = bf__tool_clamp_preview_ttl(i64TtlMsOpt);
  uint32 u32MaxUses = bf__tool_clamp_preview_uses(u32MaxUsesOpt);
  uint32 u32I = 0u;
  int32 i32Slot = -1;
  int32 i32Oldest = 0;
  int iRc = DM_OK;

  if (DM_FALSE == bf__tool_file_is_regular(pcRealPath))
  {
    return DM_NOT_FOUND;
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  iRc = dm_crypto_random(au8Rand, sizeof(au8Rand));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_hex_encode(au8Rand, sizeof(au8Rand), acHex, sizeof(acHex), DM_HEX_FLAG_LOWER);
  dm_crypto_zero(au8Rand, sizeof(au8Rand));
  if (DM_OK != iRc)
  {
    return iRc;
  }

  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_PREVIEW_TOKEN_MAX; u32I++)
  {
    bf__tool_preview_slot_st *pstS = &g_stBizTool.astTokens[u32I];
    if ((DM_FALSE == pstS->bUsed) || (0u == pstS->u32UsesLeft) || (i64Now > pstS->i64ExpireMs))
    {
      i32Slot = (int32)u32I;
      break;
    }
    if (pstS->i64IssuedMs < g_stBizTool.astTokens[i32Oldest].i64IssuedMs)
    {
      i32Oldest = (int32)u32I;
    }
  }
  if (i32Slot < 0)
  {
    i32Slot = i32Oldest;
  }
  dm_crypto_zero(&g_stBizTool.astTokens[i32Slot], sizeof(g_stBizTool.astTokens[i32Slot]));
  g_stBizTool.astTokens[i32Slot].bUsed = DM_TRUE;
  g_stBizTool.astTokens[i32Slot].i64ProjID = (i64ProjID > 0) ? i64ProjID : 0;
  bf_str_copy(g_stBizTool.astTokens[i32Slot].acToken,
              sizeof(g_stBizTool.astTokens[i32Slot].acToken), acHex);
  bf_str_copy(g_stBizTool.astTokens[i32Slot].acResolvedPath,
              sizeof(g_stBizTool.astTokens[i32Slot].acResolvedPath), pcRealPath);
  if ((NULL != pcMimeHintOpt) && ('\0' != pcMimeHintOpt[0]))
  {
    bf_str_copy(g_stBizTool.astTokens[i32Slot].acMimeHint,
                sizeof(g_stBizTool.astTokens[i32Slot].acMimeHint), pcMimeHintOpt);
  }
  if ((NULL != pcFileNameOpt) && ('\0' != pcFileNameOpt[0]))
  {
    bf_str_copy(g_stBizTool.astTokens[i32Slot].acFileName,
                sizeof(g_stBizTool.astTokens[i32Slot].acFileName), pcFileNameOpt);
  }
  g_stBizTool.astTokens[i32Slot].i64IssuedMs = i64Now;
  g_stBizTool.astTokens[i32Slot].i64ExpireMs = i64Now + i64Ttl;
  g_stBizTool.astTokens[i32Slot].u32UsesLeft = u32MaxUses;
  dm_mutex_unlock(&g_stBizTool.stLock);

  bf_str_copy(pstOut->acToken, sizeof(pstOut->acToken), acHex);
  (void)snprintf(pstOut->acUrl, sizeof(pstOut->acUrl), "/file/%s", acHex);
  dm_crypto_zero(acHex, sizeof(acHex));
  pstOut->i64TtlMs = i64Ttl;
  pstOut->u32MaxUses = u32MaxUses;
  return DM_OK;
}

int bf_biz_tool_file_preview_token_issue_direct(dm_in int64 i64ProjID,
                                                dm_in const char *pcResolvedPath,
                                                dm_in int64 i64NowMs,
                                                dm_out bf_tool_preview_token_st *pstOut)
{
  char acReal[BF_TOOL_PATH_CAP];
  int iRc = DM_OK;

  if ((DM_FALSE == g_stBizTool.bInited) || (NULL == pcResolvedPath) ||
      ('\0' == pcResolvedPath[0]) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  memset(acReal, 0, sizeof(acReal));
  /* 强制复验 realpath containment，仅放行托管附件目录内的真实常规文件，防 symlink 逃逸 */
  iRc = bf__tool_check_work_or_managed_attach_path(NULL, pcResolvedPath, acReal, sizeof(acReal));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  return bf__tool_preview_token_mint_ex(i64ProjID, acReal, NULL, NULL, 0, 0u, i64NowMs, pstOut);
}

int bf_biz_tool_file_preview_token_issue_registered(dm_in const bf_tool_attach_item_st *pstAttach,
                                                    dm_in int64 i64NowMs,
                                                    dm_out bf_tool_preview_token_st *pstOut)
{
  char acReal[BF_TOOL_PATH_CAP];
  const char *pcBase = NULL;
  const char *pcSlash1 = NULL;
  const char *pcSlash2 = NULL;
  dm_fs_st stFs;

  if ((DM_FALSE == g_stBizTool.bInited) || (NULL == pstAttach) || (pstAttach->i64ID <= 0) ||
      ('\0' == pstAttach->acFilePath[0]) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  memset(&stFs, 0, sizeof(stFs));
  if ((0 != dm_fs_realpath(NULL, &stFs, pstAttach->acFilePath, NULL)) || (NULL == stFs.ptr))
  {
    dm_fs_req_cleanup(&stFs);
    return DM_NOT_FOUND;
  }
  bf_str_copy(acReal, sizeof(acReal), (const char *)stFs.ptr);
  dm_fs_req_cleanup(&stFs);
  pcSlash1 = strrchr(pstAttach->acFilePath, '/');
  pcSlash2 = strrchr(pstAttach->acFilePath, '\\');
  if ((NULL != pcSlash2) && ((NULL == pcSlash1) || (pcSlash2 > pcSlash1)))
  {
    pcSlash1 = pcSlash2;
  }
  pcBase = (NULL != pcSlash1) ? (pcSlash1 + 1) : pstAttach->acFilePath;
  return bf__tool_preview_token_mint_ex(pstAttach->i64ProjID, acReal, pstAttach->acMimeType, pcBase,
                                        0, 0u, i64NowMs, pstOut);
}

/* ===================== BF-1082: 关联 Git Worktree 双向验真 ===================== */

#define BF_TOOL_WT_SCAN_MAX 64u
#define BF_TOOL_WT_VERIFIED_MAX 32u

static bool_t bf__tool_wt_is_abs(dm_in const char *pcPath)
{
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_FALSE;
  if ('/' == pcPath[0])
    return DM_TRUE;
  if ((0 != isalpha((unsigned char)pcPath[0])) && (':' == pcPath[1]) &&
      (('/' == pcPath[2]) || ('\\' == pcPath[2])))
    return DM_TRUE;
  return DM_FALSE;
}

static bool_t bf__tool_wt_lstat_regular(dm_in const char *pcPath)
{
  dm_fs_st stReq;
  bool_t bReg = DM_FALSE;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_FALSE;
  memset(&stReq, 0, sizeof(stReq));
  if (0 == dm_fs_lstat(NULL, &stReq, pcPath, NULL))
    bReg =
        (0100000u == ((uint64)dm_fs_get_statbuf(&stReq)->st_mode & 0170000u)) ? DM_TRUE : DM_FALSE;
  dm_fs_req_cleanup(&stReq);
  return bReg;
}

static bool_t bf__tool_wt_read_meta_line(dm_in const char *pcPath, dm_out char *pcOut,
                                         dm_in size_t uCap)
{
  char *pcRaw = NULL;
  size_t uLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcOut) || (0u == uCap))
    return DM_FALSE;
  pcOut[0] = '\0';
  if (DM_FALSE == bf__tool_wt_lstat_regular(pcPath))
    return DM_FALSE;
  if ((DM_OK != dm_fs_read_file(pcPath, BF_TOOL_PATH_CAP, &pcRaw, &uLen)) || (NULL == pcRaw))
  {
    if (NULL != pcRaw)
      dm_free_tag(pcRaw);
    return DM_FALSE;
  }
  if ((0u == uLen) || (NULL != memchr(pcRaw, '\0', uLen)))
  {
    dm_free_tag(pcRaw);
    return DM_FALSE;
  }
  while ((uLen > 0u) && (('\r' == pcRaw[uLen - 1u]) || ('\n' == pcRaw[uLen - 1u]) ||
                         (' ' == pcRaw[uLen - 1u]) || ('\t' == pcRaw[uLen - 1u])))
  {
    uLen--;
  }
  if ((0u == uLen) || (uLen >= uCap))
  {
    dm_free_tag(pcRaw);
    return DM_FALSE;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    unsigned char uc = (unsigned char)pcRaw[uI];
    if ((uc < 0x20u) || (0x7Fu == uc))
    {
      dm_free_tag(pcRaw);
      return DM_FALSE;
    }
  }
  memcpy(pcOut, pcRaw, uLen);
  pcOut[uLen] = '\0';
  dm_free_tag(pcRaw);
  return DM_TRUE;
}

static bool_t bf__tool_wt_norm_join(dm_in const char *pcBaseDir, dm_in const char *pcRaw,
                                    dm_out char *pcOut, dm_in size_t uCap)
{
  char acNorm[BF_TOOL_PATH_CAP];
  size_t uI = 0u;
  int iN = 0;

  if ((NULL == pcRaw) || ('\0' == pcRaw[0]) || (NULL == pcOut) || (0u == uCap))
    return DM_FALSE;
  pcOut[0] = '\0';
  /* 拦截 UNC（//...、\\...）、前导单反斜杠、Windows 盘符相对路径（X:foo） */
  if (('\\' == pcRaw[0]) || (('/' == pcRaw[0]) && (('/' == pcRaw[1]) || ('\\' == pcRaw[1]))))
    return DM_FALSE;
  if ((0 != isalpha((unsigned char)pcRaw[0])) && (':' == pcRaw[1]) && ('/' != pcRaw[2]) &&
      ('\\' != pcRaw[2]))
    return DM_FALSE;
  if (strlen(pcRaw) >= sizeof(acNorm))
    return DM_FALSE;
  for (uI = 0u; '\0' != pcRaw[uI]; uI++)
    acNorm[uI] = ('\\' == pcRaw[uI]) ? '/' : pcRaw[uI];
  acNorm[uI] = '\0';
  if (DM_TRUE == bf__tool_wt_is_abs(acNorm))
  {
    bf_str_copy(pcOut, uCap, acNorm);
    return DM_TRUE;
  }
  if ((NULL == pcBaseDir) || ('\0' == pcBaseDir[0]))
    return DM_FALSE;
  iN = snprintf(pcOut, uCap, "%s/%s", pcBaseDir, acNorm);
  return ((iN > 0) && ((size_t)iN < uCap)) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__tool_wt_paths_equal(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t uLenA = 0u;
  size_t uI = 0u;

  if ((NULL == pcA) || (NULL == pcB))
    return DM_FALSE;
  uLenA = strlen(pcA);
  if (uLenA != strlen(pcB))
    return DM_FALSE;
  if ((uLenA >= 3u) && (0 != isalpha((unsigned char)pcA[0])) && (':' == pcA[1]) && ('/' == pcA[2]))
  {
    for (uI = 0u; uI < uLenA; uI++)
    {
      if (bf__tool_ascii_lower(pcA[uI]) != bf__tool_ascii_lower(pcB[uI]))
        return DM_FALSE;
    }
    return DM_TRUE;
  }
  return (0 == strcmp(pcA, pcB)) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__tool_wt_is_fs_root(dm_in const char *pcReal)
{
  size_t uLen = (NULL != pcReal) ? strlen(pcReal) : 0u;
  if (0u == uLen)
    return DM_TRUE;
  if ((1u == uLen) && ('/' == pcReal[0]))
    return DM_TRUE;
  if ((uLen <= 3u) && (0 != isalpha((unsigned char)pcReal[0])) && (':' == pcReal[1]))
    return DM_TRUE;
  return DM_FALSE;
}

static bool_t bf__tool_wt_valid_name(dm_in const char *pcName)
{
  size_t uI = 0u;
  if ((NULL == pcName) || ('\0' == pcName[0]) || (0 == strcmp(pcName, ".")) ||
      (0 == strcmp(pcName, "..")) || (NULL != strstr(pcName, "..")))
    return DM_FALSE;
  for (uI = 0u; '\0' != pcName[uI]; uI++)
  {
    unsigned char uc = (unsigned char)pcName[uI];
    if ((uc < 0x20u) || (0x7Fu == uc) || ('/' == pcName[uI]) || ('\\' == pcName[uI]))
      return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf__tool_wt_verify_entry(dm_in const char *pcWtDirReal, dm_in const char *pcName,
                                       dm_out char *pcWtRealOut, dm_in size_t uWtCap)
{
  char acEntryReal[BF_TOOL_PATH_CAP];
  char acMetaPath[BF_TOOL_PATH_CAP];
  char acLine[BF_TOOL_PATH_CAP];
  char acCand[BF_TOOL_PATH_CAP];
  char acBackReal[BF_TOOL_PATH_CAP];
  const char *pcVal = NULL;
  size_t uLen = 0u;
  size_t uI = 0u;
  int iN = 0;

  if ((DM_OK !=
       bf_biz_tool_check_workspace_path(pcWtDirReal, pcName, acEntryReal, sizeof(acEntryReal))) ||
      (DM_FALSE == bf__tool_path_is_dir(acEntryReal)))
    return DM_FALSE;

  iN = snprintf(acMetaPath, sizeof(acMetaPath), "%s/gitdir", acEntryReal);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acMetaPath)) ||
      (DM_FALSE == bf__tool_wt_read_meta_line(acMetaPath, acLine, sizeof(acLine))))
    return DM_FALSE;

  for (uI = 0u; '\0' != acLine[uI]; uI++)
  {
    if ('\\' == acLine[uI])
      acLine[uI] = '/';
  }
  uLen = strlen(acLine);
  if ((uLen <= 5u) || (0 != strcmp(acLine + uLen - 5u, "/.git")))
    return DM_FALSE;
  acLine[uLen - 5u] = '\0';

  if ((DM_FALSE == bf__tool_wt_norm_join(acEntryReal, acLine, acCand, sizeof(acCand))) ||
      (DM_FALSE == bf__tool_realpath_sync(acCand, pcWtRealOut, uWtCap)) ||
      (DM_FALSE == bf__tool_path_is_dir(pcWtRealOut)) ||
      (DM_TRUE == bf__tool_wt_is_fs_root(pcWtRealOut)))
    return DM_FALSE;

  /* 双向反链验真：<wt>/.git 必须为常规文件且 gitdir: 精确回指 acEntryReal */
  iN = snprintf(acMetaPath, sizeof(acMetaPath), "%s/.git", pcWtRealOut);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acMetaPath)) ||
      (DM_FALSE == bf__tool_wt_read_meta_line(acMetaPath, acLine, sizeof(acLine))) ||
      (0 != strncmp(acLine, "gitdir:", 7u)))
    return DM_FALSE;

  pcVal = acLine + 7u;
  while ((' ' == *pcVal) || ('\t' == *pcVal))
    pcVal++;
  if ((DM_FALSE == bf__tool_wt_norm_join(pcWtRealOut, pcVal, acCand, sizeof(acCand))) ||
      (DM_FALSE == bf__tool_realpath_sync(acCand, acBackReal, sizeof(acBackReal))))
    return DM_FALSE;
  return bf__tool_wt_paths_equal(acBackReal, acEntryReal);
}

static int bf__tool_check_git_worktree_path(dm_in const char *pcRoot,
                                            dm_in const char *pcTargetPath,
                                            dm_out char *pcResolvedOut, dm_in size_t uCap)
{
  char acRootReal[BF_TOOL_PATH_CAP];
  char acGitReal[BF_TOOL_PATH_CAP];
  char acWtDirReal[BF_TOOL_PATH_CAP];
  char acWtReal[BF_TOOL_PATH_CAP];
  dm_fs_st stScan;
  dm_dirent_st stEnt;
  uint32 u32Scanned = 0u;
  uint32 u32Verified = 0u;
  bool_t bHadNotFound = DM_FALSE;

  if ((NULL == pcRoot) || ('\0' == pcRoot[0]) || (DM_FALSE == bf__tool_wt_is_abs(pcTargetPath)))
    return BF_TOOL_E_PATH_ESCAPE;
  if ((DM_FALSE == bf__tool_realpath_sync(pcRoot, acRootReal, sizeof(acRootReal))) ||
      (DM_OK !=
       bf_biz_tool_check_workspace_path(acRootReal, ".git", acGitReal, sizeof(acGitReal))) ||
      (DM_FALSE == bf__tool_path_is_dir(acGitReal)) ||
      (DM_OK != bf_biz_tool_check_workspace_path(acGitReal, "worktrees", acWtDirReal,
                                                 sizeof(acWtDirReal))) ||
      (DM_FALSE == bf__tool_path_is_dir(acWtDirReal)))
    return BF_TOOL_E_PATH_ESCAPE;

  memset(&stScan, 0, sizeof(stScan));
  if (dm_fs_scandir(NULL, &stScan, acWtDirReal, 0, NULL) < 0)
  {
    dm_fs_req_cleanup(&stScan);
    return BF_TOOL_E_PATH_ESCAPE;
  }
  while ((u32Scanned < BF_TOOL_WT_SCAN_MAX) && (u32Verified < BF_TOOL_WT_VERIFIED_MAX) &&
         (0 == dm_fs_scandir_next(&stScan, &stEnt)))
  {
    int iWtRc = BF_TOOL_E_PATH_ESCAPE;
    u32Scanned++;
    if (DM_FALSE == bf__tool_wt_valid_name(stEnt.name))
      continue;
    if (DM_FALSE == bf__tool_wt_verify_entry(acWtDirReal, stEnt.name, acWtReal, sizeof(acWtReal)))
      continue;
    u32Verified++;
    iWtRc = bf_biz_tool_check_workspace_path(acWtReal, pcTargetPath, pcResolvedOut, uCap);
    if (DM_OK == iWtRc)
    {
      dm_fs_req_cleanup(&stScan);
      return DM_OK;
    }
    if (DM_NOT_FOUND == iWtRc)
      bHadNotFound = DM_TRUE;
  }
  dm_fs_req_cleanup(&stScan);
  return (DM_TRUE == bHadNotFound) ? DM_NOT_FOUND : BF_TOOL_E_PATH_ESCAPE;
}

int bf_biz_tool_file_preview_token_issue(dm_in const char *pcWorkDir, dm_in int64 i64ProjID,
                                         dm_in const char *pcFilePath, dm_in int64 i64NowMs,
                                         dm_out bf_tool_preview_token_st *pstOut)
{
  char acReal[BF_TOOL_PATH_CAP];
  int iRc = DM_OK;

  if ((DM_FALSE == g_stBizTool.bInited) || (i64ProjID <= 0) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  iRc = bf__tool_check_work_or_managed_attach_path(pcWorkDir, pcFilePath, acReal, sizeof(acReal));
  if ((DM_OK != iRc) && (NULL != pcWorkDir) && ('\0' != pcWorkDir[0]) &&
      (DM_TRUE == bf__tool_wt_is_abs(pcFilePath)))
  {
    int iWtRc = bf__tool_check_git_worktree_path(pcWorkDir, pcFilePath, acReal, sizeof(acReal));
    if ((DM_OK == iWtRc) || ((DM_NOT_FOUND == iWtRc) && (DM_NOT_FOUND != iRc)))
      iRc = iWtRc;
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  return bf__tool_preview_token_mint_ex(i64ProjID, acReal, NULL, NULL, 0, 0u, i64NowMs, pstOut);
}

int bf_biz_tool_file_preview_token_issue_roots(dm_in const bf_tool_preview_issue_opt_st *pstOpt,
                                               dm_out bf_tool_preview_token_st *pstOut,
                                               dm_out char *pcResolvedOutOpt,
                                               dm_in size_t uResolvedCap)
{
  bf_tool_preview_issue_opt_st stNormOpt;
  char acNormUri[BF_TOOL_PATH_CAP];
  char acReal[BF_TOOL_PATH_CAP];
  uint32 u32I = 0u;
  int iRc = BF_TOOL_E_PATH_ESCAPE;
  bool_t bHadNotFound = DM_FALSE;

  if ((NULL != pcResolvedOutOpt) && (uResolvedCap > 0u))
  {
    pcResolvedOutOpt[0] = '\0';
  }
  if ((DM_FALSE == g_stBizTool.bInited) || (NULL == pstOpt) || (NULL == pstOut) ||
      (NULL == pstOpt->pcFilePath) || ('\0' == pstOpt->pcFilePath[0]))
  {
    return DM_INVALID;
  }
  stNormOpt = *pstOpt;
  if ((strlen(pstOpt->pcFilePath) >= 7u) && ('f' == bf__tool_ascii_lower(pstOpt->pcFilePath[0])) &&
      ('i' == bf__tool_ascii_lower(pstOpt->pcFilePath[1])) &&
      ('l' == bf__tool_ascii_lower(pstOpt->pcFilePath[2])) &&
      ('e' == bf__tool_ascii_lower(pstOpt->pcFilePath[3])) && (':' == pstOpt->pcFilePath[4]) &&
      ('/' == pstOpt->pcFilePath[5]) && ('/' == pstOpt->pcFilePath[6]))
  {
    iRc = bf_biz_tool_normalize_file_uri(pstOpt->pcFilePath, acNormUri, sizeof(acNormUri));
    if (DM_OK != iRc)
    {
      return iRc;
    }
    stNormOpt.pcFilePath = acNormUri;
    pstOpt = &stNormOpt;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  memset(acReal, 0, sizeof(acReal));
  if ((0 == pstOpt->i64TtlMsOpt) && (0u == pstOpt->u32MaxUsesOpt) && (NULL == pcResolvedOutOpt) &&
      ((NULL == pstOpt->pcMimeHintOpt) || ('\0' == pstOpt->pcMimeHintOpt[0])) &&
      ((NULL == pstOpt->pcFileNameOpt) || ('\0' == pstOpt->pcFileNameOpt[0])))
  {
    if (0u == pstOpt->u32RootCount)
      return bf_biz_tool_file_preview_token_issue_direct(pstOpt->i64ProjID, pstOpt->pcFilePath,
                                                         pstOpt->i64NowMs, pstOut);
    if ((1u == pstOpt->u32RootCount) && (NULL != pstOpt->ppcAuthRoots) && (pstOpt->i64ProjID > 0))
      return bf_biz_tool_file_preview_token_issue(pstOpt->ppcAuthRoots[0], pstOpt->i64ProjID,
                                                  pstOpt->pcFilePath, pstOpt->i64NowMs, pstOut);
  }

  /* 1. 优先尝试受管附件 / CAS 目录白名单（无需依赖工作区根） */
  iRc =
      bf__tool_check_work_or_managed_attach_path(NULL, pstOpt->pcFilePath, acReal, sizeof(acReal));
  if ((DM_OK == iRc) && (DM_TRUE == bf__tool_file_is_regular(acReal)))
  {
    if ((NULL != pcResolvedOutOpt) && (uResolvedCap > 0u))
    {
      bf_str_copy(pcResolvedOutOpt, uResolvedCap, acReal);
    }
    return bf__tool_preview_token_mint_ex(pstOpt->i64ProjID, acReal, pstOpt->pcMimeHintOpt,
                                          pstOpt->pcFileNameOpt, pstOpt->i64TtlMsOpt,
                                          pstOpt->u32MaxUsesOpt, pstOpt->i64NowMs, pstOut);
  }
  if (DM_NOT_FOUND == iRc)
  {
    bHadNotFound = DM_TRUE;
  }

  /* 2. 逐个校验服务端权威项目/Bot工作目录与 extra_dirs 白名单 */
  for (u32I = 0u; (NULL != pstOpt->ppcAuthRoots) && (u32I < pstOpt->u32RootCount); u32I++)
  {
    const char *pcRoot = pstOpt->ppcAuthRoots[u32I];
    if ((NULL == pcRoot) || ('\0' == pcRoot[0]))
    {
      continue;
    }
    memset(acReal, 0, sizeof(acReal));
    iRc = bf_biz_tool_check_workspace_path(pcRoot, pstOpt->pcFilePath, acReal, sizeof(acReal));
    if ((DM_OK != iRc) && (DM_TRUE == bf__tool_wt_is_abs(pstOpt->pcFilePath)))
    {
      int iWtRc =
          bf__tool_check_git_worktree_path(pcRoot, pstOpt->pcFilePath, acReal, sizeof(acReal));
      if ((DM_OK == iWtRc) || ((DM_NOT_FOUND == iWtRc) && (DM_NOT_FOUND != iRc)))
        iRc = iWtRc;
    }
    if (DM_OK == iRc)
    {
      if (DM_TRUE == bf__tool_file_is_regular(acReal))
      {
        if ((NULL != pcResolvedOutOpt) && (uResolvedCap > 0u))
        {
          bf_str_copy(pcResolvedOutOpt, uResolvedCap, acReal);
        }
        return bf__tool_preview_token_mint_ex(pstOpt->i64ProjID, acReal, pstOpt->pcMimeHintOpt,
                                              pstOpt->pcFileNameOpt, pstOpt->i64TtlMsOpt,
                                              pstOpt->u32MaxUsesOpt, pstOpt->i64NowMs, pstOut);
      }
      bHadNotFound = DM_TRUE;
    }
    else if (DM_NOT_FOUND == iRc)
    {
      bHadNotFound = DM_TRUE;
    }
  }
  return (DM_TRUE == bHadNotFound) ? DM_NOT_FOUND : BF_TOOL_E_PATH_ESCAPE;
}

static int bf__tool_preview_consume_impl(dm_in const char *pcToken, dm_in int64 i64NowMs,
                                         dm_in bool_t bConsume, dm_out char *pcResolvedPathOut,
                                         dm_in size_t uPathCap, dm_out char *pcMimeOutOpt,
                                         dm_in size_t uMimeCap, dm_out char *pcFileNameOutOpt,
                                         dm_in size_t uFileNameCap,
                                         dm_out uint32 *pu32RemainingUses)
{
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  size_t uTokLen = 0u;
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;

  if ((NULL != pcMimeOutOpt) && (uMimeCap > 0u))
    pcMimeOutOpt[0] = '\0';
  if ((NULL != pcFileNameOutOpt) && (uFileNameCap > 0u))
    pcFileNameOutOpt[0] = '\0';
  if ((DM_FALSE == g_stBizTool.bInited) || (NULL == pcToken))
    return DM_INVALID;
  uTokLen = strlen(pcToken);
  if (48u != uTokLen)
    return DM_NOT_FOUND;

  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_PREVIEW_TOKEN_MAX; u32I++)
  {
    bf__tool_preview_slot_st *pstS = &g_stBizTool.astTokens[u32I];
    if (DM_FALSE == pstS->bUsed)
      continue;
    if (DM_TRUE == dm_crypto_const_eq(pstS->acToken, pcToken, 48u))
    {
      if (i64Now > pstS->i64ExpireMs)
      {
        dm_crypto_zero(pstS, sizeof(*pstS));
        iRc = DM_NOT_FOUND;
      }
      else if (0u == pstS->u32UsesLeft)
      {
        dm_crypto_zero(pstS, sizeof(*pstS));
        iRc = DM_PERM;
      }
      else
      {
        if (DM_TRUE == bConsume)
          pstS->u32UsesLeft--;
        if ((NULL != pcResolvedPathOut) && (uPathCap > 0u))
          bf_str_copy(pcResolvedPathOut, uPathCap, pstS->acResolvedPath);
        if ((NULL != pcMimeOutOpt) && (uMimeCap > 0u))
          bf_str_copy(pcMimeOutOpt, uMimeCap, pstS->acMimeHint);
        if ((NULL != pcFileNameOutOpt) && (uFileNameCap > 0u))
          bf_str_copy(pcFileNameOutOpt, uFileNameCap, pstS->acFileName);
        if (NULL != pu32RemainingUses)
          *pu32RemainingUses = pstS->u32UsesLeft;
        iRc = DM_OK;
      }
      break;
    }
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
  return iRc;
}

int bf_biz_tool_file_preview_token_consume(dm_in const char *pcToken, dm_in int64 i64NowMs,
                                           dm_out char *pcResolvedPathOut, dm_in size_t uPathCap,
                                           dm_out uint32 *pu32RemainingUses)
{
  return bf__tool_preview_consume_impl(pcToken, i64NowMs, DM_TRUE, pcResolvedPathOut, uPathCap,
                                       NULL, 0u, NULL, 0u, pu32RemainingUses);
}

int bf_biz_tool_file_preview_token_consume_ex(dm_in const char *pcToken, dm_in int64 i64NowMs,
                                              dm_out char *pcResolvedPathOut, dm_in size_t uPathCap,
                                              dm_out char *pcMimeOutOpt, dm_in size_t uMimeCap,
                                              dm_out char *pcFileNameOutOpt,
                                              dm_in size_t uFileNameCap,
                                              dm_out uint32 *pu32RemainingUses)
{
  if ((NULL == pcMimeOutOpt) && (NULL == pcFileNameOutOpt))
  {
    return bf_biz_tool_file_preview_token_consume(pcToken, i64NowMs, pcResolvedPathOut, uPathCap,
                                                  pu32RemainingUses);
  }
  return bf__tool_preview_consume_impl(pcToken, i64NowMs, DM_TRUE, pcResolvedPathOut, uPathCap,
                                       pcMimeOutOpt, uMimeCap, pcFileNameOutOpt, uFileNameCap,
                                       pu32RemainingUses);
}

int bf_biz_tool_file_preview_token_peek_ex(dm_in const char *pcToken, dm_in int64 i64NowMs,
                                           dm_out char *pcResolvedPathOut, dm_in size_t uPathCap,
                                           dm_out char *pcMimeOutOpt, dm_in size_t uMimeCap,
                                           dm_out char *pcFileNameOutOpt, dm_in size_t uFileNameCap,
                                           dm_out uint32 *pu32RemainingUses)
{
  return bf__tool_preview_consume_impl(pcToken, i64NowMs, DM_FALSE, pcResolvedPathOut, uPathCap,
                                       pcMimeOutOpt, uMimeCap, pcFileNameOutOpt, uFileNameCap,
                                       pu32RemainingUses);
}

static bool_t bf__tool_attach_name_has_traversal(dm_in const char *pcName)
{
  size_t uI = 0u;
  if ((NULL == pcName) || ('\0' == pcName[0]))
  {
    return DM_FALSE;
  }
  if (('/' == pcName[0]) || ('\\' == pcName[0]))
  {
    return DM_TRUE;
  }
  for (uI = 0u; '\0' != pcName[uI]; uI++)
  {
    unsigned char uc = (unsigned char)pcName[uI];
    if (uc < 0x20u)
    {
      return DM_TRUE;
    }
    if (('.' == pcName[uI]) && ('.' == pcName[uI + 1u]))
    {
      bool_t bPrevSep = ((0u == uI) || ('/' == pcName[uI - 1u]) || ('\\' == pcName[uI - 1u]))
                            ? DM_TRUE
                            : DM_FALSE;
      bool_t bNextSep =
          (('\0' == pcName[uI + 2u]) || ('/' == pcName[uI + 2u]) || ('\\' == pcName[uI + 2u]))
              ? DM_TRUE
              : DM_FALSE;
      if ((DM_TRUE == bPrevSep) && (DM_TRUE == bNextSep))
      {
        return DM_TRUE;
      }
    }
  }
  return DM_FALSE;
}

static void bf__tool_sanitize_attach_name(dm_in const char *pcRaw, dm_out char *pcOut,
                                          dm_in size_t uCap)
{
  const char *pcBase = pcRaw;
  const char *pcP = NULL;
  size_t uOut = 0u;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if ((NULL == pcRaw) || ('\0' == pcRaw[0]))
  {
    bf_str_copy(pcOut, uCap, "attachment.bin");
    return;
  }
  for (pcP = pcRaw; '\0' != *pcP; pcP++)
  {
    if (('/' == *pcP) || ('\\' == *pcP))
    {
      pcBase = pcP + 1;
    }
  }
  while (('.' == *pcBase) || (' ' == *pcBase) || ('\t' == *pcBase))
  {
    pcBase++;
  }
  for (pcP = pcBase; ('\0' != *pcP) && ((uOut + 1u) < uCap) && (uOut < 120u); pcP++)
  {
    unsigned char uc = (unsigned char)*pcP;
    if ((uc < 0x20u) || ('/' == *pcP) || ('\\' == *pcP) || (':' == *pcP) || ('*' == *pcP) ||
        ('?' == *pcP) || ('"' == *pcP) || ('<' == *pcP) || ('>' == *pcP) || ('|' == *pcP))
    {
      pcOut[uOut++] = '_';
    }
    else
    {
      pcOut[uOut++] = *pcP;
    }
  }
  while ((uOut > 0u) && ((' ' == pcOut[uOut - 1u]) || ('.' == pcOut[uOut - 1u])))
  {
    uOut--;
  }
  pcOut[uOut] = '\0';
  if (0u == uOut)
  {
    bf_str_copy(pcOut, uCap, "attachment.bin");
  }
}

int bf_biz_tool_save_attachment_blob(dm_in const bf_tool_attach_save_req_st *pstReq,
                                     dm_out bf_tool_attach_save_res_st *pstOut)
{
  char acAttachDir[896];
  char acRealDir[896];
  char acSanitized[160];
  char acDestPath[1024];
  char acFinalPath[1024];
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  char acHex[65];
  int iRc = DM_OK;
  int iN = 0;

  if ((NULL == pstReq) || (NULL == pstOut) || (NULL == pstReq->pu8Raw) || (0u == pstReq->uRawLen))
  {
    return DM_INVALID;
  }
  if (pstReq->uRawLen > BF_ATTACH_SAVE_MAX_BYTES)
  {
    return DM_OVERFLOW;
  }
  if ((NULL == pstReq->pcFileName) || ('\0' == pstReq->pcFileName[0]))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == bf__tool_attach_name_has_traversal(pstReq->pcFileName))
  {
    return BF_TOOL_E_PATH_ESCAPE;
  }

  memset(pstOut, 0, sizeof(*pstOut));
  memset(acAttachDir, 0, sizeof(acAttachDir));
  memset(acRealDir, 0, sizeof(acRealDir));
  memset(acSanitized, 0, sizeof(acSanitized));
  memset(acDestPath, 0, sizeof(acDestPath));
  memset(acFinalPath, 0, sizeof(acFinalPath));

  if (DM_FALSE == bf_biz_tool_get_managed_attach_dir(acAttachDir, sizeof(acAttachDir)))
  {
    return DM_OVERFLOW;
  }
  iRc = dm_fs_mkdir_p(acAttachDir, 0700);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_FALSE == bf__tool_realpath_sync(acAttachDir, acRealDir, sizeof(acRealDir)))
  {
    bf_str_copy(acRealDir, sizeof(acRealDir), acAttachDir);
  }

  memset(au8Dig, 0, sizeof(au8Dig));
  memset(acHex, 0, sizeof(acHex));
  (void)dm_sha256_buf(pstReq->pu8Raw, pstReq->uRawLen, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, acHex, sizeof(acHex));

  bf__tool_sanitize_attach_name(pstReq->pcFileName, acSanitized, sizeof(acSanitized));
  iN = snprintf(acDestPath, sizeof(acDestPath), "%s/%.16s_%s", acRealDir, acHex, acSanitized);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acDestPath)))
  {
    return DM_OVERFLOW;
  }

  iRc = dm_fs_write_atomic(acDestPath, pstReq->pu8Raw, pstReq->uRawLen, 0600);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_FALSE == bf__tool_realpath_sync(acDestPath, acFinalPath, sizeof(acFinalPath)))
  {
    bf_str_copy(acFinalPath, sizeof(acFinalPath), acDestPath);
  }

  if ((NULL != pstReq->pcAttachmentID) && ('\0' != pstReq->pcAttachmentID[0]))
  {
    bf_str_copy(pstOut->acAttachmentID, sizeof(pstOut->acAttachmentID), pstReq->pcAttachmentID);
  }
  else
  {
    (void)snprintf(pstOut->acAttachmentID, sizeof(pstOut->acAttachmentID), "att_%.16s", acHex);
  }
  bf_str_copy(pstOut->acPath, sizeof(pstOut->acPath), acFinalPath);
  bf_str_copy(pstOut->acSha256, sizeof(pstOut->acSha256), acHex);
  bf_str_copy(pstOut->acName, sizeof(pstOut->acName), acSanitized);
  bf_str_copy(pstOut->acMimeType, sizeof(pstOut->acMimeType),
              ((NULL != pstReq->pcMimeType) && ('\0' != pstReq->pcMimeType[0]))
                  ? pstReq->pcMimeType
                  : "application/octet-stream");
  pstOut->u64SizeBytes = (uint64)pstReq->uRawLen;
  return DM_OK;
}

/* ======================== BF-870: file:// URI 归一化与权威媒体元数据 ======================== */

static int bf__tool_hex_nibble(dm_in char cCh)
{
  if ((cCh >= '0') && (cCh <= '9'))
    return (int)(cCh - '0');
  if ((cCh >= 'a') && (cCh <= 'f'))
    return (int)(cCh - 'a') + 10;
  if ((cCh >= 'A') && (cCh <= 'F'))
    return (int)(cCh - 'A') + 10;
  return -1;
}

static bool_t bf__tool_starts_with_ci(dm_in const char *pcStr, dm_in const char *pcPrefix)
{
  size_t uI = 0u;
  if ((NULL == pcStr) || (NULL == pcPrefix))
    return DM_FALSE;
  for (uI = 0u; '\0' != pcPrefix[uI]; uI++)
  {
    if (bf__tool_ascii_lower(pcStr[uI]) != bf__tool_ascii_lower(pcPrefix[uI]))
      return DM_FALSE;
  }
  return DM_TRUE;
}

int bf_biz_tool_normalize_file_uri(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcP = NULL;
  char acDec[BF_TOOL_PATH_CAP];
  size_t uOut = 0u;
  const char *pcNormSrc = NULL;

  if ((NULL != pcOut) && (uCap > 0u))
    pcOut[0] = '\0';
  if ((NULL == pcIn) || ('\0' == pcIn[0]) || (NULL == pcOut) || (uCap < 2u))
    return DM_INVALID;
  if (DM_FALSE == bf__tool_starts_with_ci(pcIn, "file://"))
  {
    bf_str_copy(pcOut, uCap, pcIn);
    return DM_OK;
  }
  pcP = pcIn + 7u;
  if (DM_TRUE == bf__tool_starts_with_ci(pcP, "localhost/"))
    pcP += 9u; /* 保留前导 '/' */
  else if ('/' != pcP[0])
    return BF_TOOL_E_PATH_ESCAPE; /* 禁止非 localhost 远端 host authority */

  while (('\0' != *pcP) && ('?' != *pcP) && ('#' != *pcP))
  {
    if ((uOut + 1u) >= sizeof(acDec))
      return DM_OVERFLOW;
    if ('%' == *pcP)
    {
      int iHi = bf__tool_hex_nibble(pcP[1]);
      int iLo = (iHi >= 0) ? bf__tool_hex_nibble(pcP[2]) : -1;
      unsigned char ucByte = 0u;
      if ((iHi < 0) || (iLo < 0))
        return BF_TOOL_E_PATH_ESCAPE;
      ucByte = (unsigned char)((iHi << 4) | iLo);
      if (0u == ucByte)
        return BF_TOOL_E_PATH_ESCAPE; /* 拒绝 %00 NUL 注入 */
      acDec[uOut++] = (char)ucByte;
      pcP += 3u;
    }
    else
    {
      acDec[uOut++] = *pcP++;
    }
  }
  acDec[uOut] = '\0';
  if (0u == uOut)
    return BF_TOOL_E_PATH_ESCAPE;

  pcNormSrc = acDec;
  /* Windows 盘符 URI: file:///C:/foo -> C:/foo */
  if (('/' == acDec[0]) && (0 != isalpha((unsigned char)acDec[1])) && (':' == acDec[2]) &&
      (('\0' == acDec[3]) || ('/' == acDec[3]) || ('\\' == acDec[3])))
  {
    pcNormSrc = acDec + 1u;
  }
  return dm_fs_path_normalize(pcNormSrc, pcOut, uCap);
}

static void bf__tool_extract_ext(dm_in const char *pcPath, dm_out char *pcExt, dm_in size_t uCap)
{
  const char *pcBase = pcPath;
  const char *pcS1 = NULL;
  const char *pcS2 = NULL;
  const char *pcDot = NULL;
  size_t uI = 0u;

  pcExt[0] = '\0';
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return;
  pcS1 = strrchr(pcPath, '/');
  pcS2 = strrchr(pcPath, '\\');
  if ((NULL != pcS2) && ((NULL == pcS1) || (pcS2 > pcS1)))
    pcS1 = pcS2;
  if (NULL != pcS1)
    pcBase = pcS1 + 1;
  pcDot = strrchr(pcBase, '.');
  if ((NULL == pcDot) || (pcDot == pcBase) || ('\0' == pcDot[1]))
    return;
  pcDot++;
  for (uI = 0u; ('\0' != pcDot[uI]) && ((uI + 1u) < uCap); uI++)
    pcExt[uI] = bf__tool_ascii_lower(pcDot[uI]);
  pcExt[uI] = '\0';
}

static const char *bf__tool_mime_from_ext(dm_in const char *pcExt)
{
  static const struct
  {
    const char *pcExt;
    const char *pcMime;
  } s_astMap[] = {
      {"png", "image/png"},
      {"jpg", "image/jpeg"},
      {"jpeg", "image/jpeg"},
      {"gif", "image/gif"},
      {"webp", "image/webp"},
      {"svg", "image/svg+xml"},
      {"bmp", "image/bmp"},
      {"ico", "image/x-icon"},
      {"avif", "image/avif"},
      {"pdf", "application/pdf"},
      {"html", "text/html; charset=utf-8"},
      {"htm", "text/html; charset=utf-8"},
      {"css", "text/css; charset=utf-8"},
      {"xml", "application/xml; charset=utf-8"},
      {"mp4", "video/mp4"},
      {"mov", "video/quicktime"},
      {"webm", "video/webm"},
      {"mp3", "audio/mpeg"},
      {"m4a", "audio/mp4"},
      {"ogg", "audio/ogg"},
      {"wav", "audio/wav"},
      {"json", "application/json; charset=utf-8"},
      {"md", "text/plain; charset=utf-8"},
      {"txt", "text/plain; charset=utf-8"},
      {"csv", "text/plain; charset=utf-8"},
      {"log", "text/plain; charset=utf-8"},
      {"yaml", "text/plain; charset=utf-8"},
      {"yml", "text/plain; charset=utf-8"},
      {"toml", "text/plain; charset=utf-8"},
      {"c", "text/plain; charset=utf-8"},
      {"h", "text/plain; charset=utf-8"},
      {"py", "text/plain; charset=utf-8"},
      {"js", "text/plain; charset=utf-8"},
      {"ts", "text/plain; charset=utf-8"},
  };
  size_t uI = 0u;
  if ((NULL == pcExt) || ('\0' == pcExt[0]))
    return "application/octet-stream";
  for (uI = 0u; uI < (sizeof(s_astMap) / sizeof(s_astMap[0])); uI++)
  {
    if (0 == strcmp(pcExt, s_astMap[uI].pcExt))
      return s_astMap[uI].pcMime;
  }
  return "application/octet-stream";
}

static bool_t bf__tool_mime_can_inline(dm_in const char *pcMime)
{
  if ((NULL == pcMime) || ('\0' == pcMime[0]))
    return DM_FALSE;
  if ((0 == strncmp(pcMime, "image/", 6u)) || (0 == strncmp(pcMime, "text/", 5u)) ||
      (0 == strncmp(pcMime, "application/pdf", 15u)) ||
      (0 == strncmp(pcMime, "application/json", 16u)) ||
      (0 == strncmp(pcMime, "application/xml", 15u)) || (0 == strncmp(pcMime, "video/mp4", 9u)) ||
      (0 == strncmp(pcMime, "video/webm", 10u)) || (0 == strncmp(pcMime, "video/quicktime", 15u)) ||
      (0 == strncmp(pcMime, "audio/mpeg", 10u)) || (0 == strncmp(pcMime, "audio/mp4", 9u)) ||
      (0 == strncmp(pcMime, "audio/ogg", 9u)) || (0 == strncmp(pcMime, "audio/wav", 9u)))
    return DM_TRUE;
  return DM_FALSE;
}

void bf_biz_tool_fill_media_meta(dm_in const char *pcNameOrPath, dm_in const char *pcMimeOpt,
                                 dm_in const char *pcTokenOpt, dm_in const char *pcLocalDeviceID,
                                 dm_in const char *pcSourceDeviceOpt, dm_in bool_t bFileIsLocal,
                                 dm_out bf_tool_media_meta_st *pstOut)
{
  const char *pcLocal =
      ((NULL != pcLocalDeviceID) && ('\0' != pcLocalDeviceID[0])) ? pcLocalDeviceID : "local";
  const char *pcSrc = pcLocal;
  bool_t bSameDev = DM_TRUE;

  if (NULL == pstOut)
    return;
  memset(pstOut, 0, sizeof(*pstOut));
  bf__tool_extract_ext(pcNameOrPath, pstOut->acFileExt, sizeof(pstOut->acFileExt));
  if ((NULL != pcMimeOpt) && ('\0' != pcMimeOpt[0]) &&
      (0 != strcmp(pcMimeOpt, "application/octet-stream")))
    bf_str_copy(pstOut->acMimeType, sizeof(pstOut->acMimeType), pcMimeOpt);
  else
    bf_str_copy(pstOut->acMimeType, sizeof(pstOut->acMimeType),
                bf__tool_mime_from_ext(pstOut->acFileExt));

  pstOut->bCanInlinePreview = bf__tool_mime_can_inline(pstOut->acMimeType);
  if ((NULL != pcTokenOpt) && ('\0' != pcTokenOpt[0]))
  {
    (void)snprintf(pstOut->acPreviewUrl, sizeof(pstOut->acPreviewUrl), "/file/%s", pcTokenOpt);
    if (0 == strncmp(pstOut->acMimeType, "image/", 6u))
      (void)snprintf(pstOut->acThumbUrl, sizeof(pstOut->acThumbUrl), "/file/%s?thumb=1",
                     pcTokenOpt);
  }
  if ((NULL != pcSourceDeviceOpt) && ('\0' != pcSourceDeviceOpt[0]) &&
      (0 != strcmp(pcSourceDeviceOpt, "local")) && (0 != strcmp(pcSourceDeviceOpt, pcLocal)))
  {
    pcSrc = pcSourceDeviceOpt;
    bSameDev = DM_FALSE;
  }
  bf_str_copy(pstOut->acSourceDeviceID, sizeof(pstOut->acSourceDeviceID), pcSrc);
  pstOut->bIsLocal = ((DM_TRUE == bSameDev) && (DM_TRUE == bFileIsLocal)) ? DM_TRUE : DM_FALSE;
}

/* ======================== Train-3 Option A: Preview 异步 DB 作业 ======================== */

typedef struct bf__prev_stage_ctx
{
  char acResolvedPath[BF_TOOL_PATH_CAP];
  char acSha256[65];
  char acMimeHint[96];
  char acLocalDeviceID[64];
  bf_tool_preview_stage_done_cb pfDone;
  void *pvUser;
} bf__prev_stage_ctx_st;

static int bf__prev_stage_db_work(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__prev_stage_ctx_st *pstC = (bf__prev_stage_ctx_st *)pvUser;
  if ((NULL == pstDb) || (NULL == pstC))
    return DM_INVALID;
  return blob_index_ensure_local_file_db(
      pstDb, pstC->acResolvedPath, ('\0' != pstC->acSha256[0]) ? pstC->acSha256 : NULL,
      pstC->acMimeHint, pstC->acLocalDeviceID, pstC->acSha256, sizeof(pstC->acSha256));
}

static void bf__prev_stage_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__prev_stage_ctx_st *pstC = (bf__prev_stage_ctx_st *)pvUser;
  if (NULL == pstC)
    return;
  if (NULL != pstC->pfDone)
    pstC->pfDone(iRc, pstC->acSha256, pstC->pvUser);
  dm_free_tag(pstC);
}

int bf_biz_tool_preview_stage_blob_async(dm_in const char *pcResolvedPath,
                                         dm_in const char *pcShaOpt, dm_in const char *pcMimeHint,
                                         dm_in const char *pcLocalDeviceID,
                                         dm_in bf_tool_preview_stage_done_cb pfDone,
                                         dm_io void *pvUser)
{
  bf__prev_stage_ctx_st *pstC = NULL;
  int iRc = DM_OK;
  if ((NULL == pcResolvedPath) || ('\0' == pcResolvedPath[0]) || (NULL == pfDone))
    return DM_INVALID;
  pstC = (bf__prev_stage_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
    return DM_ALLOC;
  bf_str_copy(pstC->acResolvedPath, sizeof(pstC->acResolvedPath), pcResolvedPath);
  if (NULL != pcShaOpt)
    bf_str_copy(pstC->acSha256, sizeof(pstC->acSha256), pcShaOpt);
  if (NULL != pcMimeHint)
    bf_str_copy(pstC->acMimeHint, sizeof(pstC->acMimeHint), pcMimeHint);
  if (NULL != pcLocalDeviceID)
    bf_str_copy(pstC->acLocalDeviceID, sizeof(pstC->acLocalDeviceID), pcLocalDeviceID);
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  iRc = dm_db_submit(bf__prev_stage_db_work, bf__prev_stage_db_done, pstC);
  if (DM_OK != iRc)
    dm_free_tag(pstC);
  return iRc;
}

typedef struct bf__prev_res_ctx
{
  bf_tool_preview_resolve_req_st stReq;
  bf_tool_preview_resolve_res_st stRes;
  bf_tool_preview_resolve_done_cb pfDone;
  void *pvUser;
} bf__prev_res_ctx_st;

static const char *bf__prev_res_base(dm_in const char *pcPath)
{
  const char *pcS1 = (NULL != pcPath) ? strrchr(pcPath, '/') : NULL;
  const char *pcS2 = (NULL != pcPath) ? strrchr(pcPath, '\\') : NULL;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return "";
  if ((NULL != pcS2) && ((NULL == pcS1) || (pcS2 > pcS1)))
    pcS1 = pcS2;
  return (NULL != pcS1) ? (pcS1 + 1) : pcPath;
}

static int bf__prev_res_db_work(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__prev_res_ctx_st *pstC = (bf__prev_res_ctx_st *)pvUser;
  bf_tool_preview_resolve_req_st *pstReq = &pstC->stReq;
  bf_tool_preview_resolve_res_st *pstRes = &pstC->stRes;
  int iAttachRc = DM_OK;

  pstRes->i64ProjID = pstReq->i64ProjID;
  pstRes->i64BotID = pstReq->i64BotID;
  bf_str_copy(pstRes->acFilePath, sizeof(pstRes->acFilePath), pstReq->acFilePath);
  bf_str_copy(pstRes->acSha256, sizeof(pstRes->acSha256), pstReq->acSha256);
  bf_str_copy(pstRes->acMimeHint, sizeof(pstRes->acMimeHint), pstReq->acMimeHint);
  bf_str_copy(pstRes->acFileName, sizeof(pstRes->acFileName), pstReq->acFileName);
  bf_str_copy(pstRes->acBotUid, sizeof(pstRes->acBotUid), pstReq->acBotUid);

  if ((DM_TRUE == pstReq->bStageBlob) && ('\0' != pstReq->acBotUid[0]))
  {
    int64 i64ResBot = bf_chat_bot_find_id_by_uid_db(pstDb, pstReq->acBotUid);
    int64 i64BotProj = 0;
    if ((i64ResBot <= 0) ||
        (DM_OK != bf_chat_bot_get_rturn_meta_db(pstDb, i64ResBot, &i64BotProj, NULL, 0u, NULL, 0u)))
      return DM_NOT_FOUND;
    if (('\0' != pstReq->acProjUid[0]) && (pstRes->i64ProjID > 0) &&
        (i64BotProj != pstRes->i64ProjID))
      return DM_PERM;
    pstRes->i64BotID = i64ResBot;
    pstRes->i64ProjID = i64BotProj;
  }
  if (pstReq->i64AttachID > 0)
  {
    iAttachRc = bf_biz_tool_attach_get_by_id_db(pstDb, pstReq->i64AttachID, &pstRes->stAttach);
    if (DM_OK == iAttachRc)
    {
      if ((pstRes->i64ProjID > 0) && (pstRes->stAttach.i64ProjID > 0) &&
          (pstRes->stAttach.i64ProjID != pstRes->i64ProjID))
        return DM_PERM;
      if ('\0' == pstRes->acFilePath[0])
        bf_str_copy(pstRes->acFilePath, sizeof(pstRes->acFilePath), pstRes->stAttach.acFilePath);
      if (pstRes->i64ProjID <= 0)
        pstRes->i64ProjID = pstRes->stAttach.i64ProjID;
      if (('\0' == pstRes->acSha256[0]) && ('\0' != pstRes->stAttach.acSha256[0]))
        bf_str_copy(pstRes->acSha256, sizeof(pstRes->acSha256), pstRes->stAttach.acSha256);
      if (('\0' == pstRes->acMimeHint[0]) && ('\0' != pstRes->stAttach.acMimeType[0]))
        bf_str_copy(pstRes->acMimeHint, sizeof(pstRes->acMimeHint), pstRes->stAttach.acMimeType);
      if (('\0' == pstRes->acFileName[0]) && ('\0' != pstRes->stAttach.acFilePath[0]))
        bf_str_copy(pstRes->acFileName, sizeof(pstRes->acFileName),
                    bf__prev_res_base(pstRes->stAttach.acFilePath));
    }
  }
  if ((pstRes->i64ProjID <= 0) && (pstReq->i64ConvID > 0))
  {
    int64 i64ConvProj = bf_chat_conv_get_proj_id_db(pstDb, pstReq->i64ConvID);
    if (i64ConvProj > 0)
      pstRes->i64ProjID = i64ConvProj;
  }
  if ((pstRes->i64BotID > 0) && ('\0' == pstRes->acBotUid[0]))
    (void)bf_chat_bot_get_uid_db(pstDb, pstRes->i64BotID, pstRes->acBotUid,
                                 sizeof(pstRes->acBotUid));
  if ((pstRes->i64ProjID > 0) && ((pstRes->i64BotID <= 0) || (DM_TRUE == pstReq->bStageBlob)))
  {
    int64 i64ScopeConv = (DM_TRUE == pstReq->bStageBlob) ? 0 : pstReq->i64ConvID;
    (void)bf_chat_list_scope_bots_db(pstDb, pstRes->i64ProjID, i64ScopeConv, pstRes->ai64ScopeBots,
                                     pstRes->aacScopeBotUids, BF_TOOL_PREV_SCOPE_BOTS_MAX,
                                     &pstRes->u32ScopeBotCnt);
  }
  if (('\0' == pstRes->acSha256[0]) && ('\0' != pstRes->acFilePath[0]))
  {
    (void)bf_biz_tool_attach_find_sha_by_path_db(pstDb, pstRes->acFilePath, pstRes->acSha256,
                                                 sizeof(pstRes->acSha256));
  }
  if ('\0' != pstRes->acSha256[0])
  {
    char acBlobMime[96];
    memset(acBlobMime, 0, sizeof(acBlobMime));
    (void)blob_index_resolve_local_path_db(pstDb, pstRes->acSha256, pstRes->acBlobFallbackPath,
                                           sizeof(pstRes->acBlobFallbackPath), acBlobMime,
                                           sizeof(acBlobMime));
    if ((('\0' == pstRes->acMimeHint[0]) ||
         (0 == strcmp(pstRes->acMimeHint, "application/octet-stream"))) &&
        ('\0' != acBlobMime[0]) && (0 != strcmp(acBlobMime, "application/octet-stream")))
    {
      bf_str_copy(pstRes->acMimeHint, sizeof(pstRes->acMimeHint), acBlobMime);
    }
  }
  if (('\0' != pstRes->acFilePath[0]) || ('\0' != pstRes->acBlobFallbackPath[0]))
    return DM_OK;
  return (DM_OK != iAttachRc) ? iAttachRc : DM_NOT_FOUND;
}

static void bf__prev_res_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__prev_res_ctx_st *pstC = (bf__prev_res_ctx_st *)pvUser;
  if (NULL == pstC)
    return;
  if (NULL != pstC->pfDone)
    pstC->pfDone(iRc, &pstC->stRes, pstC->pvUser);
  dm_free_tag(pstC);
}

int bf_biz_tool_preview_resolve_attach_async(dm_in const bf_tool_preview_resolve_req_st *pstReq,
                                             dm_in bf_tool_preview_resolve_done_cb pfDone,
                                             dm_io void *pvUser)
{
  bf__prev_res_ctx_st *pstC = NULL;
  int iRc = DM_OK;
  if ((NULL == pstReq) || (NULL == pfDone))
    return DM_INVALID;
  pstC = (bf__prev_res_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
    return DM_ALLOC;
  pstC->stReq = *pstReq;
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  iRc = dm_db_submit(bf__prev_res_db_work, bf__prev_res_db_done, pstC);
  if (DM_OK != iRc)
    dm_free_tag(pstC);
  return iRc;
}
