/**
 ******************************************************************************
 * @file    bf_biz_tool_git.c
 * @brief   B4 Git 无 Shell 15s 异步执行、路径防注入校验（bf_tool_git_validate_relpath）
 *          与代码审查逐行批注闭环实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.git"

#include "bf_biz_tool_priv.h"
#include "svc/proc/bf_svc_proc.h"

#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================ Git 相对路径防注入校验 ============================ */

int bf_tool_git_validate_relpath_len(dm_in const char *pcRelPath, dm_in size_t uLen)
{
  size_t uI = 0u;
  size_t uSegStart = 0u;

  if ((NULL == pcRelPath) || (0u == uLen) || (uLen >= BF_TOOL_PATH_CAP))
  {
    return DM_INVALID;
  }
  /* 拒绝 '-' 开头（防 -exec=id / --upload-pack 参数注入）与绝对路径 */
  if (('-' == pcRelPath[0]) || ('/' == pcRelPath[0]) || ('\\' == pcRelPath[0]))
  {
    return DM_INVALID;
  }
  /* 拒绝 Windows 盘符（如 C:...） */
  if ((uLen >= 2u) && (':' == pcRelPath[1]) &&
      (((pcRelPath[0] >= 'A') && (pcRelPath[0] <= 'Z')) ||
       ((pcRelPath[0] >= 'a') && (pcRelPath[0] <= 'z'))))
  {
    return DM_INVALID;
  }

  for (uI = 0u; uI <= uLen; uI++)
  {
    if (uI < uLen)
    {
      unsigned char u8Ch = (unsigned char)pcRelPath[uI];
      /* 拒绝内嵌 '\0'、控制字符、反斜杠与冒号 pathspec 魔法语法（如 :(glob)*） */
      if ((0u == u8Ch) || (u8Ch < 0x20u) || (0x7Fu == u8Ch) || ('\\' == pcRelPath[uI]) ||
          (':' == pcRelPath[uI]))
      {
        return DM_INVALID;
      }
    }
    if ((uI == uLen) || ('/' == pcRelPath[uI]))
    {
      size_t uSegLen = uI - uSegStart;
      if (0u == uSegLen)
      {
        return DM_INVALID;
      }
      if ((2u == uSegLen) && ('.' == pcRelPath[uSegStart]) && ('.' == pcRelPath[uSegStart + 1u]))
      {
        return DM_INVALID;
      }
      if ((4u == uSegLen) && (0 == memcmp(pcRelPath + uSegStart, ".git", 4u)))
      {
        return DM_INVALID;
      }
      uSegStart = uI + 1u;
    }
  }
  return DM_OK;
}

int bf_tool_git_validate_relpath(dm_in const char *pcRelPath)
{
  if (NULL == pcRelPath)
  {
    return DM_INVALID;
  }
  return bf_tool_git_validate_relpath_len(pcRelPath, strlen(pcRelPath));
}

/* ============================ Git 无 Shell 15s 工作线程执行 ============================ */

typedef struct bf__git_exec_req
{
  const char *pcWorkDir;
  const char *const *ppcArgs;
  uint32 u32TimeoutMs;
  bool_t bMergeStderr;
  char *pcOut;
  size_t uOutCap;
  size_t uOutLen;
  dm_proc_res_st stRes;
  int iRc;
} bf__git_exec_req_st;

static void bf__tool_git_exec_worker(dm_io void *pvArg)
{
  bf__git_exec_req_st *pstReq = (bf__git_exec_req_st *)pvArg;
  char acGitBin[512];
  dm_proc_opt_st stOpt;
  int iRc = DM_OK;

  if (DM_FALSE == bf__tool_find_bin_in_path("git", acGitBin, sizeof(acGitBin)))
  {
    pstReq->iRc = DM_NOT_FOUND;
    return;
  }

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcExe = acGitBin;
  stOpt.ppcArgs = pstReq->ppcArgs;
  stOpt.ppcEnv = NULL;
  stOpt.pcCwd = pstReq->pcWorkDir;
  stOpt.u32TimeoutMs = (0u != pstReq->u32TimeoutMs) ? pstReq->u32TimeoutMs : BF_GIT_TIMEOUT_MS;
  stOpt.u32MaxOutBytes = (uint32)((pstReq->uOutCap > 1u) ? (pstReq->uOutCap - 1u) : 0u);
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = pstReq->bMergeStderr;

  memset(&pstReq->stRes, 0, sizeof(pstReq->stRes));
  pstReq->uOutLen = 0u;
  iRc = proc_run_isolated(&stOpt, pstReq->pcOut, pstReq->uOutCap, &pstReq->uOutLen, &pstReq->stRes);
  if (DM_TRUE == pstReq->stRes.bTimedOut)
  {
    pstReq->iRc = BF_TOOL_E_SCRIPT_TIMEOUT;
    return;
  }
  pstReq->iRc = iRc;
}

static int bf__tool_git_run(dm_in const char *pcWorkDir, dm_in const char *const *ppcArgs,
                            dm_in bool_t bMergeStderr, dm_out char **ppcOut,
                            dm_out size_t *puOutLen, dm_out dm_proc_res_st *pstRes)
{
  bf__git_exec_req_st stReq;
  char *pcBuf = NULL;
  uint32 u32Tmo = BF_GIT_TIMEOUT_MS;

  if ((NULL == pcWorkDir) || ('\0' == pcWorkDir[0]) || (NULL == ppcArgs))
  {
    return DM_INVALID;
  }
  if (DM_FALSE == bf__tool_path_is_dir(pcWorkDir))
  {
    return BF_PROC_E_BAD_CWD;
  }

  /* P1-5 护栏：同步入口严禁在主循环线程阻塞等待，主循环必须使用 *_async 投递 dm_queue_work */
  if (DM_TRUE == dm_in_loop())
  {
    BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "GIT_SYNC_ON_MAIN_LOOP", .i32Rc = DM_PERM}), NULL);
    return DM_PERM;
  }

  if (DM_TRUE == g_stBizTool.bInited)
  {
    dm_mutex_lock(&g_stBizTool.stLock);
    if (g_stBizTool.u32GitTimeoutOverrideMs > 0u)
    {
      u32Tmo = g_stBizTool.u32GitTimeoutOverrideMs;
    }
    dm_mutex_unlock(&g_stBizTool.stLock);
  }

  pcBuf = (char *)dm_calloc_tag(1u, BF_GIT_MAX_OUT_BYTES + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    return DM_ALLOC;
  }

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcWorkDir = pcWorkDir;
  stReq.ppcArgs = ppcArgs;
  stReq.u32TimeoutMs = u32Tmo;
  stReq.bMergeStderr = bMergeStderr;
  stReq.pcOut = pcBuf;
  stReq.uOutCap = BF_GIT_MAX_OUT_BYTES + 1u;

  bf__tool_git_exec_worker(&stReq);

  if (NULL != pstRes)
  {
    *pstRes = stReq.stRes;
  }
  if (DM_OK != stReq.iRc)
  {
    dm_free_tag(pcBuf);
    return stReq.iRc;
  }
  pcBuf[stReq.uOutLen] = '\0';

  if (NULL != ppcOut)
  {
    *ppcOut = pcBuf;
  }
  else
  {
    dm_free_tag(pcBuf);
  }
  if (NULL != puOutLen)
  {
    *puOutLen = stReq.uOutLen;
  }
  return DM_OK;
}

int bf_biz_tool_git_status(dm_in const char *pcWorkDir, dm_out bf_tool_git_status_st *pstOut)
{
  static const char *const s_apcArgs[] = {"status", "--porcelain=v1", "-uall", NULL};
  char *pcRaw = NULL;
  size_t uLen = 0u;
  dm_proc_res_st stRes;
  const char *pcCur = NULL;
  uint32 u32Lines = 0u;
  uint32 u32Idx = 0u;
  int iRc = DM_OK;

  if ((NULL == pcWorkDir) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  iRc = bf__tool_git_run(pcWorkDir, s_apcArgs, DM_FALSE, &pcRaw, &uLen, &stRes);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (0 != stRes.iExitCode)
  {
    pstOut->bIsRepo = DM_FALSE;
    dm_free_tag(pcRaw);
    return DM_OK;
  }

  pstOut->bIsRepo = DM_TRUE;
  pcCur = pcRaw;
  while ('\0' != *pcCur)
  {
    const char *pcNl = strchr(pcCur, '\n');
    size_t uLineLen = (NULL != pcNl) ? (size_t)(pcNl - pcCur) : strlen(pcCur);
    if (uLineLen >= 4u)
    {
      u32Lines++;
    }
    pcCur = (NULL != pcNl) ? (pcNl + 1) : (pcCur + uLineLen);
  }

  if (u32Lines > 0u)
  {
    pstOut->pastFiles = (bf_tool_git_status_entry_st *)dm_calloc_tag(
        u32Lines, sizeof(bf_tool_git_status_entry_st), DM_MEM_TAG_SCENARIO);
    if (NULL == pstOut->pastFiles)
    {
      dm_free_tag(pcRaw);
      return DM_ALLOC;
    }
    pcCur = pcRaw;
    while (('\0' != *pcCur) && (u32Idx < u32Lines))
    {
      const char *pcNl = strchr(pcCur, '\n');
      size_t uLineLen = (NULL != pcNl) ? (size_t)(pcNl - pcCur) : strlen(pcCur);
      if (uLineLen >= 4u)
      {
        size_t uPathLen = uLineLen - 3u;
        if ((uPathLen > 0u) && ('\r' == pcCur[3u + uPathLen - 1u]))
        {
          uPathLen--;
        }
        pstOut->pastFiles[u32Idx].acXY[0] = pcCur[0];
        pstOut->pastFiles[u32Idx].acXY[1] = pcCur[1];
        pstOut->pastFiles[u32Idx].acXY[2] = '\0';
        if (uPathLen >= sizeof(pstOut->pastFiles[u32Idx].acPath))
        {
          uPathLen = sizeof(pstOut->pastFiles[u32Idx].acPath) - 1u;
        }
        memcpy(pstOut->pastFiles[u32Idx].acPath, pcCur + 3u, uPathLen);
        pstOut->pastFiles[u32Idx].acPath[uPathLen] = '\0';
        u32Idx++;
      }
      pcCur = (NULL != pcNl) ? (pcNl + 1) : (pcCur + uLineLen);
    }
    pstOut->u32FileCount = u32Idx;
  }

  dm_free_tag(pcRaw);
  return DM_OK;
}

void bf_biz_tool_git_status_free(dm_io bf_tool_git_status_st *pstSt)
{
  if (NULL == pstSt)
  {
    return;
  }
  if (NULL != pstSt->pastFiles)
  {
    dm_free_tag(pstSt->pastFiles);
    pstSt->pastFiles = NULL;
  }
  pstSt->u32FileCount = 0u;
}

int bf_biz_tool_git_diff_ex(dm_in const char *pcWorkDir, dm_in const char *pcRelPathOpt,
                            dm_in bool_t bCached, dm_out char **ppcDiffOut, dm_out size_t *puLenOut)
{
  const char *apcArgs[6];
  uint32 u32Arg = 0u;
  dm_proc_res_st stRes;
  int iRc = DM_OK;

  if ((NULL == pcWorkDir) || (NULL == ppcDiffOut))
  {
    return DM_INVALID;
  }
  *ppcDiffOut = NULL;
  if (NULL != puLenOut)
  {
    *puLenOut = 0u;
  }

  apcArgs[u32Arg++] = "diff";
  if (DM_TRUE == bCached)
  {
    apcArgs[u32Arg++] = "--cached";
  }
  if ((NULL != pcRelPathOpt) && ('\0' != pcRelPathOpt[0]))
  {
    iRc = bf_tool_git_validate_relpath(pcRelPathOpt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    apcArgs[u32Arg++] = "--";
    apcArgs[u32Arg++] = pcRelPathOpt;
  }
  apcArgs[u32Arg] = NULL;

  iRc = bf__tool_git_run(pcWorkDir, apcArgs, DM_FALSE, ppcDiffOut, puLenOut, &stRes);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (0 != stRes.iExitCode)
  {
    dm_free_tag(*ppcDiffOut);
    *ppcDiffOut = NULL;
    if (NULL != puLenOut)
    {
      *puLenOut = 0u;
    }
    return DM_FAILD;
  }
  return DM_OK;
}

int bf_biz_tool_git_diff(dm_in const char *pcWorkDir, dm_in const char *pcRelPathOpt,
                         dm_out char **ppcDiffOut, dm_out size_t *puLenOut)
{
  return bf_biz_tool_git_diff_ex(pcWorkDir, pcRelPathOpt, DM_FALSE, ppcDiffOut, puLenOut);
}

int bf_biz_tool_git_log(dm_in const char *pcWorkDir, dm_in uint32 u32Limit,
                        dm_out bf_tool_git_commit_st *pastOut, dm_in uint32 u32Cap,
                        dm_out uint32 *pu32Count)
{
  uint32 u32EffLimit = (0u == u32Limit) ? BF_GIT_LOG_LIMIT_DEFAULT : u32Limit;
  char acLimit[16];
  const char *apcArgs[5];
  char *pcRaw = NULL;
  size_t uLen = 0u;
  dm_proc_res_st stRes;
  const char *pcCur = NULL;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  if ((NULL == pcWorkDir) || (NULL == pu32Count))
  {
    return DM_INVALID;
  }
  *pu32Count = 0u;
  if (u32EffLimit > BF_GIT_LOG_LIMIT_MAX)
  {
    return DM_RANGE;
  }

  (void)snprintf(acLimit, sizeof(acLimit), "%u", (unsigned)u32EffLimit);
  apcArgs[0] = "log";
  apcArgs[1] = "-n";
  apcArgs[2] = acLimit;
  apcArgs[3] = "--format=%h%x1f%an%x1f%ct%x1f%s";
  apcArgs[4] = NULL;

  iRc = bf__tool_git_run(pcWorkDir, apcArgs, DM_FALSE, &pcRaw, &uLen, &stRes);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (0 != stRes.iExitCode)
  {
    dm_free_tag(pcRaw);
    return DM_OK;
  }

  pcCur = pcRaw;
  while ('\0' != *pcCur)
  {
    const char *pcNl = strchr(pcCur, '\n');
    size_t uLineLen = (NULL != pcNl) ? (size_t)(pcNl - pcCur) : strlen(pcCur);
    if ((uLineLen > 0u) && (NULL != pastOut) && (u32Cnt < u32Cap))
    {
      const char *pcF1 = (const char *)memchr(pcCur, 0x1F, uLineLen);
      const char *pcF2 =
          (NULL != pcF1)
              ? (const char *)memchr(pcF1 + 1, 0x1F, uLineLen - (size_t)(pcF1 + 1 - pcCur))
              : NULL;
      const char *pcF3 =
          (NULL != pcF2)
              ? (const char *)memchr(pcF2 + 1, 0x1F, uLineLen - (size_t)(pcF2 + 1 - pcCur))
              : NULL;
      if ((NULL != pcF1) && (NULL != pcF2) && (NULL != pcF3))
      {
        bf_tool_git_commit_st *pstC = &pastOut[u32Cnt];
        char acTs[32];
        size_t uL0 = (size_t)(pcF1 - pcCur);
        size_t uL1 = (size_t)(pcF2 - (pcF1 + 1));
        size_t uL2 = (size_t)(pcF3 - (pcF2 + 1));
        size_t uL3 = (pcCur + uLineLen) - (pcF3 + 1);

        memset(pstC, 0, sizeof(*pstC));
        if (uL0 >= sizeof(pstC->acShortHash))
        {
          uL0 = sizeof(pstC->acShortHash) - 1u;
        }
        memcpy(pstC->acShortHash, pcCur, uL0);
        if (uL1 >= sizeof(pstC->acAuthor))
        {
          uL1 = sizeof(pstC->acAuthor) - 1u;
        }
        memcpy(pstC->acAuthor, pcF1 + 1, uL1);

        if (uL2 >= sizeof(acTs))
        {
          uL2 = sizeof(acTs) - 1u;
        }
        memcpy(acTs, pcF2 + 1, uL2);
        acTs[uL2] = '\0';
        pstC->i64DateMs = (int64)strtoll(acTs, NULL, 10) * 1000LL;

        if ((uL3 > 0u) && ('\r' == pcF3[uL3]))
        {
          uL3--;
        }
        if (uL3 >= sizeof(pstC->acSubject))
        {
          uL3 = sizeof(pstC->acSubject) - 1u;
        }
        memcpy(pstC->acSubject, pcF3 + 1, uL3);
        u32Cnt++;
      }
    }
    pcCur = (NULL != pcNl) ? (pcNl + 1) : (pcCur + uLineLen);
  }

  *pu32Count = u32Cnt;
  dm_free_tag(pcRaw);
  return DM_OK;
}

int bf_biz_tool_git_stage_hunk(dm_in const char *pcWorkDir, dm_in const char *pcPatch,
                               dm_in size_t uPatchLen)
{
  char acTmpDir[256];
  char acPatchPath[512];
  size_t uTmpLen = sizeof(acTmpDir);
  uint8 au8Rand[8];
  const char *apcArgs[5];
  dm_proc_res_st stRes;
  dm_fs_st stUnlink;
  int iRc = DM_OK;

  if ((NULL == pcWorkDir) || (NULL == pcPatch) || (0u == uPatchLen))
  {
    return DM_INVALID;
  }
  if (uPatchLen > BF_GIT_MAX_OUT_BYTES)
  {
    return DM_OVERFLOW;
  }
  if (DM_FALSE == bf__tool_path_is_dir(pcWorkDir))
  {
    return BF_PROC_E_BAD_CWD;
  }

  memset(acTmpDir, 0, sizeof(acTmpDir));
  if (0 != dm_os_tmpdir(acTmpDir, &uTmpLen))
  {
    return DM_IO;
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  iRc = dm_crypto_random(au8Rand, sizeof(au8Rand));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(acPatchPath, sizeof(acPatchPath),
                 "%s/bf_hunk_%u_%02x%02x%02x%02x%02x%02x%02x%02x.patch", acTmpDir,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3], (unsigned)au8Rand[4],
                 (unsigned)au8Rand[5], (unsigned)au8Rand[6], (unsigned)au8Rand[7]);

  iRc = dm_fs_write_atomic(acPatchPath, pcPatch, uPatchLen, 0600);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  apcArgs[0] = "apply";
  apcArgs[1] = "--cached";
  apcArgs[2] = "--";
  apcArgs[3] = acPatchPath;
  apcArgs[4] = NULL;

  iRc = bf__tool_git_run(pcWorkDir, apcArgs, DM_TRUE, NULL, NULL, &stRes);

  memset(&stUnlink, 0, sizeof(stUnlink));
  (void)dm_fs_unlink(NULL, &stUnlink, acPatchPath, NULL);
  dm_fs_req_cleanup(&stUnlink);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  return (0 == stRes.iExitCode) ? DM_OK : DM_FAILD;
}

int bf_biz_tool_git_stage_file(dm_in const char *pcWorkDir, dm_in const char *pcRelPath)
{
  const char *apcArgs[4];
  dm_proc_res_st stRes;
  int iRc = DM_OK;

  if ((NULL == pcWorkDir) || ('\0' == pcWorkDir[0]) || (NULL == pcRelPath) ||
      ('\0' == pcRelPath[0]))
  {
    return DM_INVALID;
  }
  iRc = bf_tool_git_validate_relpath(pcRelPath);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_FALSE == bf__tool_path_is_dir(pcWorkDir))
  {
    return BF_PROC_E_BAD_CWD;
  }

  apcArgs[0] = "add";
  apcArgs[1] = "--";
  apcArgs[2] = pcRelPath;
  apcArgs[3] = NULL;

  iRc = bf__tool_git_run(pcWorkDir, apcArgs, DM_TRUE, NULL, NULL, &stRes);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  return (0 == stRes.iExitCode) ? DM_OK : DM_FAILD;
}

/* ============================ Git 异步非阻塞接口（dm_queue_work） ============================ */

typedef enum bf__git_async_op
{
  BF__GIT_OP_STATUS = 1,
  BF__GIT_OP_DIFF = 2,
  BF__GIT_OP_LOG = 3,
  BF__GIT_OP_STAGE = 4,
  BF__GIT_OP_STAGE_FILE = 5
} bf__git_async_op_et;

typedef struct bf__git_async_ctx
{
  dm_work_st stWork;
  bf__git_async_op_et eOp;
  char acWorkDir[BF_TOOL_PATH_CAP];
  char acRelPath[BF_TOOL_PATH_CAP];
  bool_t bCached;
  uint32 u32Limit;
  char *pcPatch;
  size_t uPatchLen;

  int iRc;
  bf_tool_git_status_st stStatus;
  char *pcDiffOut;
  size_t uDiffLen;
  bf_tool_git_commit_st astCommits[BF_GIT_LOG_LIMIT_MAX];
  uint32 u32CommitCount;

  bf_tool_git_status_cb pfStatusDone;
  bf_tool_git_diff_cb pfDiffDone;
  bf_tool_git_log_cb pfLogDone;
  bf_tool_op_done_cb pfOpDone;
  void *pvUser;
} bf__git_async_ctx_st;

static void bf__tool_git_async_worker(dm_io dm_work_st *pstWork)
{
  bf__git_async_ctx_st *pstC = container_of(pstWork, bf__git_async_ctx_st, stWork);

  if (BF__GIT_OP_STATUS == pstC->eOp)
  {
    pstC->iRc = bf_biz_tool_git_status(pstC->acWorkDir, &pstC->stStatus);
  }
  else if (BF__GIT_OP_DIFF == pstC->eOp)
  {
    const char *pcRel = ('\0' != pstC->acRelPath[0]) ? pstC->acRelPath : NULL;
    pstC->iRc = bf_biz_tool_git_diff_ex(pstC->acWorkDir, pcRel, pstC->bCached, &pstC->pcDiffOut,
                                        &pstC->uDiffLen);
  }
  else if (BF__GIT_OP_LOG == pstC->eOp)
  {
    pstC->iRc = bf_biz_tool_git_log(pstC->acWorkDir, pstC->u32Limit, pstC->astCommits,
                                    BF_GIT_LOG_LIMIT_MAX, &pstC->u32CommitCount);
  }
  else if (BF__GIT_OP_STAGE == pstC->eOp)
  {
    pstC->iRc = bf_biz_tool_git_stage_hunk(pstC->acWorkDir, pstC->pcPatch, pstC->uPatchLen);
  }
  else if (BF__GIT_OP_STAGE_FILE == pstC->eOp)
  {
    pstC->iRc = bf_biz_tool_git_stage_file(pstC->acWorkDir, pstC->acRelPath);
  }
  else
  {
    pstC->iRc = DM_INVALID;
  }
}

static void bf__tool_git_async_after(dm_io dm_work_st *pstWork, dm_in int iStatus)
{
  bf__git_async_ctx_st *pstC = container_of(pstWork, bf__git_async_ctx_st, stWork);
  int iRc = (0 == iStatus) ? pstC->iRc : DM_IO;

  if ((BF__GIT_OP_STATUS == pstC->eOp) && (NULL != pstC->pfStatusDone))
  {
    pstC->pfStatusDone(iRc, (DM_OK == iRc) ? &pstC->stStatus : NULL, pstC->pvUser);
  }
  else if ((BF__GIT_OP_DIFF == pstC->eOp) && (NULL != pstC->pfDiffDone))
  {
    pstC->pfDiffDone(iRc, (DM_OK == iRc) ? pstC->pcDiffOut : NULL,
                     (DM_OK == iRc) ? pstC->uDiffLen : 0u, pstC->pvUser);
  }
  else if ((BF__GIT_OP_LOG == pstC->eOp) && (NULL != pstC->pfLogDone))
  {
    pstC->pfLogDone(iRc, (DM_OK == iRc) ? pstC->astCommits : NULL,
                    (DM_OK == iRc) ? pstC->u32CommitCount : 0u, pstC->pvUser);
  }
  else if (((BF__GIT_OP_STAGE == pstC->eOp) || (BF__GIT_OP_STAGE_FILE == pstC->eOp)) &&
           (NULL != pstC->pfOpDone))
  {
    pstC->pfOpDone(iRc, pstC->pvUser);
  }

  bf_biz_tool_git_status_free(&pstC->stStatus);
  if (NULL != pstC->pcDiffOut)
  {
    dm_free_tag(pstC->pcDiffOut);
  }
  if (NULL != pstC->pcPatch)
  {
    dm_free_tag(pstC->pcPatch);
  }
  dm_free_tag(pstC);
}

int bf_biz_tool_git_status_async(dm_in const char *pcWorkDir, dm_in bf_tool_git_status_cb pfDone,
                                 dm_io void *pvUser)
{
  bf__git_async_ctx_st *pstC = NULL;

  if ((NULL == pcWorkDir) || ('\0' == pcWorkDir[0]))
  {
    return DM_INVALID;
  }
  if (DM_FALSE == bf__tool_path_is_dir(pcWorkDir))
  {
    return BF_PROC_E_BAD_CWD;
  }
  pstC = (bf__git_async_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    return DM_ALLOC;
  }
  pstC->eOp = BF__GIT_OP_STATUS;
  bf_str_copy(pstC->acWorkDir, sizeof(pstC->acWorkDir), pcWorkDir);
  pstC->pfStatusDone = pfDone;
  pstC->pvUser = pvUser;
  if (0 != dm_queue_work(dm_default_loop(), &pstC->stWork, bf__tool_git_async_worker,
                         bf__tool_git_async_after))
  {
    dm_free_tag(pstC);
    return DM_FAILD;
  }
  return DM_OK;
}

int bf_biz_tool_git_diff_ex_async(dm_in const char *pcWorkDir, dm_in const char *pcRelPathOpt,
                                  dm_in bool_t bCached, dm_in bf_tool_git_diff_cb pfDone,
                                  dm_io void *pvUser)
{
  bf__git_async_ctx_st *pstC = NULL;

  if ((NULL == pcWorkDir) || ('\0' == pcWorkDir[0]))
  {
    return DM_INVALID;
  }
  if ((NULL != pcRelPathOpt) && ('\0' != pcRelPathOpt[0]))
  {
    int iRc = bf_tool_git_validate_relpath(pcRelPathOpt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  if (DM_FALSE == bf__tool_path_is_dir(pcWorkDir))
  {
    return BF_PROC_E_BAD_CWD;
  }
  pstC = (bf__git_async_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    return DM_ALLOC;
  }
  pstC->eOp = BF__GIT_OP_DIFF;
  pstC->bCached = bCached;
  bf_str_copy(pstC->acWorkDir, sizeof(pstC->acWorkDir), pcWorkDir);
  if (NULL != pcRelPathOpt)
  {
    bf_str_copy(pstC->acRelPath, sizeof(pstC->acRelPath), pcRelPathOpt);
  }
  pstC->pfDiffDone = pfDone;
  pstC->pvUser = pvUser;
  if (0 != dm_queue_work(dm_default_loop(), &pstC->stWork, bf__tool_git_async_worker,
                         bf__tool_git_async_after))
  {
    dm_free_tag(pstC);
    return DM_FAILD;
  }
  return DM_OK;
}

int bf_biz_tool_git_log_async(dm_in const char *pcWorkDir, dm_in uint32 u32Limit,
                              dm_in bf_tool_git_log_cb pfDone, dm_io void *pvUser)
{
  bf__git_async_ctx_st *pstC = NULL;

  if ((NULL == pcWorkDir) || ('\0' == pcWorkDir[0]))
  {
    return DM_INVALID;
  }
  if (u32Limit > BF_GIT_LOG_LIMIT_MAX)
  {
    return DM_RANGE;
  }
  if (DM_FALSE == bf__tool_path_is_dir(pcWorkDir))
  {
    return BF_PROC_E_BAD_CWD;
  }
  pstC = (bf__git_async_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    return DM_ALLOC;
  }
  pstC->eOp = BF__GIT_OP_LOG;
  bf_str_copy(pstC->acWorkDir, sizeof(pstC->acWorkDir), pcWorkDir);
  pstC->u32Limit = u32Limit;
  pstC->pfLogDone = pfDone;
  pstC->pvUser = pvUser;
  if (0 != dm_queue_work(dm_default_loop(), &pstC->stWork, bf__tool_git_async_worker,
                         bf__tool_git_async_after))
  {
    dm_free_tag(pstC);
    return DM_FAILD;
  }
  return DM_OK;
}

int bf_biz_tool_git_stage_hunk_async(dm_in const char *pcWorkDir, dm_in const char *pcPatch,
                                     dm_in size_t uPatchLen, dm_in bf_tool_op_done_cb pfDone,
                                     dm_io void *pvUser)
{
  bf__git_async_ctx_st *pstC = NULL;

  if ((NULL == pcWorkDir) || ('\0' == pcWorkDir[0]) || (NULL == pcPatch) || (0u == uPatchLen))
  {
    return DM_INVALID;
  }
  if (uPatchLen > BF_GIT_MAX_OUT_BYTES)
  {
    return DM_OVERFLOW;
  }
  if (DM_FALSE == bf__tool_path_is_dir(pcWorkDir))
  {
    return BF_PROC_E_BAD_CWD;
  }
  pstC = (bf__git_async_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    return DM_ALLOC;
  }
  pstC->pcPatch = (char *)dm_malloc_tag(uPatchLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pstC->pcPatch)
  {
    dm_free_tag(pstC);
    return DM_ALLOC;
  }
  memcpy(pstC->pcPatch, pcPatch, uPatchLen);
  pstC->pcPatch[uPatchLen] = '\0';
  pstC->uPatchLen = uPatchLen;
  pstC->eOp = BF__GIT_OP_STAGE;
  bf_str_copy(pstC->acWorkDir, sizeof(pstC->acWorkDir), pcWorkDir);
  pstC->pfOpDone = pfDone;
  pstC->pvUser = pvUser;
  if (0 != dm_queue_work(dm_default_loop(), &pstC->stWork, bf__tool_git_async_worker,
                         bf__tool_git_async_after))
  {
    dm_free_tag(pstC->pcPatch);
    dm_free_tag(pstC);
    return DM_FAILD;
  }
  return DM_OK;
}

int bf_biz_tool_git_stage_file_async(dm_in const char *pcWorkDir, dm_in const char *pcRelPath,
                                     dm_in bf_tool_op_done_cb pfDone, dm_io void *pvUser)
{
  bf__git_async_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if ((NULL == pcWorkDir) || ('\0' == pcWorkDir[0]) || (NULL == pcRelPath) ||
      ('\0' == pcRelPath[0]))
  {
    return DM_INVALID;
  }
  iRc = bf_tool_git_validate_relpath(pcRelPath);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_FALSE == bf__tool_path_is_dir(pcWorkDir))
  {
    return BF_PROC_E_BAD_CWD;
  }
  pstC = (bf__git_async_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    return DM_ALLOC;
  }
  pstC->eOp = BF__GIT_OP_STAGE_FILE;
  bf_str_copy(pstC->acWorkDir, sizeof(pstC->acWorkDir), pcWorkDir);
  bf_str_copy(pstC->acRelPath, sizeof(pstC->acRelPath), pcRelPath);
  pstC->pfOpDone = pfDone;
  pstC->pvUser = pvUser;
  if (0 != dm_queue_work(dm_default_loop(), &pstC->stWork, bf__tool_git_async_worker,
                         bf__tool_git_async_after))
  {
    dm_free_tag(pstC);
    return DM_FAILD;
  }
  return DM_OK;
}

/* ============================ Git 代码审查批注 ============================ */

int bf_biz_tool_git_review_add_db(dm_in dm_db_st *pstDb, dm_in const bf_tool_review_add_st *pstReq,
                                  dm_out int64 *pi64IdOut)
{
  size_t uBodyLen = 0u;
  int64 i64Now = bf_now_utc_ms();
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstReq) || (pstReq->i64ProjID <= 0) || (pstReq->i32LineNo < 1) ||
      (NULL == pstReq->pcBody))
  {
    return DM_INVALID;
  }
  iRc = bf_tool_git_validate_relpath(pstReq->pcFilePath);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  uBodyLen = strlen(pstReq->pcBody);
  if ((0u == uBodyLen) || (uBodyLen > BF_GIT_REVIEW_BODY_MAX))
  {
    return DM_INVALID;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc =
      dm_db_prep(pstDb,
                 "INSERT INTO tool_review_comment(proj_id, file_path, line_no, body, status, "
                 "reply_note, created_ms, updated_ms) VALUES(?1, ?2, ?3, ?4, 'open', '', ?5, ?5);",
                 &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstReq->i64ProjID);
    (void)dm_db_bind_text(pstStmt, 2, pstReq->pcFilePath, -1);
    (void)dm_db_bind_int(pstStmt, 3, pstReq->i32LineNo);
    (void)dm_db_bind_text(pstStmt, 4, pstReq->pcBody, (int)uBodyLen);
    (void)dm_db_bind_int64(pstStmt, 5, i64Now);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == iRc)
  {
    int64 i64RowID = dm_db_last_rowid(pstDb);
    iRc = dm_db_commit(pstDb);
    if ((DM_OK == iRc) && (NULL != pi64IdOut))
    {
      *pi64IdOut = i64RowID;
    }
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

int bf_biz_tool_git_review_list_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                   dm_in const char *pcStatusOpt,
                                   dm_out bf_tool_review_item_st *pastOut, dm_in uint32 u32Cap,
                                   dm_out uint32 *pu32Count)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cnt = 0u;
  bool_t bFilterSt = ((NULL != pcStatusOpt) && ('\0' != pcStatusOpt[0])) ? DM_TRUE : DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64ProjID <= 0) || (NULL == pu32Count))
  {
    return DM_INVALID;
  }
  *pu32Count = 0u;

  if (DM_TRUE == bFilterSt)
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, proj_id, file_path, line_no, body, status, reply_note, "
                     "created_ms, updated_ms FROM tool_review_comment "
                     "WHERE proj_id=?1 AND status=?2 ORDER BY id DESC;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
      (void)dm_db_bind_text(pstStmt, 2, pcStatusOpt, -1);
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, proj_id, file_path, line_no, body, status, reply_note, "
                     "created_ms, updated_ms FROM tool_review_comment "
                     "WHERE proj_id=?1 ORDER BY id DESC;",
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
      bf_tool_review_item_st *pstIt = &pastOut[u32Cnt];
      memset(pstIt, 0, sizeof(*pstIt));
      pstIt->i64ID = dm_db_col_int64(pstStmt, 0);
      pstIt->i64ProjID = dm_db_col_int64(pstStmt, 1);
      bf_str_copy(pstIt->acFilePath, sizeof(pstIt->acFilePath), dm_db_col_text(pstStmt, 2));
      pstIt->i32LineNo = dm_db_col_int(pstStmt, 3);
      bf_str_copy(pstIt->acBody, sizeof(pstIt->acBody), dm_db_col_text(pstStmt, 4));
      bf_str_copy(pstIt->acStatus, sizeof(pstIt->acStatus), dm_db_col_text(pstStmt, 5));
      bf_str_copy(pstIt->acReplyNote, sizeof(pstIt->acReplyNote), dm_db_col_text(pstStmt, 6));
      pstIt->i64CreatedMs = dm_db_col_int64(pstStmt, 7);
      pstIt->i64UpdatedMs = dm_db_col_int64(pstStmt, 8);
    }
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  *pu32Count = ((NULL != pastOut) && (u32Cnt > u32Cap)) ? u32Cap : u32Cnt;
  return DM_OK;
}

int bf_biz_tool_git_review_resolve_db(dm_in dm_db_st *pstDb, dm_in int64 i64CommentID,
                                      dm_in const char *pcReplyNote)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iChanged = 0;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64CommentID <= 0))
  {
    return DM_INVALID;
  }
  if (NULL == pcReplyNote)
  {
    pcReplyNote = "";
  }
  if (strlen(pcReplyNote) > BF_GIT_REVIEW_BODY_MAX)
  {
    return DM_OVERFLOW;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE tool_review_comment SET status='resolved', reply_note=?1, updated_ms=?2 "
                   "WHERE id=?3;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pcReplyNote, -1);
    (void)dm_db_bind_int64(pstStmt, 2, i64Now);
    (void)dm_db_bind_int64(pstStmt, 3, i64CommentID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == iRc)
  {
    iChanged = dm_db_changes(pstDb);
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
  return (iChanged > 0) ? DM_OK : DM_NOT_FOUND;
}
