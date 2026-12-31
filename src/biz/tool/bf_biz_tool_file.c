/**
 ******************************************************************************
 * @file    bf_biz_tool_file.c
 * @brief   B4 工作区附件防穿越、保留天数策略（0..3650）、安全缓存清理
 *          （5 分钟新文件 / .botflow/.gitignore / 源码硬保护）与 3 次预览令牌实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.file"

#include "bf_biz_tool_priv.h"
#include "svc/blob/bf_svc_blob.h"

#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

/* ============================ 工作区路径防穿越校验 ============================ */

static bool_t bf__tool_is_alpha(dm_in char cCh)
{
  return (((cCh >= 'A') && (cCh <= 'Z')) || ((cCh >= 'a') && (cCh <= 'z'))) ? DM_TRUE : DM_FALSE;
}

static void bf__tool_norm_slashes_inplace(dm_io char *pcPath)
{
  size_t uI = 0u;
  size_t uLen = 0u;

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

bool_t bf__tool_realpath_sync(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap)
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
    bf_str_copy(pcOut, uCap, (const char *)dm_fs_get_ptr(&stReq));
    bf__tool_norm_slashes_inplace(pcOut);
    dm_fs_req_cleanup(&stReq);
    return DM_TRUE;
  }
  dm_fs_req_cleanup(&stReq);
  return DM_FALSE;
}

static bool_t bf__tool_entry_exists_or_symlink(dm_in const char *pcPath)
{
  dm_fs_st stReq;
  int iRc = 0;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_lstat(NULL, &stReq, pcPath, NULL);
  dm_fs_req_cleanup(&stReq);
  if (0 == iRc)
  {
    return DM_TRUE;
  }
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_readlink(NULL, &stReq, pcPath, NULL);
  dm_fs_req_cleanup(&stReq);
  return (0 == iRc) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__tool_is_under_dir(dm_in const char *pcRoot, dm_in const char *pcTarget)
{
  char acRootNorm[DM_FS_PATH_MAX];
  char acTargetNorm[DM_FS_PATH_MAX];
  size_t uRootLen = 0u;
  size_t uTargetLen = 0u;
  bool_t bWinDrive = DM_FALSE;
  size_t uI = 0u;

  if ((DM_OK != dm_fs_path_normalize(pcRoot, acRootNorm, sizeof(acRootNorm))) ||
      (DM_OK != dm_fs_path_normalize(pcTarget, acTargetNorm, sizeof(acTargetNorm))))
  {
    return DM_FALSE;
  }
  uRootLen = strlen(acRootNorm);
  uTargetLen = strlen(acTargetNorm);
  bWinDrive = ((uRootLen >= 3u) && (DM_TRUE == bf__tool_is_alpha(acRootNorm[0])) &&
               (':' == acRootNorm[1]) && ('/' == acRootNorm[2]))
                  ? DM_TRUE
                  : DM_FALSE;

  if (uTargetLen < uRootLen)
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bWinDrive)
  {
    for (uI = 0u; uI < uRootLen; uI++)
    {
      if (bf__tool_ascii_lower(acRootNorm[uI]) != bf__tool_ascii_lower(acTargetNorm[uI]))
      {
        return DM_FALSE;
      }
    }
  }
  else if (0 != memcmp(acRootNorm, acTargetNorm, uRootLen))
  {
    return DM_FALSE;
  }
  if (uTargetLen == uRootLen)
  {
    return DM_TRUE;
  }
  if (((1u == uRootLen) && ('/' == acRootNorm[0])) || ((DM_TRUE == bWinDrive) && (3u == uRootLen)))
  {
    return DM_TRUE;
  }
  return ('/' == acTargetNorm[uRootLen]) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__tool_is_abs_path(dm_in const char *pcPath)
{
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  if ('/' == pcPath[0])
  {
    return DM_TRUE;
  }
  if ((DM_TRUE == bf__tool_is_alpha(pcPath[0])) && (':' == pcPath[1]) &&
      (('/' == pcPath[2]) || ('\\' == pcPath[2])))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf__tool_has_escape_syntax(dm_in const char *pcPath)
{
  size_t uLen = strlen(pcPath);
  size_t uI = 0u;
  size_t uSegStart = 0u;

  /* 拦截 UNC/设备路径（\\server\share、//server/share、\\?\...）与前导单反斜杠 */
  if (('\\' == pcPath[0]) || (('/' == pcPath[0]) && (('/' == pcPath[1]) || ('\\' == pcPath[1]))))
  {
    return DM_TRUE;
  }
  /* 拦截 Windows 盘符相对路径（如 C:foo 或仅 C:），盘符冒号后必须紧跟 / 或 \ */
  if ((DM_TRUE == bf__tool_is_alpha(pcPath[0])) && (':' == pcPath[1]) && ('/' != pcPath[2]) &&
      ('\\' != pcPath[2]))
  {
    return DM_TRUE;
  }

  for (uI = 0u; uI <= uLen; uI++)
  {
    if (uI < uLen)
    {
      unsigned char u8Ch = (unsigned char)pcPath[uI];
      if ((u8Ch < 0x20u) || (0x7Fu == u8Ch))
      {
        return DM_TRUE;
      }
      if (('%' == pcPath[uI]) && ((uI + 2u) < uLen))
      {
        char c1 = bf__tool_ascii_lower(pcPath[uI + 1u]);
        char c2 = bf__tool_ascii_lower(pcPath[uI + 2u]);
        if ((('2' == c1) && (('e' == c2) || ('f' == c2))) || (('5' == c1) && ('c' == c2)))
        {
          return DM_TRUE;
        }
      }
    }
    if ((uI == uLen) || ('/' == pcPath[uI]) || ('\\' == pcPath[uI]))
    {
      size_t uSegLen = uI - uSegStart;
      if ((2u == uSegLen) && ('.' == pcPath[uSegStart]) && ('.' == pcPath[uSegStart + 1u]))
      {
        return DM_TRUE;
      }
      uSegStart = uI + 1u;
    }
  }
  return DM_FALSE;
}

int bf_biz_tool_check_workspace_path(dm_in const char *pcWorkDir, dm_in const char *pcTargetPath,
                                     dm_out char *pcResolvedOut, dm_in size_t uCap)
{
  char acRootReal[BF_TOOL_PATH_CAP];
  char acTargetNorm[BF_TOOL_PATH_CAP];
  char acJoined[BF_TOOL_PATH_CAP];
  char acCandReal[BF_TOOL_PATH_CAP];
  bool_t bTargetAbs = DM_FALSE;

  if ((NULL == pcWorkDir) || ('\0' == pcWorkDir[0]) || (NULL == pcTargetPath) ||
      ('\0' == pcTargetPath[0]))
  {
    return BF_TOOL_E_PATH_ESCAPE;
  }
  if ((strlen(pcTargetPath) >= sizeof(acTargetNorm)) ||
      (DM_TRUE == bf__tool_has_escape_syntax(pcTargetPath)))
  {
    return BF_TOOL_E_PATH_ESCAPE;
  }
  if ((DM_FALSE == bf__tool_path_is_dir(pcWorkDir)) ||
      (DM_FALSE == bf__tool_realpath_sync(pcWorkDir, acRootReal, sizeof(acRootReal))))
  {
    return BF_TOOL_E_PATH_ESCAPE;
  }

  bf_str_copy(acTargetNorm, sizeof(acTargetNorm), pcTargetPath);
  bf__tool_norm_slashes_inplace(acTargetNorm);
  bTargetAbs = bf__tool_is_abs_path(acTargetNorm);
  if (DM_TRUE == bTargetAbs)
  {
    bf_str_copy(acJoined, sizeof(acJoined), acTargetNorm);
  }
  else
  {
    size_t uRootLen = strlen(acRootReal);
    const char *pcFmt = ((uRootLen > 0u) && ('/' == acRootReal[uRootLen - 1u])) ? "%s%s" : "%s/%s";
    int iN = snprintf(acJoined, sizeof(acJoined), pcFmt, acRootReal, acTargetNorm);
    if ((iN <= 0) || ((size_t)iN >= sizeof(acJoined)))
    {
      return BF_TOOL_E_PATH_ESCAPE;
    }
  }

  if (DM_FALSE == bf__tool_realpath_sync(acJoined, acCandReal, sizeof(acCandReal)))
  {
    /* 若目标本身存在（如悬空符号链接/重解析点导致 realpath 失败），严禁回退父目录放行！ */
    if (DM_TRUE == bf__tool_entry_exists_or_symlink(acJoined))
    {
      return BF_TOOL_E_PATH_ESCAPE;
    }

    /* 若目标文件尚未落盘，解析其父目录 realpath 后再拼接干净文件名 */
    const char *pcSlash = strrchr(acJoined, '/');
    char acParent[BF_TOOL_PATH_CAP];
    char acParentReal[BF_TOOL_PATH_CAP];
    size_t uParLen = 0u;
    size_t uParRealLen = 0u;
    const char *pcParFmt = NULL;
    int iN = 0;

    if ((NULL == pcSlash) || ('\0' == pcSlash[1]))
    {
      return BF_TOOL_E_PATH_ESCAPE;
    }
    uParLen = (size_t)(pcSlash - acJoined);
    if (0u == uParLen)
    {
      bf_str_copy(acParent, sizeof(acParent), "/");
    }
    else if ((2u == uParLen) && (':' == acJoined[1]))
    {
      acParent[0] = acJoined[0];
      acParent[1] = ':';
      acParent[2] = '/';
      acParent[3] = '\0';
    }
    else
    {
      if (uParLen >= sizeof(acParent))
      {
        return BF_TOOL_E_PATH_ESCAPE;
      }
      memcpy(acParent, acJoined, uParLen);
      acParent[uParLen] = '\0';
    }
    if (DM_FALSE == bf__tool_realpath_sync(acParent, acParentReal, sizeof(acParentReal)))
    {
      return BF_TOOL_E_PATH_ESCAPE;
    }
    uParRealLen = strlen(acParentReal);
    pcParFmt = ((uParRealLen > 0u) && ('/' == acParentReal[uParRealLen - 1u])) ? "%s%s" : "%s/%s";
    iN = snprintf(acCandReal, sizeof(acCandReal), pcParFmt, acParentReal, pcSlash + 1);
    if ((iN <= 0) || ((size_t)iN >= sizeof(acCandReal)))
    {
      return BF_TOOL_E_PATH_ESCAPE;
    }
  }

  if (DM_FALSE == bf__tool_is_under_dir(acRootReal, acCandReal))
  {
    return BF_TOOL_E_PATH_ESCAPE;
  }
  if ((NULL != pcResolvedOut) && (uCap > 0u))
  {
    bf_str_copy(pcResolvedOut, uCap, acCandReal);
  }
  return DM_OK;
}

static bool_t bf__tool_managed_sub_dir(dm_in const char *pcSubRel, dm_out char *pcOut,
                                       dm_in size_t uCap)
{
  char acBaseDir[768];
  int iN = 0;

  if ((NULL == pcSubRel) || ('\0' == pcSubRel[0]) || (NULL == pcOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  memset(acBaseDir, 0, sizeof(acBaseDir));
  if ((DM_TRUE == g_stBizTool.bInited) && ('\0' != g_stBizTool.acDataDir[0]))
  {
    bf_str_copy(acBaseDir, sizeof(acBaseDir), g_stBizTool.acDataDir);
  }
  else
  {
    size_t uTmpLen = sizeof(acBaseDir);
    if ((0 != dm_os_tmpdir(acBaseDir, &uTmpLen)) || ('\0' == acBaseDir[0]))
    {
      bf_str_copy(acBaseDir, sizeof(acBaseDir), ".");
    }
  }
  bf__tool_norm_slashes_inplace(acBaseDir);
  iN = snprintf(pcOut, uCap, "%s/%s", acBaseDir, pcSubRel);
  if ((iN <= 0) || ((size_t)iN >= uCap))
  {
    pcOut[0] = '\0';
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf__tool_managed_attach_dir(dm_out char *pcOut, dm_in size_t uCap)
{
  return bf__tool_managed_sub_dir("attachments", pcOut, uCap);
}

bool_t bf_biz_tool_get_managed_attach_dir(dm_out char *pcOut, dm_in size_t uCap)
{
  return bf__tool_managed_attach_dir(pcOut, uCap);
}

/* 附件与预览统一路径边界校验：严格 realpath containment，仅放行工作区或托管附件/CAS 目录 */
int bf__tool_check_work_or_managed_attach_path(dm_in const char *pcWorkDir,
                                               dm_in const char *pcTargetPath,
                                               dm_out char *pcResolvedOut, dm_in size_t uCap)
{
  static const char *const s_apcManagedSubs[] = {"attachments", "files/attachments", "files/blobs"};
  char acSubDir[896];
  bool_t bTargetAbs = DM_FALSE;
  uint32 u32I = 0u;
  int iRc = BF_TOOL_E_PATH_ESCAPE;

  if ((NULL == pcTargetPath) || ('\0' == pcTargetPath[0]))
  {
    return BF_TOOL_E_PATH_ESCAPE;
  }
  if ((NULL != pcWorkDir) && ('\0' != pcWorkDir[0]))
  {
    iRc = bf_biz_tool_check_workspace_path(pcWorkDir, pcTargetPath, pcResolvedOut, uCap);
    if (DM_OK == iRc)
    {
      return DM_OK;
    }
  }
  bTargetAbs = bf__tool_is_abs_path(pcTargetPath);
  if (DM_FALSE == bTargetAbs)
  {
    return BF_TOOL_E_PATH_ESCAPE;
  }
  for (u32I = 0u; u32I < ARRAY_SIZE(s_apcManagedSubs); u32I++)
  {
    if (DM_TRUE == bf__tool_managed_sub_dir(s_apcManagedSubs[u32I], acSubDir, sizeof(acSubDir)))
    {
      iRc = bf_biz_tool_check_workspace_path(acSubDir, pcTargetPath, pcResolvedOut, uCap);
      if (DM_OK == iRc)
      {
        return DM_OK;
      }
    }
  }
  return BF_TOOL_E_PATH_ESCAPE;
}

/* ============================ 附件索引、策略与安全清理 ============================ */

int bf_biz_tool_attach_add_db(dm_in dm_db_st *pstDb, dm_in const char *pcWorkDir,
                              dm_in const bf_tool_attach_add_st *pstReq, dm_out int64 *pi64IdOut)
{
  char acReal[BF_TOOL_PATH_CAP];
  char acShaHex[DM_SHA256_HEX_SIZE];
  uint8 au8Digest[DM_SHA256_DIGEST_SIZE];
  dm_fs_st stFs;
  int64 i64Size = 0;
  int64 i64Now = bf_now_utc_ms();
  const char *pcMime = NULL;
  const char *pcMode = NULL;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstReq) || (pstReq->i64ProjID <= 0))
  {
    return DM_INVALID;
  }
  iRc = bf__tool_check_work_or_managed_attach_path(pcWorkDir, pstReq->pcFilePath, acReal,
                                                   sizeof(acReal));
  if (DM_OK != iRc)
  {
    return iRc;
  }

  memset(&stFs, 0, sizeof(stFs));
  if (0 != dm_fs_stat(NULL, &stFs, acReal, NULL))
  {
    dm_fs_req_cleanup(&stFs);
    return DM_NOT_FOUND;
  }
  if (0100000u != ((uint64)dm_fs_get_statbuf(&stFs)->st_mode & 0170000u))
  {
    dm_fs_req_cleanup(&stFs);
    return DM_INVALID;
  }
  i64Size = (int64)dm_fs_get_statbuf(&stFs)->st_size;
  dm_fs_req_cleanup(&stFs);

  memset(acShaHex, 0, sizeof(acShaHex));
  if (DM_OK == dm_sha256_file(acReal, au8Digest))
  {
    (void)dm_sha256_to_hex(au8Digest, acShaHex, sizeof(acShaHex));
  }

  pcMime = ((NULL != pstReq->pcMimeType) && ('\0' != pstReq->pcMimeType[0]))
               ? pstReq->pcMimeType
               : "application/octet-stream";
  pcMode = ((NULL != pstReq->pcStorageMode) && ('\0' != pstReq->pcStorageMode[0]))
               ? pstReq->pcStorageMode
               : "ref";

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO tool_attach_idx(proj_id, bot_id, conv_id, file_path, sha256, "
                   "mime_type, size_bytes, storage_mode, created_ms) "
                   "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstReq->i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 2, pstReq->i64BotID);
    (void)dm_db_bind_int64(pstStmt, 3, pstReq->i64ConvID);
    (void)dm_db_bind_text(pstStmt, 4, acReal, -1);
    (void)dm_db_bind_text(pstStmt, 5, acShaHex, -1);
    (void)dm_db_bind_text(pstStmt, 6, pcMime, -1);
    (void)dm_db_bind_int64(pstStmt, 7, i64Size);
    (void)dm_db_bind_text(pstStmt, 8, pcMode, -1);
    (void)dm_db_bind_int64(pstStmt, 9, i64Now);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == iRc)
  {
    int64 i64RowID = dm_db_last_rowid(pstDb);
    iRc = dm_db_commit(pstDb);
    if (DM_OK == iRc)
    {
      if (NULL != pi64IdOut)
      {
        *pi64IdOut = i64RowID;
      }
      if ('\0' != acShaHex[0])
      {
        (void)blob_index_ensure_local_file_db(pstDb, acReal, acShaHex, pcMime, "local", NULL, 0u);
      }
    }
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

int bf_biz_tool_attach_list_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                               dm_in int64 i64BotIDOpt, dm_out bf_tool_attach_item_st *pastOut,
                               dm_in uint32 u32Cap, dm_out uint32 *pu32Count)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64ProjID <= 0) || (NULL == pu32Count))
  {
    return DM_INVALID;
  }
  *pu32Count = 0u;

  if (i64BotIDOpt > 0)
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, proj_id, bot_id, conv_id, file_path, sha256, mime_type, "
                     "size_bytes, storage_mode, created_ms FROM tool_attach_idx "
                     "WHERE proj_id=?1 AND bot_id=?2 ORDER BY created_ms DESC, id DESC;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
      (void)dm_db_bind_int64(pstStmt, 2, i64BotIDOpt);
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, proj_id, bot_id, conv_id, file_path, sha256, mime_type, "
                     "size_bytes, storage_mode, created_ms FROM tool_attach_idx "
                     "WHERE proj_id=?1 ORDER BY created_ms DESC, id DESC;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
    }
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }

  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    if ((NULL != pastOut) && (u32Cnt < u32Cap))
    {
      bf_tool_attach_item_st *pstIt = &pastOut[u32Cnt];
      memset(pstIt, 0, sizeof(*pstIt));
      pstIt->i64ID = dm_db_col_int64(pstStmt, 0);
      pstIt->i64ProjID = dm_db_col_int64(pstStmt, 1);
      pstIt->i64BotID = dm_db_col_int64(pstStmt, 2);
      pstIt->i64ConvID = dm_db_col_int64(pstStmt, 3);
      bf_str_copy(pstIt->acFilePath, sizeof(pstIt->acFilePath), dm_db_col_text(pstStmt, 4));
      bf_str_copy(pstIt->acSha256, sizeof(pstIt->acSha256), dm_db_col_text(pstStmt, 5));
      bf_str_copy(pstIt->acMimeType, sizeof(pstIt->acMimeType), dm_db_col_text(pstStmt, 6));
      pstIt->i64SizeBytes = dm_db_col_int64(pstStmt, 7);
      bf_str_copy(pstIt->acStorageMode, sizeof(pstIt->acStorageMode), dm_db_col_text(pstStmt, 8));
      pstIt->i64CreatedMs = dm_db_col_int64(pstStmt, 9);
    }
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  *pu32Count = ((NULL != pastOut) && (u32Cnt > u32Cap)) ? u32Cap : u32Cnt;
  return DM_OK;
}

int bf_biz_tool_attach_dir_register_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                       dm_in const char *pcAttachDir)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64ProjID <= 0) || (NULL == pcAttachDir) || ('\0' == pcAttachDir[0]))
  {
    return DM_INVALID;
  }
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO tool_attach_dir(dir_path, proj_id, updated_ms) "
                   "VALUES(?1, ?2, ?3) "
                   "ON CONFLICT(dir_path) DO UPDATE SET proj_id=excluded.proj_id, "
                   "updated_ms=excluded.updated_ms;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pcAttachDir, -1);
    (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 3, i64Now);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

int bf_biz_tool_attach_policy_set_db(dm_in dm_db_st *pstDb, dm_in int32 i32RetentionDays,
                                     dm_out int64 *pi64UpdatedMsOut)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  if (NULL == pstDb)
  {
    return DM_INVALID;
  }
  if ((i32RetentionDays < BF_ATTACH_RETENTION_MIN) || (i32RetentionDays > BF_ATTACH_RETENTION_MAX))
  {
    return DM_RANGE;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO tool_attach_policy(id, retention_days, updated_ms) "
                   "VALUES(1, ?1, ?2) "
                   "ON CONFLICT(id) DO UPDATE SET retention_days=excluded.retention_days, "
                   "updated_ms=excluded.updated_ms;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int(pstStmt, 1, i32RetentionDays);
    (void)dm_db_bind_int64(pstStmt, 2, i64Now);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if (DM_TRUE == g_stBizTool.bInited)
  {
    dm_mutex_lock(&g_stBizTool.stLock);
    g_stBizTool.i32RetentionDays = i32RetentionDays;
    g_stBizTool.i64PolicyUpdatedMs = i64Now;
    dm_mutex_unlock(&g_stBizTool.stLock);
  }
  if (NULL != pi64UpdatedMsOut)
  {
    *pi64UpdatedMsOut = i64Now;
  }
  return DM_OK;
}

int bf_biz_tool_attach_policy_get_db(dm_in dm_db_st *pstDb, dm_out bf_tool_attach_policy_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  pstOut->i32RetentionDays = BF_ATTACH_RETENTION_DEFAULT;
  pstOut->i64UpdatedMs = 0;

  iRc = dm_db_prep(pstDb, "SELECT retention_days, updated_ms FROM tool_attach_policy WHERE id=1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    pstOut->i32RetentionDays = dm_db_col_int(pstStmt, 0);
    pstOut->i64UpdatedMs = dm_db_col_int64(pstStmt, 1);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static bool_t bf__tool_is_protected_filename(dm_in const char *pcName)
{
  if ((NULL == pcName) || ('\0' == pcName[0]))
  {
    return DM_TRUE;
  }
  if ((0 == strcmp(pcName, ".")) || (0 == strcmp(pcName, "..")) ||
      (0 == strcmp(pcName, ".gitignore")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static int bf__tool_attach_delete_idx_by_path_db(dm_in dm_db_st *pstDb, dm_in const char *pcPath)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb, "DELETE FROM tool_attach_idx WHERE file_path=?1;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pcPath, -1);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  return iRc;
}

static int bf__tool_attach_resolve_dir(dm_in const char *pcWorkDir, dm_out char *pcAttachReal,
                                       dm_in size_t uCap)
{
  char acRootReal[BF_TOOL_PATH_CAP];
  char acAttachRaw[BF_TOOL_PATH_CAP + 32u];
  int iRawN = 0;

  if ((NULL == pcWorkDir) || ('\0' == pcWorkDir[0]) ||
      (DM_FALSE == bf__tool_path_is_dir(pcWorkDir)) ||
      (DM_FALSE == bf__tool_realpath_sync(pcWorkDir, acRootReal, sizeof(acRootReal))))
  {
    return BF_TOOL_E_PATH_ESCAPE;
  }
  iRawN = snprintf(acAttachRaw, sizeof(acAttachRaw), "%s/.botflow/attachments", acRootReal);
  if ((iRawN <= 0) || ((size_t)iRawN >= sizeof(acAttachRaw)))
  {
    return BF_TOOL_E_PATH_ESCAPE;
  }
  if (DM_FALSE == bf__tool_realpath_sync(acAttachRaw, pcAttachReal, uCap))
  {
    bf_str_copy(pcAttachReal, uCap, acAttachRaw);
  }
  return DM_OK;
}

static bool_t bf__tool_attach_stat_eligible(dm_in const char *pcCheckedReal, dm_in int64 i64Now,
                                            dm_io int64 *pi64Size, dm_out bool_t *pbDiskGone)
{
  dm_fs_st stStat;
  int iStatRc = 0;
  bool_t bEligible = DM_FALSE;

  *pbDiskGone = DM_FALSE;
  memset(&stStat, 0, sizeof(stStat));
  iStatRc = dm_fs_stat(NULL, &stStat, pcCheckedReal, NULL);
  if (0 == iStatRc)
  {
    dm_stat_st *pstSb = dm_fs_get_statbuf(&stStat);
    if (0100000u == ((uint64)pstSb->st_mode & 0170000u))
    {
      int64 i64MtimeMs =
          (int64)pstSb->st_mtim.tv_sec * 1000LL + (int64)(pstSb->st_mtim.tv_nsec / 1000000L);
      if ((i64Now - i64MtimeMs) >= BF_ATTACH_GRACE_MS)
      {
        bEligible = DM_TRUE;
        *pi64Size = (int64)pstSb->st_size;
      }
    }
  }
  else if (DM_ENOENT == iStatRc)
  {
    bEligible = DM_TRUE;
    *pbDiskGone = DM_TRUE;
    *pi64Size = 0;
  }
  dm_fs_req_cleanup(&stStat);
  return bEligible;
}

static int bf__tool_attach_cleanup_by_ids_db(dm_in dm_db_st *pstDb, dm_in const char *pcWorkDir,
                                             dm_in const char *pcAttachReal,
                                             dm_in const bf_tool_cleanup_req_st *pstReq,
                                             dm_in int64 i64Now,
                                             dm_out bf_tool_cleanup_res_st *pstOut)
{
  uint32 u32I = 0u;
  bool_t bInTx = DM_FALSE;
  int iRc = DM_OK;

  if (pstReq->i64ProjID <= 0)
  {
    return DM_INVALID;
  }
  if (DM_FALSE == pstReq->bDryRun)
  {
    iRc = dm_db_begin(pstDb);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    bInTx = DM_TRUE;
  }

  for (u32I = 0u; u32I < pstReq->u32IdCount; u32I++)
  {
    dm_stmt_st *pstStmt = NULL;
    char acPath[BF_TOOL_PATH_CAP];
    char acCheckedReal[BF_TOOL_PATH_CAP];
    int64 i64Size = 0;
    bool_t bFound = DM_FALSE;
    bool_t bDiskGone = DM_FALSE;

    memset(acPath, 0, sizeof(acPath));
    memset(acCheckedReal, 0, sizeof(acCheckedReal));
    iRc = dm_db_prep(pstDb,
                     "SELECT file_path, size_bytes FROM tool_attach_idx "
                     "WHERE id=?1 AND proj_id=?2;",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      if (DM_TRUE == bInTx)
        dm_db_rollback(pstDb);
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, pstReq->pi64Ids[u32I]);
    (void)dm_db_bind_int64(pstStmt, 2, pstReq->i64ProjID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_str_copy(acPath, sizeof(acPath), dm_db_col_text(pstStmt, 0));
      i64Size = dm_db_col_int64(pstStmt, 1);
      bFound = DM_TRUE;
    }
    dm_db_finalize(pstStmt);

    if ((DM_FALSE == bFound) ||
        (DM_OK !=
         bf_biz_tool_check_workspace_path(pcWorkDir, acPath, acCheckedReal, sizeof(acCheckedReal))))
    {
      continue;
    }
    if ((DM_FALSE == bf__tool_is_under_dir(pcAttachReal, acCheckedReal)) ||
        (NULL != strstr(acCheckedReal, "/.gitignore")) ||
        (DM_FALSE == bf__tool_attach_stat_eligible(acCheckedReal, i64Now, &i64Size, &bDiskGone)))
    {
      continue;
    }
    if (DM_TRUE == pstReq->bDryRun)
    {
      pstOut->u32RemovedCount++;
      pstOut->u64FreedBytes += (i64Size > 0) ? (uint64)i64Size : 0u;
      continue;
    }
    if (DM_FALSE == bDiskGone)
    {
      dm_fs_st stUnl;
      int iUnlRc = 0;
      memset(&stUnl, 0, sizeof(stUnl));
      iUnlRc = dm_fs_unlink(NULL, &stUnl, acCheckedReal, NULL);
      dm_fs_req_cleanup(&stUnl);
      if ((0 == iUnlRc) || (DM_ENOENT == iUnlRc))
        bDiskGone = DM_TRUE;
    }
    if (DM_FALSE == bDiskGone)
    {
      continue;
    }
    iRc = dm_db_prep(pstDb, "DELETE FROM tool_attach_idx WHERE id=?1 AND proj_id=?2;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstReq->pi64Ids[u32I]);
      (void)dm_db_bind_int64(pstStmt, 2, pstReq->i64ProjID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
    pstOut->u32RemovedCount++;
    pstOut->u64FreedBytes += (i64Size > 0) ? (uint64)i64Size : 0u;
  }

  if (DM_TRUE == bInTx)
  {
    iRc = dm_db_commit(pstDb);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
  }
  return DM_OK;
}

static int bf__tool_attach_prune_dir_db(dm_in dm_db_st *pstDb, dm_in const char *pcAttachReal,
                                        dm_in const bf_tool_cleanup_req_st *pstReq,
                                        dm_in int64 i64Now, dm_in int64 i64CutoffMs,
                                        dm_out bf_tool_cleanup_res_st *pstOut)
{
  dm_fs_st stScan;
  dm_dirent_st stEnt;

  if (DM_FALSE == bf__tool_path_is_dir(pcAttachReal))
  {
    return DM_OK;
  }
  memset(&stScan, 0, sizeof(stScan));
  if (dm_fs_scandir(NULL, &stScan, pcAttachReal, 0, NULL) < 0)
  {
    dm_fs_req_cleanup(&stScan);
    return DM_OK;
  }

  while (DM_EOF != dm_fs_scandir_next(&stScan, &stEnt))
  {
    char acFile[BF_TOOL_PATH_CAP + 260u];
    char acFileReal[BF_TOOL_PATH_CAP];
    dm_fs_st stStat;
    int64 i64MtimeMs = 0;
    uint64 u64Size = 0u;
    int iFileN = 0;

    if (DM_TRUE == bf__tool_is_protected_filename(stEnt.name))
      continue;
    iFileN = snprintf(acFile, sizeof(acFile), "%s/%s", pcAttachReal, stEnt.name);
    if ((iFileN <= 0) || ((size_t)iFileN >= sizeof(acFile)))
      continue;
    if ((DM_FALSE == bf__tool_realpath_sync(acFile, acFileReal, sizeof(acFileReal))) ||
        (DM_FALSE == bf__tool_is_under_dir(pcAttachReal, acFileReal)))
      continue;

    memset(&stStat, 0, sizeof(stStat));
    if (0 != dm_fs_stat(NULL, &stStat, acFileReal, NULL))
    {
      dm_fs_req_cleanup(&stStat);
      continue;
    }
    if (0100000u != ((uint64)dm_fs_get_statbuf(&stStat)->st_mode & 0170000u))
    {
      dm_fs_req_cleanup(&stStat);
      continue;
    }
    i64MtimeMs = (int64)dm_fs_get_statbuf(&stStat)->st_mtim.tv_sec * 1000LL +
                 (int64)(dm_fs_get_statbuf(&stStat)->st_mtim.tv_nsec / 1000000L);
    u64Size = (uint64)dm_fs_get_statbuf(&stStat)->st_size;
    dm_fs_req_cleanup(&stStat);

    if (((i64Now - i64MtimeMs) < BF_ATTACH_GRACE_MS) ||
        ((DM_FALSE == pstReq->bClearAll) && (i64MtimeMs > i64CutoffMs)))
    {
      continue;
    }

    pstOut->u32RemovedCount++;
    pstOut->u64FreedBytes += u64Size;
    if (DM_FALSE == pstReq->bDryRun)
    {
      dm_fs_st stUnl;
      memset(&stUnl, 0, sizeof(stUnl));
      (void)dm_fs_unlink(NULL, &stUnl, acFileReal, NULL);
      dm_fs_req_cleanup(&stUnl);
      (void)bf__tool_attach_delete_idx_by_path_db(pstDb, acFileReal);
    }
  }
  dm_fs_req_cleanup(&stScan);
  return DM_OK;
}

int bf_biz_tool_attach_cleanup_db(dm_in dm_db_st *pstDb, dm_in const char *pcWorkDir,
                                  dm_in const bf_tool_cleanup_req_st *pstReq,
                                  dm_out bf_tool_cleanup_res_st *pstOut)
{
  char acAttachReal[BF_TOOL_PATH_CAP];
  int64 i64Now = 0;
  int64 i64CutoffMs = 0;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstReq) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  if ((pstReq->u32IdCount > BF_ATTACH_CLEANUP_IDS_MAX) ||
      (pstReq->i32Days < BF_ATTACH_RETENTION_MIN) || (pstReq->i32Days > BF_ATTACH_RETENTION_MAX))
  {
    return DM_RANGE;
  }
  iRc = bf__tool_attach_resolve_dir(pcWorkDir, acAttachReal, sizeof(acAttachReal));
  if (DM_OK != iRc)
  {
    return iRc;
  }

  i64Now = (pstReq->i64NowMs > 0) ? pstReq->i64NowMs : bf_now_utc_ms();
  i64CutoffMs = i64Now - ((int64)pstReq->i32Days * 86400000LL);

  if ((pstReq->u32IdCount > 0u) && (NULL != pstReq->pi64Ids))
  {
    return bf__tool_attach_cleanup_by_ids_db(pstDb, pcWorkDir, acAttachReal, pstReq, i64Now,
                                             pstOut);
  }
  return bf__tool_attach_prune_dir_db(pstDb, acAttachReal, pstReq, i64Now, i64CutoffMs, pstOut);
}

int bf_biz_tool_attach_get_by_id_db(dm_in dm_db_st *pstDb, dm_in int64 i64AttachID,
                                    dm_out bf_tool_attach_item_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64AttachID <= 0) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  iRc = dm_db_prep(pstDb,
                   "SELECT id, proj_id, bot_id, conv_id, file_path, sha256, mime_type, "
                   "size_bytes, storage_mode, created_ms FROM tool_attach_idx WHERE id=?1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64AttachID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    pstOut->i64ID = dm_db_col_int64(pstStmt, 0);
    pstOut->i64ProjID = dm_db_col_int64(pstStmt, 1);
    pstOut->i64BotID = dm_db_col_int64(pstStmt, 2);
    pstOut->i64ConvID = dm_db_col_int64(pstStmt, 3);
    bf_str_copy(pstOut->acFilePath, sizeof(pstOut->acFilePath), dm_db_col_text(pstStmt, 4));
    bf_str_copy(pstOut->acSha256, sizeof(pstOut->acSha256), dm_db_col_text(pstStmt, 5));
    bf_str_copy(pstOut->acMimeType, sizeof(pstOut->acMimeType), dm_db_col_text(pstStmt, 6));
    pstOut->i64SizeBytes = dm_db_col_int64(pstStmt, 7);
    bf_str_copy(pstOut->acStorageMode, sizeof(pstOut->acStorageMode), dm_db_col_text(pstStmt, 8));
    pstOut->i64CreatedMs = dm_db_col_int64(pstStmt, 9);
    dm_db_finalize(pstStmt);
    return DM_OK;
  }
  dm_db_finalize(pstStmt);
  return DM_NOT_FOUND;
}

int bf_biz_tool_attach_find_sha_by_path_db(dm_in dm_db_st *pstDb, dm_in const char *pcFilePath,
                                           dm_out char *pcShaOut, dm_in size_t uShaCap)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL != pcShaOut) && (uShaCap > 0u))
  {
    pcShaOut[0] = '\0';
  }
  if ((NULL == pstDb) || (NULL == pcFilePath) || ('\0' == pcFilePath[0]) || (NULL == pcShaOut) ||
      (uShaCap < 65u))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT sha256 FROM tool_attach_idx "
                   "WHERE file_path=?1 AND sha256 != '' ORDER BY id DESC LIMIT 1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcFilePath, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    bf_str_copy(pcShaOut, uShaCap, dm_db_col_text(pstStmt, 0));
    dm_db_finalize(pstStmt);
    return ('\0' != pcShaOut[0]) ? DM_OK : DM_NOT_FOUND;
  }
  dm_db_finalize(pstStmt);
  return DM_NOT_FOUND;
}

/* ======================== B4 异步 DB 统一作业提交（Option A L3 剥离） ======================== */

typedef struct bf__tool_db_async_ctx
{
  bf_tool_db_job_st *pstJob;
  bf_tool_db_done_cb pfDone;
  void *pvUser;
} bf__tool_db_async_ctx_st;

static int bf__tool_db_exec_browser_or_cua(dm_in dm_db_st *pstDb, dm_io bf_tool_db_job_st *pstJ)
{
  if (BF_TOOL_DB_OP_BROWSER_ACL_SET == pstJ->eOp)
  {
    if (pstJ->i64ID > 0)
    {
      pstJ->iRc = bf_biz_tool_browser_acl_update_db(pstDb, pstJ->i64ID, pstJ->i64ProjID,
                                                    pstJ->acStr1, pstJ->acStr2, pstJ->bFlag1);
      pstJ->i64OutID = pstJ->i64ID;
    }
    else
    {
      pstJ->iRc = bf_biz_tool_browser_acl_set_db(pstDb, pstJ->i64ProjID, pstJ->acStr1, pstJ->acStr2,
                                                 pstJ->bFlag1, &pstJ->i64OutID);
    }
    if (DM_OK == pstJ->iRc)
    {
      (void)bf_biz_tool_browser_acl_list_db(pstDb, pstJ->i64ProjID, pstJ->astAclOut,
                                            BF_BROWSER_ACL_MAX, &pstJ->u32CountOut);
    }
    return pstJ->iRc;
  }
  if (BF_TOOL_DB_OP_BROWSER_ACL_DELETE == pstJ->eOp)
  {
    pstJ->iRc = bf_biz_tool_browser_acl_delete_db(pstDb, pstJ->i64ID, pstJ->i64ProjID);
    pstJ->i64OutID = pstJ->i64ID;
    if (DM_OK == pstJ->iRc)
    {
      (void)bf_biz_tool_browser_acl_list_db(pstDb, pstJ->i64ProjID, pstJ->astAclOut,
                                            BF_BROWSER_ACL_MAX, &pstJ->u32CountOut);
    }
    return pstJ->iRc;
  }
  if (BF_TOOL_DB_OP_BROWSER_ACL_LIST == pstJ->eOp)
  {
    pstJ->iRc = bf_biz_tool_browser_acl_list_db(pstDb, pstJ->i64ProjID, pstJ->astAclOut,
                                                BF_BROWSER_ACL_MAX, &pstJ->u32CountOut);
    return pstJ->iRc;
  }
  if (BF_TOOL_DB_OP_CU_ACTION == pstJ->eOp)
  {
    bf_tool_cua_action_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = pstJ->i64ProjID;
    stReq.i64BotID = pstJ->i64BotID;
    stReq.i64TurnID = pstJ->i64TurnID;
    stReq.pcAction = pstJ->acStr1;
    stReq.pcTargetDesc = pstJ->acStr2;
    stReq.pcChannelKind = ('\0' != pstJ->acStr3[0]) ? pstJ->acStr3 : "local";
    stReq.i32X = pstJ->i32Int1;
    stReq.i32Y = pstJ->i32Int2;
    stReq.i64HumanIdleMs = -1;
    pstJ->iRc = bf_biz_tool_cua_action_db(pstDb, &stReq, &pstJ->i64OutID);
    return pstJ->iRc;
  }
  pstJ->iRc = bf_biz_tool_cua_audit_list_db(pstDb, pstJ->i64ProjID, pstJ->u32Limit,
                                            pstJ->pastAudOut, pstJ->u32AudCap, &pstJ->u32CountOut);
  return pstJ->iRc;
}

static int bf__tool_db_exec_git_or_attach(dm_in dm_db_st *pstDb, dm_io bf_tool_db_job_st *pstJ)
{
  switch (pstJ->eOp)
  {
  case BF_TOOL_DB_OP_GIT_REVIEW_ADD:
  {
    bf_tool_review_add_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = pstJ->i64ProjID;
    stReq.pcFilePath = pstJ->acStr1;
    stReq.i32LineNo = pstJ->i32Int1;
    stReq.pcBody = pstJ->acStr2;
    pstJ->iRc = bf_biz_tool_git_review_add_db(pstDb, &stReq, &pstJ->i64OutID);
    break;
  }
  case BF_TOOL_DB_OP_GIT_REVIEW_LIST:
    pstJ->iRc = bf_biz_tool_git_review_list_db(pstDb, pstJ->i64ProjID,
                                               ('\0' != pstJ->acStr1[0]) ? pstJ->acStr1 : NULL,
                                               pstJ->astRevOut, 64u, &pstJ->u32CountOut);
    break;
  case BF_TOOL_DB_OP_GIT_REVIEW_RESOLVE:
    pstJ->iRc = bf_biz_tool_git_review_resolve_db(pstDb, pstJ->i64ID, pstJ->acStr1);
    break;
  case BF_TOOL_DB_OP_FILE_ATTACH_ADD:
  {
    bf_tool_attach_add_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = pstJ->i64ProjID;
    stReq.i64BotID = pstJ->i64BotID;
    stReq.i64ConvID = pstJ->i64ConvID;
    stReq.pcFilePath = pstJ->acStr2;
    stReq.pcMimeType = ('\0' != pstJ->acStr3[0]) ? pstJ->acStr3 : "application/octet-stream";
    stReq.pcStorageMode = ('\0' != pstJ->acStr4[0]) ? pstJ->acStr4 : "ref";
    pstJ->iRc = bf_biz_tool_attach_add_db(pstDb, pstJ->acStr1, &stReq, &pstJ->i64OutID);
    break;
  }
  case BF_TOOL_DB_OP_FILE_ATTACH_LIST:
    pstJ->iRc = bf_biz_tool_attach_list_db(pstDb, pstJ->i64ProjID, pstJ->i64BotID, pstJ->astAttOut,
                                           64u, &pstJ->u32CountOut);
    break;
  case BF_TOOL_DB_OP_ATTACH_POLICY_SET:
    pstJ->iRc =
        bf_biz_tool_attach_policy_set_db(pstDb, pstJ->i32Int1, &pstJ->stPolOut.i64UpdatedMs);
    pstJ->stPolOut.i32RetentionDays = pstJ->i32Int1;
    break;
  case BF_TOOL_DB_OP_ATTACH_POLICY_GET:
    pstJ->iRc = bf_biz_tool_attach_policy_get_db(pstDb, &pstJ->stPolOut);
    break;
  case BF_TOOL_DB_OP_ATTACH_CLEANUP:
  {
    bf_tool_cleanup_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = pstJ->i64ProjID;
    stReq.pi64Ids = (pstJ->u32IdCount > 0u) ? pstJ->pi64Ids : NULL;
    stReq.u32IdCount = pstJ->u32IdCount;
    stReq.bClearAll = pstJ->bFlag1;
    stReq.bDryRun = pstJ->bFlag2;
    stReq.i32Days = pstJ->i32Int1;
    pstJ->iRc = bf_biz_tool_attach_cleanup_db(pstDb, pstJ->acStr1, &stReq, &pstJ->stCleanOut);
    break;
  }
  default:
    pstJ->iRc = DM_NOT_FOUND;
    break;
  }
  return pstJ->iRc;
}

static int bf__tool_db_async_work(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__tool_db_async_ctx_st *pstC = (bf__tool_db_async_ctx_st *)pvUser;
  if ((NULL == pstDb) || (NULL == pstC) || (NULL == pstC->pstJob))
  {
    return DM_INVALID;
  }
  if ((pstC->pstJob->eOp >= BF_TOOL_DB_OP_BROWSER_ACL_SET) &&
      (pstC->pstJob->eOp <= BF_TOOL_DB_OP_CU_AUDIT_LIST))
  {
    return bf__tool_db_exec_browser_or_cua(pstDb, pstC->pstJob);
  }
  return bf__tool_db_exec_git_or_attach(pstDb, pstC->pstJob);
}

static void bf__tool_db_async_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__tool_db_async_ctx_st *pstC = (bf__tool_db_async_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if (NULL != pstC->pfDone)
  {
    pstC->pfDone(iRc, pstC->pstJob, pstC->pvUser);
  }
  dm_free_tag(pstC);
}

int bf_biz_tool_run_db_async(dm_io bf_tool_db_job_st *pstJob, dm_in bf_tool_db_done_cb pfDone,
                             dm_io void *pvUser)
{
  bf__tool_db_async_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if ((NULL == pstJob) || (NULL == pfDone))
  {
    return DM_INVALID;
  }
  pstC = (bf__tool_db_async_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    return DM_ALLOC;
  }
  pstC->pstJob = pstJob;
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  iRc = dm_db_submit(bf__tool_db_async_work, bf__tool_db_async_done, pstC);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
  }
  return iRc;
}
