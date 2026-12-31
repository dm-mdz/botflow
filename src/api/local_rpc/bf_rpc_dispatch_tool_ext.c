/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_tool_ext.c
 * @brief   L4 Local RPC M5 Git 4 个真接线 RPC（P0-11）与附件预览令牌扩展（P0-12）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.toolext"

#include "bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_dfx_log.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/sync/bf_svc_sync.h"

#include <ctype.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================== */
/* P0-11: Git status / diff / log / stage_hunk 异步真接线                     */
/* ========================================================================== */

typedef struct bf__git_rpc_ctx
{
  uint32 u32Role;
  uint32 u32LinkID;
  int64 i64ProjID;
  char acReqDir[512];
  char acRelPath[512];
  char acFilePath[512];
  bool_t bStageFile;
  bool_t bCached;
  uint32 u32Limit;
  char *pcPatch;
  size_t uPatchLen;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__git_rpc_ctx_st;

static void bf__git_rpc_ctx_free(dm_io bf__git_rpc_ctx_st *pstC)
{
  if (NULL == pstC)
    return;
  if (NULL != pstC->pcPatch)
    dm_free_tag(pstC->pcPatch);
  dm_free_tag(pstC);
}

static void bf__on_git_status_done(dm_in int iRc, dm_in const bf_tool_git_status_st *pstSt,
                                   dm_io void *pvUser)
{
  bf__git_rpc_ctx_st *pstC = (bf__git_rpc_ctx_st *)pvUser;
  bf_jbuf_st stB;
  bf_jbuf_st stOut;
  uint32 u32I = 0u;

  if (NULL == pstC)
    return;
  if ((DM_OK != iRc) || (NULL == pstSt))
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    bf__git_rpc_ctx_free(pstC);
    return;
  }

  bf__jbuf_init(&stOut, 256u);
  for (u32I = 0u; u32I < pstSt->u32FileCount; u32I++)
  {
    const bf_tool_git_status_entry_st *pstE = &pstSt->pastFiles[u32I];
    char acLine[640];
    int iN = snprintf(acLine, sizeof(acLine), "%-2.2s %s\n", pstE->acXY, pstE->acPath);
    if ((iN > 0) && ((size_t)iN < sizeof(acLine)))
    {
      bf__jbuf_append_n(&stOut, acLine, (size_t)iN);
    }
  }

  bf__jbuf_init(&stB, 512u + stOut.uLen);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "is_repo", pstSt->bIsRepo);
  bf__jbuf_kv_str(&stB, DM_TRUE, "output", (NULL != stOut.pcBuf) ? stOut.pcBuf : "");
  bf__jbuf_append(&stB, ",\"files\":[");
  for (u32I = 0u; u32I < pstSt->u32FileCount; u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append_n(&stB, ",", 1u);
    bf__jbuf_append_jstr(&stB, pstSt->pastFiles[u32I].acPath);
  }
  bf__jbuf_append(&stB, "]}");
  bf__jbuf_fini(&stOut);
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  bf__git_rpc_ctx_free(pstC);
}

static void bf__on_git_diff_done(dm_in int iRc, dm_in const char *pcDiff, dm_in size_t uDiffLen,
                                 dm_io void *pvUser)
{
  bf__git_rpc_ctx_st *pstC = (bf__git_rpc_ctx_st *)pvUser;
  bf_jbuf_st stB;
  const char *pcText = ((NULL != pcDiff) && (uDiffLen > 0u)) ? pcDiff : "";

  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    bf__git_rpc_ctx_free(pstC);
    return;
  }
  bf__jbuf_init(&stB, (uDiffLen * 2u) + 128u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "output", pcText);
  bf__jbuf_kv_str(&stB, DM_TRUE, "diff", pcText);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  bf__git_rpc_ctx_free(pstC);
}

static void bf__on_git_log_done(dm_in int iRc, dm_in const bf_tool_git_commit_st *pastCommits,
                                dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf__git_rpc_ctx_st *pstC = (bf__git_rpc_ctx_st *)pvUser;
  bf_jbuf_st stB;
  bf_jbuf_st stOut;
  uint32 u32I = 0u;

  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    bf__git_rpc_ctx_free(pstC);
    return;
  }

  bf__jbuf_init(&stOut, 256u);
  for (u32I = 0u; (u32I < u32Count) && (NULL != pastCommits); u32I++)
  {
    char acLine[512];
    int iN = snprintf(acLine, sizeof(acLine), "%s %s (%s)\n", pastCommits[u32I].acShortHash,
                      pastCommits[u32I].acSubject, pastCommits[u32I].acAuthor);
    if ((iN > 0) && ((size_t)iN < sizeof(acLine)))
    {
      bf__jbuf_append_n(&stOut, acLine, (size_t)iN);
    }
  }

  bf__jbuf_init(&stB, 512u + stOut.uLen);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "output", (NULL != stOut.pcBuf) ? stOut.pcBuf : "");
  bf__jbuf_append(&stB, ",\"items\":[");
  for (u32I = 0u; (u32I < u32Count) && (NULL != pastCommits); u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append_n(&stB, ",", 1u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "sha", pastCommits[u32I].acShortHash);
    bf__jbuf_kv_str(&stB, DM_TRUE, "hash", pastCommits[u32I].acShortHash);
    bf__jbuf_kv_str(&stB, DM_TRUE, "author", pastCommits[u32I].acAuthor);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "date_ms", pastCommits[u32I].i64DateMs);
    bf__jbuf_kv_str(&stB, DM_TRUE, "subject", pastCommits[u32I].acSubject);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]}");
  bf__jbuf_fini(&stOut);
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  bf__git_rpc_ctx_free(pstC);
}

static void bf__on_git_stage_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__git_rpc_ctx_st *pstC = (bf__git_rpc_ctx_st *)pvUser;
  if (NULL == pstC)
    return;
  if (DM_OK == iRc)
    bf__rpc_emit_ok(pstC->pfDone, pstC->pvUser);
  else
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
  bf__git_rpc_ctx_free(pstC);
}

static int bf__git_rpc_dispatch_with_dir(dm_io bf__git_rpc_ctx_st *pstC, dm_in const char *pcDir)
{
  int iRc = DM_OK;
  if ((NULL == pcDir) || ('\0' == pcDir[0]))
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, DM_INVALID,
                     "repo_dir/work_dir or proj_id required");
    bf__git_rpc_ctx_free(pstC);
    return DM_INVALID;
  }
  switch (pstC->u32LinkID)
  {
  case BF_RPC_TOOL_GIT_STATUS:
    iRc = bf_biz_tool_git_status_async(pcDir, bf__on_git_status_done, pstC);
    break;
  case BF_RPC_TOOL_GIT_DIFF:
    iRc =
        bf_biz_tool_git_diff_ex_async(pcDir, ('\0' != pstC->acRelPath[0]) ? pstC->acRelPath : NULL,
                                      pstC->bCached, bf__on_git_diff_done, pstC);
    break;
  case BF_RPC_TOOL_GIT_LOG:
    iRc = bf_biz_tool_git_log_async(pcDir, pstC->u32Limit, bf__on_git_log_done, pstC);
    break;
  case BF_RPC_TOOL_GIT_STAGE_HUNK:
    if (DM_TRUE == pstC->bStageFile)
      iRc = bf_biz_tool_git_stage_file_async(pcDir, pstC->acFilePath, bf__on_git_stage_done, pstC);
    else
      iRc = bf_biz_tool_git_stage_hunk_async(pcDir, pstC->pcPatch, pstC->uPatchLen,
                                             bf__on_git_stage_done, pstC);
    break;
  default:
    iRc = DM_INVALID;
    break;
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    bf__git_rpc_ctx_free(pstC);
    return iRc;
  }
  return DM_OK;
}

static void bf__git_norm_slashes_inplace(dm_io char *pcOut)
{
  size_t uLen = 0u;
  size_t uR = 0u;
  size_t uW = 0u;

  if ((NULL == pcOut) || ('\0' == pcOut[0]))
    return;
  for (uR = 0u; '\0' != pcOut[uR]; uR++)
    if ('\\' == pcOut[uR])
      pcOut[uR] = '/';
  uLen = uR;
  uR = 0u;
  if ((uLen >= 3u) && ('/' == pcOut[0]) && ('/' == pcOut[1]) && ('/' != pcOut[2]))
  {
    uW = 2u;
    uR = 2u;
  }
  for (; uR < uLen; uR++)
  {
    if (('/' == pcOut[uR]) && (uW > 0u) && ('/' == pcOut[uW - 1u]))
      continue;
    pcOut[uW++] = pcOut[uR];
  }
  pcOut[uW] = '\0';
  uLen = uW;
  if ((uLen >= 2u) && (0 != isalpha((unsigned char)pcOut[0])) && (':' == pcOut[1]))
    pcOut[0] = (char)tolower((unsigned char)pcOut[0]);
  while ((uLen > 1u) && ('/' == pcOut[uLen - 1u]) && !((3u == uLen) && (':' == pcOut[1])) &&
         !((2u == uLen) && ('/' == pcOut[0])))
    pcOut[--uLen] = '\0';
}

static void bf__git_norm_dir(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap)
{
  dm_fs_st stReal;

  pcOut[0] = '\0';
  if ((NULL == pcIn) || (uCap < 2u))
    return;
  bf_str_copy(pcOut, uCap, pcIn);
  bf__git_norm_slashes_inplace(pcOut);
  if ('\0' == pcOut[0])
    return;
  memset(&stReal, 0, sizeof(stReal));
  if ((0 == dm_fs_realpath(NULL, &stReal, pcOut, NULL)) && (NULL != stReal.ptr))
  {
    bf_str_copy(pcOut, uCap, (const char *)stReal.ptr);
    bf__git_norm_slashes_inplace(pcOut);
  }
  dm_fs_req_cleanup(&stReal);
}

static bool_t bf__git_path_eq_norm(dm_in const char *pcA, dm_in const char *pcB)
{
  char acA[512];
  char acB[512];

  bf__git_norm_dir(pcA, acA, sizeof(acA));
  bf__git_norm_dir(pcB, acB, sizeof(acB));
  return (('\0' != acA[0]) && (0 == strcmp(acA, acB))) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__git_patch_mode_is_regular(dm_in const char *pcMode, dm_in size_t uModeLen)
{
  return ((6u == uModeLen) &&
          ((0 == memcmp(pcMode, "100644", 6u)) || (0 == memcmp(pcMode, "100755", 6u))))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf__git_patch_check_tok(dm_in const char *pcTok, dm_in size_t uTokLen,
                                      dm_in const char *pcStrip2, dm_in bool_t bAllowDevNull,
                                      dm_io uint32 *pu32ValidCnt)
{
  size_t uI = 0u;

  if (DM_TRUE == bAllowDevNull)
  {
    for (uI = 0u; uI < uTokLen; uI++)
    {
      if ('\t' == pcTok[uI])
      {
        uTokLen = uI;
        break;
      }
    }
  }
  if ((0u == uTokLen) || (' ' == pcTok[0]) || ('\t' == pcTok[0]))
    return DM_FALSE;
  if ((DM_TRUE == bAllowDevNull) && (9u == uTokLen) && (0 == memcmp(pcTok, "/dev/null", 9u)))
    return DM_TRUE;
  if ('"' == pcTok[0])
    return DM_FALSE;
  if (NULL != pcStrip2)
  {
    if ((uTokLen <= 2u) || (0 != memcmp(pcTok, pcStrip2, 2u)))
      return DM_FALSE;
    pcTok += 2u;
    uTokLen -= 2u;
  }
  if (DM_OK != bf_tool_git_validate_relpath_len(pcTok, uTokLen))
    return DM_FALSE;
  (*pu32ValidCnt)++;
  return DM_TRUE;
}

static bool_t bf__git_patch_check_diff_line(dm_in const char *pcRest, dm_in size_t uRestLen,
                                            dm_io uint32 *pu32ValidCnt)
{
  const char *pcSplit = NULL;
  size_t uI = 0u;

  for (uI = 0u; uI < uRestLen; uI++)
  {
    if ('"' == pcRest[uI])
      return DM_FALSE;
    if ((NULL == pcSplit) && ((uI + 3u) <= uRestLen) && (0 == memcmp(pcRest + uI, " b/", 3u)))
      pcSplit = pcRest + uI;
  }
  if (NULL == pcSplit)
    pcSplit = (const char *)memchr(pcRest, ' ', uRestLen);
  if ((NULL == pcSplit) || (pcSplit == pcRest) || ((size_t)(pcSplit - pcRest) + 1u >= uRestLen))
    return DM_FALSE;
  if (DM_FALSE ==
      bf__git_patch_check_tok(pcRest, (size_t)(pcSplit - pcRest), "a/", DM_FALSE, pu32ValidCnt))
    return DM_FALSE;
  return bf__git_patch_check_tok(pcSplit + 1u, uRestLen - (size_t)(pcSplit - pcRest) - 1u, "b/",
                                 DM_FALSE, pu32ValidCnt);
}

static bool_t bf__git_validate_patch_paths(dm_in const char *pcPatch, dm_in size_t uLen)
{
  size_t uPos = 0u;
  uint32 u32ValidCnt = 0u;

  if ((NULL == pcPatch) || (0u == uLen))
  {
    return DM_FALSE;
  }
  while (uPos < uLen)
  {
    size_t uLineEnd = uPos;
    size_t uLineLen = 0u;
    const char *pcLine = pcPatch + uPos;
    while ((uLineEnd < uLen) && ('\n' != pcPatch[uLineEnd]))
    {
      uLineEnd++;
    }
    uLineLen = uLineEnd - uPos;
    if ((uLineLen > 0u) && ('\r' == pcLine[uLineLen - 1u]))
    {
      uLineLen--;
    }
    uPos = (uLineEnd < uLen) ? (uLineEnd + 1u) : uLen;

    if ((uLineLen > 11u) && (0 == memcmp(pcLine, "diff --git ", 11u)))
    {
      if (DM_FALSE == bf__git_patch_check_diff_line(pcLine + 11u, uLineLen - 11u, &u32ValidCnt))
      {
        return DM_FALSE;
      }
    }
    else if ((uLineLen > 4u) && (0 == memcmp(pcLine, "--- ", 4u)))
    {
      if (DM_FALSE ==
          bf__git_patch_check_tok(pcLine + 4u, uLineLen - 4u, "a/", DM_TRUE, &u32ValidCnt))
      {
        return DM_FALSE;
      }
    }
    else if ((uLineLen > 4u) && (0 == memcmp(pcLine, "+++ ", 4u)))
    {
      if (DM_FALSE ==
          bf__git_patch_check_tok(pcLine + 4u, uLineLen - 4u, "b/", DM_TRUE, &u32ValidCnt))
      {
        return DM_FALSE;
      }
    }
    else if ((uLineLen > 12u) && (0 == memcmp(pcLine, "rename from ", 12u)))
    {
      if (DM_FALSE ==
          bf__git_patch_check_tok(pcLine + 12u, uLineLen - 12u, NULL, DM_FALSE, &u32ValidCnt))
      {
        return DM_FALSE;
      }
    }
    else if ((uLineLen > 10u) && (0 == memcmp(pcLine, "rename to ", 10u)))
    {
      if (DM_FALSE ==
          bf__git_patch_check_tok(pcLine + 10u, uLineLen - 10u, NULL, DM_FALSE, &u32ValidCnt))
        return DM_FALSE;
    }
    else if ((uLineLen > 10u) && (0 == memcmp(pcLine, "copy from ", 10u)))
    {
      if (DM_FALSE ==
          bf__git_patch_check_tok(pcLine + 10u, uLineLen - 10u, NULL, DM_FALSE, &u32ValidCnt))
        return DM_FALSE;
    }
    else if ((uLineLen > 8u) && (0 == memcmp(pcLine, "copy to ", 8u)))
    {
      if (DM_FALSE ==
          bf__git_patch_check_tok(pcLine + 8u, uLineLen - 8u, NULL, DM_FALSE, &u32ValidCnt))
        return DM_FALSE;
    }
    else if ((uLineLen >= 14u) && (0 == memcmp(pcLine, "new file mode ", 14u)))
    {
      if (DM_FALSE == bf__git_patch_mode_is_regular(pcLine + 14u, uLineLen - 14u))
        return DM_FALSE;
    }
    else if ((uLineLen >= 18u) && (0 == memcmp(pcLine, "deleted file mode ", 18u)))
    {
      if (DM_FALSE == bf__git_patch_mode_is_regular(pcLine + 18u, uLineLen - 18u))
        return DM_FALSE;
    }
    else if ((uLineLen >= 9u) && (0 == memcmp(pcLine, "new mode ", 9u)))
    {
      if (DM_FALSE == bf__git_patch_mode_is_regular(pcLine + 9u, uLineLen - 9u))
        return DM_FALSE;
    }
    else if ((uLineLen >= 9u) && (0 == memcmp(pcLine, "old mode ", 9u)))
    {
      if (DM_FALSE == bf__git_patch_mode_is_regular(pcLine + 9u, uLineLen - 9u))
        return DM_FALSE;
    }
    else if ((uLineLen >= 16u) && (0 == memcmp(pcLine, "GIT binary patch", 16u)))
      return DM_FALSE;
  }
  return (u32ValidCnt >= 1u) ? DM_TRUE : DM_FALSE;
}

static void bf__on_git_proj_resolved(dm_in int iRc, dm_in const bf_proj_st *pstProj,
                                     dm_io void *pvUser)
{
  bf__git_rpc_ctx_st *pstC = (bf__git_rpc_ctx_st *)pvUser;
  if (NULL == pstC)
    return;
  if ((DM_OK != iRc) || (NULL == pstProj) || ('\0' == pstProj->acLocalWorkDir[0]))
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, (DM_OK != iRc) ? iRc : DM_NOT_FOUND,
                     "project work_dir not found");
    bf__git_rpc_ctx_free(pstC);
    return;
  }
  if ((0u != (pstC->u32Role & DM_ROLE_MOBILE)) && ('\0' != pstC->acReqDir[0]) &&
      (DM_FALSE == bf__git_path_eq_norm(pstC->acReqDir, pstProj->acLocalWorkDir)))
  {
    bf__rpc_sec_deny_log("MOBILE_POLICY_DENY", DM_PERM, "rpc", pstC->u32Role, pstC->u32LinkID,
                         DM_CONN_ID_INVALID, "git_workdir_mismatch");
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, DM_PERM, "repo_dir does not match project dir");
    bf__git_rpc_ctx_free(pstC);
    return;
  }
  (void)bf__git_rpc_dispatch_with_dir(pstC, pstProj->acLocalWorkDir);
}

int bf__rpc_handle_tool_git(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                            dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                            dm_io void *pvUser)
{
  const char *pcRel = dm_json_str(pstRoot, "/rel_path", "");
  const char *pcDir = dm_json_str(pstRoot, "/repo_dir", "");
  int64 i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  bool_t bIsMobile = (0u != (u32Role & DM_ROLE_MOBILE)) ? DM_TRUE : DM_FALSE;
  bf__git_rpc_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if ((DM_TRUE == bIsMobile) && (i64ProjID <= 0))
  {
    bf__rpc_sec_deny_log("MOBILE_POLICY_DENY", DM_PERM, "rpc", u32Role, u32LinkID,
                         DM_CONN_ID_INVALID, "git_proj_id_required");
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "mobile git requires valid proj_id");
    return DM_PERM;
  }
  if (('\0' != pcRel[0]) && (DM_OK != bf_tool_git_validate_relpath(pcRel)))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid git relative path");
    return DM_INVALID;
  }
  if ('\0' == pcDir[0])
    pcDir = dm_json_str(pstRoot, "/work_dir", "");

  pstC = (bf__git_rpc_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstC->u32Role = u32Role;
  pstC->u32LinkID = u32LinkID;
  pstC->i64ProjID = i64ProjID;
  bf_str_copy(pstC->acReqDir, sizeof(pstC->acReqDir), pcDir);
  bf_str_copy(pstC->acRelPath, sizeof(pstC->acRelPath), pcRel);
  pstC->bCached = dm_json_bool(pstRoot, "/cached", DM_FALSE);
  pstC->u32Limit = (uint32)dm_json_u64(pstRoot, "/limit", 50u);
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;

  if (BF_RPC_TOOL_GIT_STAGE_HUNK == u32LinkID)
  {
    bool_t bStageFile = dm_json_bool(pstRoot, "/stage_file", DM_FALSE);
    if (DM_TRUE == bStageFile)
    {
      const char *pcFilePath = dm_json_str(pstRoot, "/file_path", "");
      if (('\0' == pcFilePath[0]) || (strlen(pcFilePath) >= sizeof(pstC->acFilePath)) ||
          (DM_OK != bf_tool_git_validate_relpath(pcFilePath)))
      {
        bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid file_path for stage_file");
        bf__git_rpc_ctx_free(pstC);
        return DM_INVALID;
      }
      pstC->bStageFile = DM_TRUE;
      bf_str_copy(pstC->acFilePath, sizeof(pstC->acFilePath), pcFilePath);
    }
    else
    {
      const char *pcPatch = dm_json_str(pstRoot, "/patch", "");
      if ('\0' == pcPatch[0])
        pcPatch = dm_json_str(pstRoot, "/hunk_patch", "");
      if ('\0' == pcPatch[0])
      {
        bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "patch required for stage_hunk");
        bf__git_rpc_ctx_free(pstC);
        return DM_INVALID;
      }
      pstC->uPatchLen = strlen(pcPatch);
      if ((DM_TRUE == bIsMobile) &&
          (DM_FALSE == bf__git_validate_patch_paths(pcPatch, pstC->uPatchLen)))
      {
        bf__rpc_sec_deny_log("MOBILE_POLICY_DENY", DM_PERM, "rpc", u32Role, u32LinkID,
                             DM_CONN_ID_INVALID, "git_patch_path_escape");
        bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "unsafe git patch target path rejected");
        bf__git_rpc_ctx_free(pstC);
        return DM_PERM;
      }
      pstC->pcPatch = (char *)dm_malloc_tag(pstC->uPatchLen + 1u, BF_RPC_MEM_TAG);
      if (NULL == pstC->pcPatch)
      {
        bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
        bf__git_rpc_ctx_free(pstC);
        return DM_ALLOC;
      }
      memcpy(pstC->pcPatch, pcPatch, pstC->uPatchLen + 1u);
    }
  }

  if ((DM_FALSE == bIsMobile) && ('\0' != pcDir[0]))
    return bf__git_rpc_dispatch_with_dir(pstC, pcDir);
  if (i64ProjID > 0)
  {
    iRc = bf_ws_proj_get(i64ProjID, NULL, g_stLocalRpc.acLocalDeviceID, bf__on_git_proj_resolved,
                         pstC);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      bf__git_rpc_ctx_free(pstC);
      return iRc;
    }
    return DM_OK;
  }

  bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "repo_dir or proj_id required");
  bf__git_rpc_ctx_free(pstC);
  return DM_INVALID;
}

/* ========================================================================== */
/* BF-711: tool.file.preview_token 服务端权威授权、外部盘/extra_dirs 与跨机暂存 */
/* ========================================================================== */

#define BF_PREV_AUTH_ROOTS_MAX 64u
#define BF_PREV_SCOPE_BOTS_MAX 32u

typedef struct bf__prev_tok_job
{
  uint32 u32Role;
  bool_t bStageBlob;
  int64 i64AttachID;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64TtlMs;
  uint32 u32MaxUses;
  int64 i64SizeBytes;
  char acFilePath[1024];
  char acSha256[65];
  char acTargetDev[64];
  char acBlobFallbackPath[1024];
  char acMimeHint[96];
  char acFileName[160];
  char acResolvedPath[1024];
  char acProjUid[BF_WS_UID_CAP];
  char acBotUid[BF_CHAT_UID_CAP];
  char acStageWorkDir[BF_WS_PATH_CAP];
  int64 ai64ScopeBots[BF_PREV_SCOPE_BOTS_MAX];
  char aacScopeBotUids[BF_PREV_SCOPE_BOTS_MAX][BF_CHAT_UID_CAP];
  uint32 u32ScopeBotCnt;
  char *pcRawReqJson;
  size_t uRawReqLen;
  bf_tool_attach_item_st stAttach;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__prev_tok_job_st;

static void bf__prev_tok_job_free(dm_io bf__prev_tok_job_st *pstJ)
{
  if (NULL == pstJ)
    return;
  if (NULL != pstJ->pcRawReqJson)
    dm_free_tag(pstJ->pcRawReqJson);
  dm_free_tag(pstJ);
}

static const char *bf__prev_path_basename(dm_in const char *pcPath)
{
  const char *pcS1 = NULL;
  const char *pcS2 = NULL;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return "";
  pcS1 = strrchr(pcPath, '/');
  pcS2 = strrchr(pcPath, '\\');
  if ((NULL != pcS2) && ((NULL == pcS1) || (pcS2 > pcS1)))
    pcS1 = pcS2;
  return (NULL != pcS1) ? (pcS1 + 1) : pcPath;
}

static int64 bf__prev_file_size(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  int64 i64Sz = 0;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return 0;
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL))
    i64Sz = (int64)dm_fs_get_statbuf(&stFs)->st_size;
  dm_fs_req_cleanup(&stFs);
  return i64Sz;
}

static void bf__prev_add_root(dm_io char aacRoots[BF_PREV_AUTH_ROOTS_MAX][BF_WS_PATH_CAP],
                              dm_io const char *apcPtrs[BF_PREV_AUTH_ROOTS_MAX],
                              dm_io uint32 *pu32Cnt, dm_in const char *pcDir)
{
  uint32 u32I = 0u;
  if ((NULL == pcDir) || ('\0' == pcDir[0]) || (*pu32Cnt >= BF_PREV_AUTH_ROOTS_MAX))
    return;
  for (u32I = 0u; u32I < *pu32Cnt; u32I++)
  {
    if (0 == strcmp(aacRoots[u32I], pcDir))
      return;
  }
  bf_str_copy(aacRoots[*pu32Cnt], BF_WS_PATH_CAP, pcDir);
  apcPtrs[*pu32Cnt] = aacRoots[*pu32Cnt];
  (*pu32Cnt)++;
}

static void bf__prev_collect_bot_roots(dm_in int64 i64BotID, dm_in const char *pcBotUid,
                                       dm_in const char *pcDevID,
                                       dm_io char aacRoots[BF_PREV_AUTH_ROOTS_MAX][BF_WS_PATH_CAP],
                                       dm_io const char *apcPtrs[BF_PREV_AUTH_ROOTS_MAX],
                                       dm_io uint32 *pu32Cnt)
{
  char acDir[BF_WS_PATH_CAP];
  char aacExtra[BF_WS_EXTRA_DIR_MAX][BF_WS_PATH_CAP];
  uint32 u32ExtraCnt = 0u;
  uint32 u32I = 0u;
  bool_t bEx = DM_FALSE;

  if ((NULL != pcBotUid) && ('\0' != pcBotUid[0]))
  {
    memset(acDir, 0, sizeof(acDir));
    if (DM_OK == bf_ws_resolve_bot_dir(pcBotUid, pcDevID, acDir, sizeof(acDir), &bEx))
      bf__prev_add_root(aacRoots, apcPtrs, pu32Cnt, acDir);
  }
  if (i64BotID > 0)
  {
    memset(aacExtra, 0, sizeof(aacExtra));
    if (DM_OK == bf_ws_list_extra_dirs(i64BotID, pcDevID, aacExtra, &u32ExtraCnt))
    {
      for (u32I = 0u; u32I < u32ExtraCnt; u32I++)
        bf__prev_add_root(aacRoots, apcPtrs, pu32Cnt, aacExtra[u32I]);
    }
  }
}

static void bf__emit_preview_token_ex(dm_in const bf_tool_preview_token_st *pstTok,
                                      dm_in const bf__prev_tok_job_st *pstJ,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_tool_media_meta_st stMeta;
  bf_jbuf_st stB;
  const char *pcNameOrPath = NULL;

  if (NULL != pstJ)
  {
    pcNameOrPath = ('\0' != pstJ->acFileName[0]) ? pstJ->acFileName : pstJ->acResolvedPath;
    bf_biz_tool_fill_media_meta(pcNameOrPath, pstJ->acMimeHint, pstTok->acToken,
                                g_stLocalRpc.acLocalDeviceID, pstJ->acTargetDev, DM_TRUE, &stMeta);
  }
  else
  {
    bf_biz_tool_fill_media_meta("", "", pstTok->acToken, g_stLocalRpc.acLocalDeviceID, NULL,
                                DM_TRUE, &stMeta);
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "mode", "file");
  bf__jbuf_kv_str(&stB, DM_TRUE, "token", pstTok->acToken);
  bf__jbuf_kv_str(&stB, DM_TRUE, "url", pstTok->acUrl);
  bf__jbuf_kv_str(&stB, DM_TRUE, "preview_url", stMeta.acPreviewUrl);
  bf__jbuf_kv_str(&stB, DM_TRUE, "thumb_url", stMeta.acThumbUrl);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "is_local", stMeta.bIsLocal);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "can_inline_preview", stMeta.bCanInlinePreview);
  bf__jbuf_kv_str(&stB, DM_TRUE, "mime_type", stMeta.acMimeType);
  bf__jbuf_kv_str(&stB, DM_TRUE, "file_ext", stMeta.acFileExt);
  bf__jbuf_kv_str(&stB, DM_TRUE, "source_device_id", stMeta.acSourceDeviceID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "ttl_ms", pstTok->i64TtlMs);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "max_uses", (uint64)pstTok->u32MaxUses);
  if (NULL != pstJ)
  {
    bf__jbuf_kv_str(&stB, DM_TRUE, "file_name", pstJ->acFileName);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "size_bytes", pstJ->i64SizeBytes);
    if ('\0' != pstJ->acSha256[0])
      bf__jbuf_kv_str(&stB, DM_TRUE, "sha256", pstJ->acSha256);
  }
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
}

static bool_t bf__prev_has_dotdot(dm_in const char *pcPath)
{
  const char *pcP = pcPath;
  while ((NULL != pcP) && ('\0' != *pcP))
  {
    const char *pcSeg = pcP;
    while (('\0' != *pcP) && ('/' != *pcP) && ('\\' != *pcP))
      pcP++;
    if ((2 == (pcP - pcSeg)) && ('.' == pcSeg[0]) && ('.' == pcSeg[1]))
      return DM_TRUE;
    if ('\0' != *pcP)
      pcP++;
  }
  return DM_FALSE;
}

static bool_t bf__prev_is_sha64(dm_in const char *pcSha)
{
  size_t uI = 0u;
  if (NULL == pcSha)
    return DM_FALSE;
  for (uI = 0u; uI < 64u; uI++)
    if (0 == isxdigit((unsigned char)pcSha[uI]))
      return DM_FALSE;
  return ('\0' == pcSha[64u]) ? DM_TRUE : DM_FALSE;
}

static const char *bf__prev_resolve_local_path(dm_in const char *pcPath, dm_in const char *pcSha,
                                               dm_out char *pcBuf, dm_in size_t uCap)
{
  bool_t bAbs = DM_FALSE;
  int iN = 0;

  if ((NULL == pcPath) || ('\0' == pcPath[0]) || ('\0' == g_stLocalRpc.acDataDir[0]))
    return pcPath;
  bAbs = (('/' == pcPath[0]) || ('\\' == pcPath[0]) ||
          ((0 != isalpha((unsigned char)pcPath[0])) && (':' == pcPath[1])))
             ? DM_TRUE
             : DM_FALSE;
  if (DM_TRUE == bAbs)
    return pcPath;
  if (DM_TRUE == bf__prev_has_dotdot(pcPath))
    return NULL;
  if (DM_TRUE == bf__prev_is_sha64(pcSha))
  {
    iN = snprintf(pcBuf, uCap, "%s/files/blobs/sha256/%.2s/%.2s/%s", g_stLocalRpc.acDataDir, pcSha,
                  pcSha + 2u, pcSha);
    if ((iN > 0) && ((size_t)iN < uCap))
    {
      dm_fs_st stFs;
      bool_t bReg = DM_FALSE;
      memset(&stFs, 0, sizeof(stFs));
      if ((0 == dm_fs_stat(NULL, &stFs, pcBuf, NULL)) &&
          (0100000u == ((uint64)dm_fs_get_statbuf(&stFs)->st_mode & 0170000u)))
        bReg = DM_TRUE;
      dm_fs_req_cleanup(&stFs);
      if (DM_TRUE == bReg)
        return pcBuf;
    }
  }
  iN = snprintf(pcBuf, uCap, "%s/%s", g_stLocalRpc.acDataDir, pcPath);
  return ((iN > 0) && ((size_t)iN < uCap)) ? pcBuf : NULL;
}

void bf__prev_mint_local_and_emit(dm_in int64 i64ProjID, dm_in const char *pcPath,
                                  dm_in const char *pcSha, dm_in const char *pcMime,
                                  dm_in const char *pcName, dm_in int64 i64Size,
                                  dm_in int64 i64TtlMs, dm_in uint32 u32MaxUses,
                                  dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_tool_preview_issue_opt_st stOpt = {0};
  bf_tool_preview_token_st stTok = {0};
  char acAbs[1024];
  const char *pcUsePath = NULL;
  bf_jbuf_st stB;
  int iRc = DM_OK;
  pcUsePath = bf__prev_resolve_local_path(pcPath, pcSha, acAbs, sizeof(acAbs));
  if ((NULL == pcUsePath) && (NULL != pcPath) && ('\0' != pcPath[0]))
  {
    if (NULL != pfDone)
      bf__rpc_emit_err(pfDone, pvUser, BF_TOOL_E_PATH_ESCAPE, "failed to mint local preview token");
    return;
  }
  stOpt.i64ProjID = i64ProjID;
  stOpt.pcFilePath = pcUsePath;
  stOpt.pcMimeHintOpt = pcMime;
  stOpt.pcFileNameOpt = pcName;
  stOpt.i64TtlMsOpt = i64TtlMs;
  stOpt.u32MaxUsesOpt = u32MaxUses;
  stOpt.i64NowMs = bf_now_utc_ms();
  iRc = bf_biz_tool_file_preview_token_issue_roots(&stOpt, &stTok, NULL, 0u);
  if (DM_OK != iRc)
  {
    if (NULL != pfDone)
      bf__rpc_emit_err(pfDone, pvUser, iRc, "failed to mint local preview token");
    return;
  }
  bf_tool_media_meta_st stMeta;
  bf_biz_tool_fill_media_meta(((NULL != pcName) && ('\0' != pcName[0])) ? pcName : pcUsePath,
                              pcMime, stTok.acToken, g_stLocalRpc.acLocalDeviceID, NULL, DM_TRUE,
                              &stMeta);
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "mode", "file");
  bf__jbuf_kv_str(&stB, DM_TRUE, "token", stTok.acToken);
  bf__jbuf_kv_str(&stB, DM_TRUE, "url", stTok.acUrl);
  bf__jbuf_kv_str(&stB, DM_TRUE, "preview_url", stMeta.acPreviewUrl);
  bf__jbuf_kv_str(&stB, DM_TRUE, "thumb_url", stMeta.acThumbUrl);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "is_local", stMeta.bIsLocal);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "can_inline_preview", stMeta.bCanInlinePreview);
  bf__jbuf_kv_str(&stB, DM_TRUE, "mime_type", stMeta.acMimeType);
  bf__jbuf_kv_str(&stB, DM_TRUE, "file_ext", stMeta.acFileExt);
  bf__jbuf_kv_str(&stB, DM_TRUE, "source_device_id", stMeta.acSourceDeviceID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "ttl_ms", stTok.i64TtlMs);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "max_uses", (uint64)stTok.u32MaxUses);
  bf__jbuf_kv_str(&stB, DM_TRUE, "file_name", (NULL != pcName) ? pcName : "");
  bf__jbuf_kv_i64(&stB, DM_TRUE, "size_bytes", i64Size);
  if ((NULL != pcSha) && ('\0' != pcSha[0]))
    bf__jbuf_kv_str(&stB, DM_TRUE, "sha256", pcSha);
  bf__jbuf_append(&stB, "}");
  if (NULL != pfDone)
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  else
    bf__jbuf_fini(&stB);
}

static void bf__prev_write_stage_json(dm_io bf_jbuf_st *pstB, dm_in int64 i64AttachID,
                                      dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                      dm_in int64 i64ConvID, dm_in const char *pcProjUidOpt,
                                      dm_in const char *pcBotUidOpt, dm_in const char *pcFilePath,
                                      dm_in const char *pcSha256)
{
  char acPUid[BF_WS_UID_CAP] = {0}, acBUid[BF_CHAT_UID_CAP] = {0};
  if ((NULL != pcProjUidOpt) && ('\0' != pcProjUidOpt[0]))
    bf_str_copy(acPUid, sizeof(acPUid), pcProjUidOpt);
  else if (i64ProjID > 0)
    (void)bf_ws_proj_get_uid_cached(i64ProjID, acPUid, sizeof(acPUid));
  if ((NULL != pcBotUidOpt) && ('\0' != pcBotUidOpt[0]))
    bf_str_copy(acBUid, sizeof(acBUid), pcBotUidOpt);
  else if (i64BotID > 0)
    (void)bf_chat_bot_get_uid_cached(i64BotID, acBUid, sizeof(acBUid));
  bf__jbuf_init(pstB, 512u);
  bf__jbuf_append(pstB, "{\"_stage_blob\":true");
  if (i64AttachID > 0)
    bf__jbuf_kv_i64(pstB, DM_TRUE, "attach_id", i64AttachID);
  if (i64ProjID > 0)
    bf__jbuf_kv_i64(pstB, DM_TRUE, "proj_id", i64ProjID);
  if (i64BotID > 0)
    bf__jbuf_kv_i64(pstB, DM_TRUE, "bot_id", i64BotID);
  if (i64ConvID > 0)
    bf__jbuf_kv_i64(pstB, DM_TRUE, "conv_id", i64ConvID);
  if ('\0' != acPUid[0])
    bf__jbuf_kv_str(pstB, DM_TRUE, "proj_uid", acPUid);
  if ('\0' != acBUid[0])
    bf__jbuf_kv_str(pstB, DM_TRUE, "bot_uid", acBUid);
  if ((NULL != pcFilePath) && ('\0' != pcFilePath[0]))
    bf__jbuf_kv_str(pstB, DM_TRUE, "file_path", pcFilePath);
  if ((NULL != pcSha256) && ('\0' != pcSha256[0]))
    bf__jbuf_kv_str(pstB, DM_TRUE, "sha256", pcSha256);
  bf__jbuf_append(pstB, "}");
}

static char *bf__prev_build_stage_req_json(dm_in const bf__prev_tok_job_st *pstJ,
                                           dm_out size_t *puLenOut)
{
  bf_jbuf_st stB;
  char *pcOut = NULL;
  bf__prev_write_stage_json(&stB, pstJ->i64AttachID, pstJ->i64ProjID, pstJ->i64BotID,
                            pstJ->i64ConvID, pstJ->acProjUid, pstJ->acBotUid, pstJ->acFilePath,
                            pstJ->acSha256);
  if ((NULL != stB.pcBuf) && (stB.uLen > 0u) &&
      (NULL != (pcOut = (char *)dm_malloc_tag(stB.uLen + 1u, BF_RPC_MEM_TAG))))
  {
    memcpy(pcOut, stB.pcBuf, stB.uLen + 1u);
    *puLenOut = stB.uLen;
  }
  bf__jbuf_fini(&stB);
  return pcOut;
}

static bool_t bf__prev_try_fallback_proxy(dm_io bf__prev_tok_job_st *pstJ, dm_in int64 i64Proj)
{
  int iProxyRc = DM_OK;
  char *pcReb = NULL;
  size_t uRebLen = 0u;
  if ((DM_FALSE != pstJ->bStageBlob) || (0u != (pstJ->u32Role & DM_ROLE_PEER)) ||
      (NULL == pstJ->pcRawReqJson))
    return DM_FALSE;
  if (NULL != (pcReb = bf__prev_build_stage_req_json(pstJ, &uRebLen)))
  {
    dm_free_tag(pstJ->pcRawReqJson);
    pstJ->pcRawReqJson = pcReb;
    pstJ->uRawReqLen = uRebLen;
  }
  return bf__rpc_proxy_tool_preview_fallback(
      pstJ->acTargetDev, pstJ->pcRawReqJson, pstJ->uRawReqLen, i64Proj, pstJ->i64TtlMs,
      pstJ->u32MaxUses, pstJ->pfDone, pstJ->pvUser, &iProxyRc);
}

bool_t bf__rpc_try_proxy_tool_preview_token(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                            dm_in size_t uReqLen,
                                            dm_in const dm_json_val_t *pstRoot,
                                            dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                            dm_out int *piRcOut)
{
  const char *pcDev = NULL;
  int64 i64ProjID = 0;
  bf_jbuf_st stB;
  bool_t bOk = DM_FALSE;
  (void)pcReqJson;
  (void)uReqLen;
  if ((0u != (u32Role & DM_ROLE_PEER)) || (NULL == pstRoot))
    return DM_FALSE;
  pcDev = dm_json_str(pstRoot, "/device_id", "");
  if ('\0' == pcDev[0])
    pcDev = dm_json_str(pstRoot, "/exec_device_id", "");
  if (('\0' == pcDev[0]) || (0 == strcmp(pcDev, "local")) ||
      (0 == strcmp(pcDev, g_stLocalRpc.acLocalDeviceID)))
    return DM_FALSE;
  i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  {
    int64 i64Bot = dm_json_int(pstRoot, "/bot_id", 0),
          i64Conv = dm_json_int(pstRoot, "/conv_id", 0);
    const char *pcPU = dm_json_str(pstRoot, "/proj_uid", ""),
               *pcBU = dm_json_str(pstRoot, "/bot_uid", "");
    const char *pcFP = bf__rpc_preview_extract_file_path(pstRoot);
    char acNormFP[1024];
    if ((i64ProjID <= 0) && ('\0' == pcPU[0]) && (i64Bot <= 0) && ('\0' == pcBU[0]) &&
        (i64Conv > 0))
      return DM_FALSE;
    if ('\0' != pcFP[0])
    {
      int iNormRc = bf_biz_tool_normalize_file_uri(pcFP, acNormFP, sizeof(acNormFP));
      if (DM_OK != iNormRc)
      {
        bf__rpc_emit_err(pfDone, pvUser, iNormRc, "invalid or rejected file URI");
        *piRcOut = iNormRc;
        return DM_TRUE;
      }
      pcFP = acNormFP;
    }
    bf__prev_write_stage_json(&stB, dm_json_int(pstRoot, "/attach_id", 0), i64ProjID, i64Bot,
                              i64Conv, pcPU, pcBU, pcFP, dm_json_str(pstRoot, "/sha256", ""));
  }
  bOk = bf__rpc_proxy_tool_preview_fallback(
      pcDev, stB.pcBuf, stB.uLen, i64ProjID, dm_json_int(pstRoot, "/ttl_ms", 0),
      (uint32)dm_json_u64(pstRoot, "/max_uses", 0u), pfDone, pvUser, piRcOut);
  bf__jbuf_fini(&stB);
  return bOk;
}

static void bf__prev_stage_blob_done(dm_in int iRc, dm_in const char *pcSha256Hex,
                                     dm_io void *pvUser)
{
  bf__prev_tok_job_st *pstJ = (bf__prev_tok_job_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstJ)
    return;
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstJ->pfDone, pstJ->pvUser, iRc, "failed to stage blob for peer preview");
    bf__prev_tok_job_free(pstJ);
    return;
  }
  if ((NULL != pcSha256Hex) && ('\0' != pcSha256Hex[0]))
    bf_str_copy(pstJ->acSha256, sizeof(pstJ->acSha256), pcSha256Hex);
  bf__jbuf_init(&stB, 320u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "staged", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "sha256", pstJ->acSha256);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "size_bytes", pstJ->i64SizeBytes);
  bf__jbuf_kv_str(&stB, DM_TRUE, "mime_type", pstJ->acMimeHint);
  bf__jbuf_kv_str(&stB, DM_TRUE, "file_name", pstJ->acFileName);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstJ->pfDone, pstJ->pvUser, DM_OK, &stB);
  bf__prev_tok_job_free(pstJ);
}

static void bf__prev_finalize_with_roots(dm_io bf__prev_tok_job_st *pstJ,
                                         dm_in const char *pcProjWorkOpt,
                                         dm_in const char *pcProjUidOpt)
{
  char aacRoots[BF_PREV_AUTH_ROOTS_MAX][BF_WS_PATH_CAP];
  const char *apcPtrs[BF_PREV_AUTH_ROOTS_MAX];
  uint32 u32RootCnt = 0u;
  uint32 u32I = 0u;
  char acProjUid[BF_WS_UID_CAP];
  char acProjDir[BF_WS_PATH_CAP];
  bool_t bEx = DM_FALSE;
  bf_tool_preview_issue_opt_st stOpt;
  bf_tool_preview_token_st stTok;
  int64 i64EffProj = (pstJ->i64ProjID > 0) ? pstJ->i64ProjID : pstJ->stAttach.i64ProjID;
  int iRc = DM_NOT_FOUND;

  memset(aacRoots, 0, sizeof(aacRoots));
  memset((void *)apcPtrs, 0, sizeof(apcPtrs));
  memset(acProjUid, 0, sizeof(acProjUid));
  if ((NULL != pcProjWorkOpt) && ('\0' != pcProjWorkOpt[0]))
    bf__prev_add_root(aacRoots, apcPtrs, &u32RootCnt, pcProjWorkOpt);
  if ((NULL != pcProjUidOpt) && ('\0' != pcProjUidOpt[0]))
    bf_str_copy(acProjUid, sizeof(acProjUid), pcProjUidOpt);
  else if (i64EffProj > 0)
    (void)bf_ws_proj_get_uid_cached(i64EffProj, acProjUid, sizeof(acProjUid));
  if (('\0' == pstJ->acProjUid[0]) && ('\0' != acProjUid[0]))
    bf_str_copy(pstJ->acProjUid, sizeof(pstJ->acProjUid), acProjUid);
  if ('\0' != acProjUid[0])
  {
    memset(acProjDir, 0, sizeof(acProjDir));
    if (DM_OK == bf_ws_resolve_local_dir(acProjUid, g_stLocalRpc.acLocalDeviceID, acProjDir,
                                         sizeof(acProjDir), &bEx))
      bf__prev_add_root(aacRoots, apcPtrs, &u32RootCnt, acProjDir);
  }
  if (pstJ->i64BotID > 0)
  {
    bf__prev_collect_bot_roots(pstJ->i64BotID, pstJ->acBotUid, g_stLocalRpc.acLocalDeviceID,
                               aacRoots, apcPtrs, &u32RootCnt);
  }
  for (u32I = 0u; u32I < pstJ->u32ScopeBotCnt; u32I++)
  {
    bf__prev_collect_bot_roots(pstJ->ai64ScopeBots[u32I], pstJ->aacScopeBotUids[u32I],
                               g_stLocalRpc.acLocalDeviceID, aacRoots, apcPtrs, &u32RootCnt);
  }

  if (('\0' == pstJ->acFileName[0]) && ('\0' != pstJ->acFilePath[0]))
    bf_str_copy(pstJ->acFileName, sizeof(pstJ->acFileName),
                bf__prev_path_basename(pstJ->acFilePath));
  if (('\0' == pstJ->acMimeHint[0]) && ('\0' != pstJ->acFileName[0]))
  {
    bf_tool_media_meta_st stHint;
    bf_biz_tool_fill_media_meta(pstJ->acFileName, NULL, NULL, g_stLocalRpc.acLocalDeviceID, NULL,
                                DM_TRUE, &stHint);
    bf_str_copy(pstJ->acMimeHint, sizeof(pstJ->acMimeHint), stHint.acMimeType);
  }

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stTok, 0, sizeof(stTok));
  stOpt.i64ProjID = i64EffProj;
  stOpt.ppcAuthRoots = apcPtrs;
  stOpt.u32RootCount = u32RootCnt;
  stOpt.pcMimeHintOpt = pstJ->acMimeHint;
  stOpt.pcFileNameOpt = pstJ->acFileName;
  stOpt.i64TtlMsOpt = pstJ->i64TtlMs;
  stOpt.u32MaxUsesOpt = pstJ->u32MaxUses;
  stOpt.i64NowMs = bf_now_utc_ms();

  if ('\0' != pstJ->acFilePath[0])
  {
    stOpt.pcFilePath = pstJ->acFilePath;
    iRc = bf_biz_tool_file_preview_token_issue_roots(&stOpt, &stTok, pstJ->acResolvedPath,
                                                     sizeof(pstJ->acResolvedPath));
    if ((BF_TOOL_E_PATH_ESCAPE == iRc) && (pstJ->stAttach.i64ID > 0) &&
        ('\0' != pstJ->stAttach.acFilePath[0]) &&
        (0 == strcmp(pstJ->acFilePath, pstJ->stAttach.acFilePath)) &&
        ((pstJ->i64ProjID <= 0) || (pstJ->stAttach.i64ProjID == pstJ->i64ProjID)))
    {
      iRc =
          bf_biz_tool_file_preview_token_issue_registered(&pstJ->stAttach, stOpt.i64NowMs, &stTok);
      if (DM_OK == iRc)
        bf_str_copy(pstJ->acResolvedPath, sizeof(pstJ->acResolvedPath), pstJ->stAttach.acFilePath);
    }
  }
  if ((DM_OK != iRc) && ('\0' != pstJ->acBlobFallbackPath[0]))
  {
    stOpt.ppcAuthRoots = NULL;
    stOpt.u32RootCount = 0u;
    stOpt.pcFilePath = pstJ->acBlobFallbackPath;
    iRc = bf_biz_tool_file_preview_token_issue_roots(&stOpt, &stTok, pstJ->acResolvedPath,
                                                     sizeof(pstJ->acResolvedPath));
  }

  if (DM_OK != iRc)
  {
    if (((DM_NOT_FOUND == iRc) ||
         ((BF_TOOL_E_PATH_ESCAPE == iRc) && (DM_FALSE == pstJ->bStageBlob) &&
          ('\0' != pstJ->acTargetDev[0]) && (0 != strcmp(pstJ->acTargetDev, "local")) &&
          (0 != strcmp(pstJ->acTargetDev, g_stLocalRpc.acLocalDeviceID)) &&
          (DM_TRUE == bf_svc_sync_has_authed_peer(pstJ->acTargetDev)))) &&
        (DM_TRUE == bf__prev_try_fallback_proxy(pstJ, i64EffProj)))
    {
      bf__prev_tok_job_free(pstJ);
      return;
    }
    if (BF_TOOL_E_PATH_ESCAPE == iRc)
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PREVIEW_PATH_DENY", .i32Rc = iRc}),
                  "proj=%lld path=%s", (long long)i64EffProj, pstJ->acFilePath);
    bf__rpc_emit_err(pstJ->pfDone, pstJ->pvUser, iRc,
                     (BF_TOOL_E_PATH_ESCAPE == iRc) ? "path outside authorized workspace roots"
                     : (DM_NOT_FOUND == iRc)        ? "file not found"
                                                    : NULL);
    bf__prev_tok_job_free(pstJ);
    return;
  }

  pstJ->i64SizeBytes = bf__prev_file_size(pstJ->acResolvedPath);
  if ('\0' == pstJ->acFileName[0])
    bf_str_copy(pstJ->acFileName, sizeof(pstJ->acFileName),
                bf__prev_path_basename(pstJ->acResolvedPath));
  if (('\0' == pstJ->acMimeHint[0]) || (0 == strcmp(pstJ->acMimeHint, "application/octet-stream")))
  {
    bf_tool_media_meta_st stHint;
    bf_biz_tool_fill_media_meta(('\0' != pstJ->acFileName[0]) ? pstJ->acFileName
                                                              : pstJ->acResolvedPath,
                                NULL, NULL, g_stLocalRpc.acLocalDeviceID, NULL, DM_TRUE, &stHint);
    bf_str_copy(pstJ->acMimeHint, sizeof(pstJ->acMimeHint), stHint.acMimeType);
  }

  if (DM_TRUE == pstJ->bStageBlob)
  {
    if ((pstJ->i64SizeBytes <= 0) || ((uint64)pstJ->i64SizeBytes > (uint64)BF_BLOB_FILE_MAX))
    {
      bf__rpc_emit_err(pstJ->pfDone, pstJ->pvUser, DM_OVERFLOW, "file exceeds 50MiB preview limit");
      bf__prev_tok_job_free(pstJ);
      return;
    }
    iRc = bf_biz_tool_preview_stage_blob_async(
        pstJ->acResolvedPath, ('\0' != pstJ->acSha256[0]) ? pstJ->acSha256 : NULL, pstJ->acMimeHint,
        g_stLocalRpc.acLocalDeviceID, bf__prev_stage_blob_done, pstJ);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pstJ->pfDone, pstJ->pvUser, iRc, "failed to schedule blob stage");
      bf__prev_tok_job_free(pstJ);
    }
    return;
  }

  bf__emit_preview_token_ex(&stTok, pstJ, pstJ->pfDone, pstJ->pvUser);
  bf__prev_tok_job_free(pstJ);
}

static void bf__prev_tok_attach_proj_resolved(dm_in int iRc, dm_in const bf_proj_st *pstProj,
                                              dm_io void *pvUser)
{
  bf__prev_tok_job_st *pstJ = (bf__prev_tok_job_st *)pvUser;
  const char *pcWork = NULL;
  const char *pcUid = NULL;
  if (NULL == pstJ)
    return;
  if ((DM_OK == iRc) && (NULL != pstProj))
  {
    pcWork = pstProj->acLocalWorkDir;
    pcUid = pstProj->acProjUID;
  }
  bf__prev_finalize_with_roots(pstJ, pcWork, pcUid);
}

static void bf__prev_tok_attach_done(dm_in int iRc,
                                     dm_in const bf_tool_preview_resolve_res_st *pstRes,
                                     dm_io void *pvUser)
{
  bf__prev_tok_job_st *pstJ = (bf__prev_tok_job_st *)pvUser;
  char acProjUid[BF_WS_UID_CAP];
  int64 i64EffProj = 0;
  uint32 u32I = 0u;
  if (NULL == pstJ)
    return;
  if (NULL != pstRes)
  {
    pstJ->i64ProjID = pstRes->i64ProjID;
    pstJ->i64BotID = pstRes->i64BotID;
    bf_str_copy(pstJ->acFilePath, sizeof(pstJ->acFilePath), pstRes->acFilePath);
    bf_str_copy(pstJ->acSha256, sizeof(pstJ->acSha256), pstRes->acSha256);
    bf_str_copy(pstJ->acBlobFallbackPath, sizeof(pstJ->acBlobFallbackPath),
                pstRes->acBlobFallbackPath);
    bf_str_copy(pstJ->acMimeHint, sizeof(pstJ->acMimeHint), pstRes->acMimeHint);
    bf_str_copy(pstJ->acFileName, sizeof(pstJ->acFileName), pstRes->acFileName);
    bf_str_copy(pstJ->acBotUid, sizeof(pstJ->acBotUid), pstRes->acBotUid);
    pstJ->u32ScopeBotCnt = (pstRes->u32ScopeBotCnt <= BF_PREV_SCOPE_BOTS_MAX)
                               ? pstRes->u32ScopeBotCnt
                               : BF_PREV_SCOPE_BOTS_MAX;
    for (u32I = 0u; u32I < pstJ->u32ScopeBotCnt; u32I++)
    {
      pstJ->ai64ScopeBots[u32I] = pstRes->ai64ScopeBots[u32I];
      bf_str_copy(pstJ->aacScopeBotUids[u32I], sizeof(pstJ->aacScopeBotUids[u32I]),
                  pstRes->aacScopeBotUids[u32I]);
    }
    pstJ->stAttach = pstRes->stAttach;
  }
  if (DM_OK != iRc)
  {
    if ((pstJ->i64ProjID > 0) && ('\0' == pstJ->acProjUid[0]))
      (void)bf_ws_proj_get_uid_cached(pstJ->i64ProjID, pstJ->acProjUid, sizeof(pstJ->acProjUid));
    if ((DM_NOT_FOUND == iRc) && (DM_TRUE == bf__prev_try_fallback_proxy(pstJ, pstJ->i64ProjID)))
    {
      bf__prev_tok_job_free(pstJ);
      return;
    }
    bf__rpc_emit_err(pstJ->pfDone, pstJ->pvUser, iRc, "attachment not found");
    bf__prev_tok_job_free(pstJ);
    return;
  }
  i64EffProj = (pstJ->i64ProjID > 0) ? pstJ->i64ProjID : pstJ->stAttach.i64ProjID;
  memset(acProjUid, 0, sizeof(acProjUid));
  if ('\0' != pstJ->acProjUid[0])
    bf_str_copy(acProjUid, sizeof(acProjUid), pstJ->acProjUid);
  if ((i64EffProj > 0) && ('\0' == acProjUid[0]) &&
      (DM_FALSE == bf_ws_proj_get_uid_cached(i64EffProj, acProjUid, sizeof(acProjUid))))
  {
    if (DM_OK == bf_ws_proj_get(i64EffProj, NULL, g_stLocalRpc.acLocalDeviceID,
                                bf__prev_tok_attach_proj_resolved, pstJ))
    {
      return;
    }
  }
  bf__prev_finalize_with_roots(
      pstJ, ('\0' != pstJ->acStageWorkDir[0]) ? pstJ->acStageWorkDir : NULL, acProjUid);
}

static int bf__prev_submit_resolve_attach(dm_io bf__prev_tok_job_st *pstJ)
{
  bf_tool_preview_resolve_req_st stReq;
  memset(&stReq, 0, sizeof(stReq));
  stReq.bStageBlob = pstJ->bStageBlob;
  stReq.i64AttachID = pstJ->i64AttachID;
  stReq.i64ProjID = pstJ->i64ProjID;
  stReq.i64BotID = pstJ->i64BotID;
  stReq.i64ConvID = pstJ->i64ConvID;
  bf_str_copy(stReq.acFilePath, sizeof(stReq.acFilePath), pstJ->acFilePath);
  bf_str_copy(stReq.acSha256, sizeof(stReq.acSha256), pstJ->acSha256);
  bf_str_copy(stReq.acMimeHint, sizeof(stReq.acMimeHint), pstJ->acMimeHint);
  bf_str_copy(stReq.acFileName, sizeof(stReq.acFileName), pstJ->acFileName);
  bf_str_copy(stReq.acProjUid, sizeof(stReq.acProjUid), pstJ->acProjUid);
  bf_str_copy(stReq.acBotUid, sizeof(stReq.acBotUid), pstJ->acBotUid);
  return bf_biz_tool_preview_resolve_attach_async(&stReq, bf__prev_tok_attach_done, pstJ);
}

static void bf__prev_stage_proj_resolved(dm_in int iRc, dm_in const bf_proj_st *pstProj,
                                         dm_io void *pvUser)
{
  bf__prev_tok_job_st *pstJ = (bf__prev_tok_job_st *)pvUser;
  if (NULL == pstJ)
    return;
  if ((DM_OK != iRc) || (NULL == pstProj) || (pstProj->i64ID <= 0))
  {
    bf__rpc_emit_err(pstJ->pfDone, pstJ->pvUser, DM_NOT_FOUND, "peer project uid not found");
    bf__prev_tok_job_free(pstJ);
    return;
  }
  pstJ->i64ProjID = pstProj->i64ID;
  bf_str_copy(pstJ->acStageWorkDir, sizeof(pstJ->acStageWorkDir), pstProj->acLocalWorkDir);
  if ('\0' == pstJ->acBotUid[0])
    pstJ->i64BotID = 0;
  iRc = bf__prev_submit_resolve_attach(pstJ);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstJ->pfDone, pstJ->pvUser, iRc, "failed to resolve preview token");
    bf__prev_tok_job_free(pstJ);
  }
}

int bf__rpc_handle_tool_preview_token(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__prev_tok_job_st *pstJ = NULL;
  int64 i64AttachID = dm_json_int(pstRoot, "/attach_id", 0);
  const char *pcFilePath = NULL;
  const char *pcSha256 = dm_json_str(pstRoot, "/sha256", "");
  const char *pcDev = dm_json_str(pstRoot, "/device_id", "");
  bool_t bStageReq = dm_json_bool(pstRoot, "/_stage_blob", DM_FALSE);
  char acNormPath[1024];
  int iRc = DM_OK;

  if (DM_TRUE == dm_json_bool(pstRoot, "/_lb_proxy", DM_FALSE))
    return bf__rpc_lb_proxy_handle_peer_rpc(u32Role, pstRoot, pfDone, pvUser);
  if (DM_TRUE == bf__rpc_lb_proxy_is_loopback_req(pstRoot))
    return bf__rpc_lb_proxy_mint_rpc(u32Role, pstRoot, pfDone, pvUser);
  pcFilePath = bf__rpc_preview_extract_file_path(pstRoot);

  if (i64AttachID <= 0)
  {
    const char *pcAidStr = dm_json_str(pstRoot, "/attach_id", "");
    if ('\0' != pcAidStr[0])
      i64AttachID = (int64)strtoll(pcAidStr, NULL, 10);
  }
  if ((DM_TRUE == bStageReq) && (0u == (u32Role & DM_ROLE_PEER)))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "_stage_blob requires DM_ROLE_PEER");
    return DM_PERM;
  }
  if ((i64AttachID <= 0) && ('\0' == pcFilePath[0]) && ('\0' == pcSha256[0]))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "attach_id, file_path, or sha256 required");
    return DM_INVALID;
  }
  memset(acNormPath, 0, sizeof(acNormPath));
  if ('\0' != pcFilePath[0])
  {
    iRc = bf_biz_tool_normalize_file_uri(pcFilePath, acNormPath, sizeof(acNormPath));
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, "invalid or rejected file URI");
      return iRc;
    }
    pcFilePath = acNormPath;
  }

  pstJ = (bf__prev_tok_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), BF_RPC_MEM_TAG);
  if (NULL == pstJ)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstJ->u32Role = u32Role;
  pstJ->bStageBlob = bStageReq;
  pstJ->i64AttachID = i64AttachID;
  pstJ->i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  pstJ->i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  pstJ->i64ConvID = (DM_TRUE == bStageReq) ? 0 : dm_json_int(pstRoot, "/conv_id", 0);
  bf_str_copy(pstJ->acProjUid, sizeof(pstJ->acProjUid), dm_json_str(pstRoot, "/proj_uid", ""));
  bf_str_copy(pstJ->acBotUid, sizeof(pstJ->acBotUid), dm_json_str(pstRoot, "/bot_uid", ""));
  pstJ->i64TtlMs = dm_json_int(pstRoot, "/ttl_ms", 0);
  pstJ->u32MaxUses = (uint32)dm_json_u64(pstRoot, "/max_uses", 0u);
  bf_str_copy(pstJ->acFilePath, sizeof(pstJ->acFilePath), pcFilePath);
  bf_str_copy(pstJ->acSha256, sizeof(pstJ->acSha256), pcSha256);
  if ('\0' == pcDev[0])
    pcDev = dm_json_str(pstRoot, "/exec_device_id", "");
  bf_str_copy(pstJ->acTargetDev, sizeof(pstJ->acTargetDev), pcDev);
  bf_str_copy(pstJ->acMimeHint, sizeof(pstJ->acMimeHint), dm_json_str(pstRoot, "/mime_type", ""));
  bf_str_copy(pstJ->acFileName, sizeof(pstJ->acFileName), dm_json_str(pstRoot, "/file_name", ""));
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  if ((DM_FALSE == bStageReq) && (0u == (u32Role & DM_ROLE_PEER)))
    pstJ->pcRawReqJson = bf__prev_build_stage_req_json(pstJ, &pstJ->uRawReqLen);

  iRc = ((DM_TRUE == bStageReq) && ('\0' != pstJ->acProjUid[0]))
            ? bf_ws_proj_get(0, pstJ->acProjUid, g_stLocalRpc.acLocalDeviceID,
                             bf__prev_stage_proj_resolved, pstJ)
            : bf__prev_submit_resolve_attach(pstJ);
  if (DM_OK != iRc)
  {
    bf__prev_tok_job_free(pstJ);
    bf__rpc_emit_err(pfDone, pvUser, iRc, "failed to resolve preview token");
    return iRc;
  }
  return DM_OK;
}

void bf__rpc_emit_term_open_err(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser, dm_in int iRc,
                                dm_in int64 i64ProjID, dm_in const char *pcCwd)
{
  if (BF_PROC_E_BAD_CWD == iRc)
  {
    bf_jbuf_st stB;
    char acMsg[640];
    const char *pcSafeCwd = (NULL != pcCwd) ? pcCwd : "";
    (void)snprintf(acMsg, sizeof(acMsg), "Workspace working directory does not exist: %s",
                   pcSafeCwd);
    bf__jbuf_init(&stB, 256u);
    bf__jbuf_append(&stB, "{\"ok\":false,\"error\":{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "code", (int64)iRc);
    bf__jbuf_kv_str(&stB, DM_TRUE, "name", bf_errno_name(iRc));
    bf__jbuf_kv_str(&stB, DM_TRUE, "message", acMsg);
    bf__jbuf_kv_str(&stB, DM_TRUE, "missing_cwd", pcSafeCwd);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "proj_id", i64ProjID);
    bf__jbuf_append(&stB, "}}");
    bf__rpc_emit_jbuf(pfDone, pvUser, iRc, &stB);
    return;
  }
  bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
}

void bf__rpc_append_display_session_json(dm_io bf_jbuf_st *pstB)
{
  char acSession[64] = {0};
  char acWayland[128] = {0};
  char acDesktop[128] = {0};
  size_t uLen = 0u;

  if (NULL == pstB)
    return;
  uLen = sizeof(acSession);
  if (DM_OK != dm_os_getenv("XDG_SESSION_TYPE", acSession, &uLen))
    acSession[0] = '\0';
  uLen = sizeof(acWayland);
  if (DM_OK != dm_os_getenv("WAYLAND_DISPLAY", acWayland, &uLen))
    acWayland[0] = '\0';
  uLen = sizeof(acDesktop);
  if (DM_OK != dm_os_getenv("XDG_CURRENT_DESKTOP", acDesktop, &uLen))
    acDesktop[0] = '\0';
  bf__jbuf_kv_str(pstB, DM_TRUE, "xdg_session_type", acSession);
  bf__jbuf_kv_str(pstB, DM_TRUE, "wayland_display", acWayland);
  bf__jbuf_kv_str(pstB, DM_TRUE, "xdg_current_desktop", acDesktop);
}
