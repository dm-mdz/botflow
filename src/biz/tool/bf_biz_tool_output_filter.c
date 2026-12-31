/**
 ******************************************************************************
 * @file    bf_biz_tool_output_filter.c
 * @brief   BF-549 改动 6：大工具输出极简治噪（Head + 首错锚定 + Tail + 临时文件指针）
 *          与纯 DM 原语溢出文件生命周期清理（0 OS 宏、0 malloc、0 周期任务）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.outf"

#include "bf_biz_tool_output_filter.h"
#include "bf_biz_tool_priv.h"

#include <dm/fs_util.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>
#include <dm/utf8.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32 g_u32SpillSeq = 0u;
static uint32 g_u32SpillWritesSinceSweep = 0u;
static int64 g_i64LastSpillSweepMs = 0;

/* ============================ UTF-8 与字节扫描工具 ============================ */

static size_t bf__outf_utf8_floor(dm_in const char *pcStr, dm_in size_t uMaxLen)
{
  return dm_utf8_safe_len(pcStr, uMaxLen, uMaxLen);
}

static size_t bf__outf_utf8_ceil(dm_in const char *pcStr, dm_in size_t uTotal, dm_in size_t uOff)
{
  size_t uPos = uOff;
  size_t uStep = 0u;

  if ((NULL == pcStr) || (uPos >= uTotal))
  {
    return (uPos > uTotal) ? uTotal : uPos;
  }
  while ((uPos < uTotal) &&
         (DM_OK != dm_utf8_decode_one(pcStr + uPos, uTotal - uPos, NULL, &uStep)))
  {
    uPos++;
  }
  (void)uStep;
  return uPos;
}

static const char *bf__outf_find_mem(dm_in const char *pcHay, dm_in size_t uHayLen,
                                     dm_in const char *pcNeedle)
{
  size_t uNLen = strlen(pcNeedle);
  size_t uI = 0u;

  if ((0u == uNLen) || (uNLen > uHayLen))
  {
    return NULL;
  }
  for (uI = 0u; (uI + uNLen) <= uHayLen; uI++)
  {
    if ((pcHay[uI] == pcNeedle[0]) && (0 == memcmp(pcHay + uI, pcNeedle, uNLen)))
    {
      return pcHay + uI;
    }
  }
  return NULL;
}

static bool_t bf__outf_probe_is_diff(dm_in const char *pcRaw, dm_in size_t uRawLen)
{
  size_t uProbe = (uRawLen < BF_TOOL_OUT_DIFF_PROBE_BYTES) ? uRawLen : BF_TOOL_OUT_DIFF_PROBE_BYTES;
  const char *pcM = NULL;

  if ((NULL == pcRaw) || (0u == uProbe))
  {
    return DM_FALSE;
  }
  if (NULL != bf__outf_find_mem(pcRaw, uProbe, "diff --git "))
  {
    if ((NULL != bf__outf_find_mem(pcRaw, uProbe, "@@ -")) ||
        (NULL != bf__outf_find_mem(pcRaw, uProbe, "--- a/")) ||
        (NULL != bf__outf_find_mem(pcRaw, uProbe, "rename from ")) ||
        (NULL != bf__outf_find_mem(pcRaw, uProbe, "Binary files ")))
    {
      return DM_TRUE;
    }
  }
  if ((uProbe >= 4u) && (0 == memcmp(pcRaw, "--- ", 4u)))
  {
    pcM = pcRaw;
  }
  else
  {
    pcM = bf__outf_find_mem(pcRaw, uProbe, "\n--- ");
  }
  if (NULL != pcM)
  {
    size_t uOff1 = (size_t)(pcM - pcRaw) + 4u;
    const char *pcP =
        (uOff1 < uProbe) ? bf__outf_find_mem(pcRaw + uOff1, uProbe - uOff1, "\n+++ ") : NULL;
    if (NULL != pcP)
    {
      size_t uOff2 = (size_t)(pcP - pcRaw) + 5u;
      if ((uOff2 < uProbe) && (NULL != bf__outf_find_mem(pcRaw + uOff2, uProbe - uOff2, "\n@@ -")))
      {
        return DM_TRUE;
      }
    }
  }
  return DM_FALSE;
}

static uint8 bf__outf_line_err_priority(dm_in const char *pcLine, dm_in size_t uLen)
{
  static const char *const s_apcFalsePos[] = {"0 errors",  "0 error(",  "0 failed",
                                              "errors: 0", "failed: 0", "failures: 0"};
  static const char *const s_apcP1[] = {"error:",
                                        "fatal error:",
                                        "ERROR:",
                                        "undefined reference to",
                                        "ld: symbol(s) not found",
                                        "CMake Error",
                                        "FAILED",
                                        "[  FAILED  ]",
                                        "FAIL:",
                                        "FAIL  ",
                                        "...***Failed",
                                        "***Exception:",
                                        "Assertion ",
                                        "ASSERT_",
                                        "AssertionError",
                                        "AssertionError:",
                                        "Expected",
                                        "error TS",
                                        "Some tests failed",
                                        "Target of URI doesn't exist",
                                        "The getter '",
                                        "BUILD FAILED",
                                        "panic:",
                                        "Segmentation fault",
                                        "AddressSanitizer",
                                        "LeakSanitizer",
                                        "UndefinedBehaviorSanitizer",
                                        "Traceback (most recent call last):"};
  static const char *const s_apcP2[] = {"Error:", "Exception:", "errno=", "exited with code",
                                        "Command failed"};
  size_t uI = 0u;

  if ((NULL == pcLine) || (0u == uLen))
  {
    return 0u;
  }
  for (uI = 0u; uI < ARRAY_SIZE(s_apcFalsePos); uI++)
  {
    if (DM_TRUE == bf__tool_icontains_n(pcLine, uLen, s_apcFalsePos[uI]))
    {
      return 0u;
    }
  }
  for (uI = 0u; uI < ARRAY_SIZE(s_apcP1); uI++)
  {
    if (NULL != bf__outf_find_mem(pcLine, uLen, s_apcP1[uI]))
    {
      return 1u;
    }
  }
  for (uI = 0u; uI < ARRAY_SIZE(s_apcP2); uI++)
  {
    if (NULL != bf__outf_find_mem(pcLine, uLen, s_apcP2[uI]))
    {
      return 2u;
    }
  }
  return 0u;
}

static size_t bf__outf_count_lines(dm_in const char *pcRaw, dm_in size_t uRawLen)
{
  size_t uLines = 0u;
  size_t uI = 0u;

  if ((NULL == pcRaw) || (0u == uRawLen))
  {
    return 0u;
  }
  uLines = 1u;
  for (uI = 0u; uI < uRawLen; uI++)
  {
    if (('\n' == pcRaw[uI]) && ((uI + 1u) < uRawLen))
    {
      uLines++;
    }
  }
  return uLines;
}

/* ============================ 溢出目录落盘与惰性清理 ============================ */

typedef struct bf__spill_entry
{
  char acPath[640];
  int64 i64MtimeMs;
  uint64 u64Size;
} bf__spill_entry_st;

static int bf__spill_cmp_mtime(dm_in const void *pvA, dm_in const void *pvB)
{
  const bf__spill_entry_st *pstA = (const bf__spill_entry_st *)pvA;
  const bf__spill_entry_st *pstB = (const bf__spill_entry_st *)pvB;
  if (pstA->i64MtimeMs < pstB->i64MtimeMs)
  {
    return -1;
  }
  if (pstA->i64MtimeMs > pstB->i64MtimeMs)
  {
    return 1;
  }
  return strcmp(pstA->acPath, pstB->acPath);
}

static void bf__spill_unlink(dm_in const char *pcPath)
{
  dm_fs_st stRm;
  memset(&stRm, 0, sizeof(stRm));
  (void)dm_fs_unlink(NULL, &stRm, pcPath, NULL);
  dm_fs_req_cleanup(&stRm);
}

static uint32 bf__spill_scan_bot_dir(dm_in const char *pcBotDir, dm_in int64 i64CutoffMs,
                                     dm_io bf__spill_entry_st **ppAll, dm_io uint32 *puAllCnt,
                                     dm_io uint32 *puAllCap, dm_io uint64 *puTotalBytes)
{
  dm_fs_st stScan;
  dm_dirent_st stEnt;
  bf__spill_entry_st *pstBot = NULL;
  uint32 uBotCnt = 0u;
  uint32 uBotCap = 0u;
  uint32 uRemoved = 0u;
  uint32 uI = 0u;

  memset(&stScan, 0, sizeof(stScan));
  if (dm_fs_scandir(NULL, &stScan, pcBotDir, 0, NULL) < 0)
  {
    dm_fs_req_cleanup(&stScan);
    return 0u;
  }
  while (DM_EOF != dm_fs_scandir_next(&stScan, &stEnt))
  {
    char acFile[640];
    dm_fs_st stStat;
    int64 i64MtimeMs = 0;
    uint64 u64Sz = 0u;
    int iN = 0;

    if ((NULL == stEnt.name) || (0 != strncmp(stEnt.name, "out_", 4u)))
    {
      continue;
    }
    iN = snprintf(acFile, sizeof(acFile), "%s/%s", pcBotDir, stEnt.name);
    if ((iN <= 0) || ((size_t)iN >= sizeof(acFile)))
    {
      continue;
    }
    memset(&stStat, 0, sizeof(stStat));
    if (0 != dm_fs_stat(NULL, &stStat, acFile, NULL))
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
    u64Sz = (uint64)dm_fs_get_statbuf(&stStat)->st_size;
    dm_fs_req_cleanup(&stStat);

    if ((i64CutoffMs > 0) && (i64MtimeMs < i64CutoffMs))
    {
      bf__spill_unlink(acFile);
      uRemoved++;
      continue;
    }
    if (uBotCnt >= uBotCap)
    {
      uint32 uNewCap = (0u == uBotCap) ? 64u : (uBotCap * 2u);
      bf__spill_entry_st *pstNew =
          (NULL != pstBot)
              ? (bf__spill_entry_st *)dm_realloc_tag(pstBot, (size_t)uNewCap * sizeof(*pstNew))
              : (bf__spill_entry_st *)dm_malloc_tag((size_t)uNewCap * sizeof(*pstNew),
                                                    DM_MEM_TAG_SCENARIO);
      if (NULL == pstNew)
      {
        continue;
      }
      pstBot = pstNew;
      uBotCap = uNewCap;
    }
    bf_str_copy(pstBot[uBotCnt].acPath, sizeof(pstBot[uBotCnt].acPath), acFile);
    pstBot[uBotCnt].i64MtimeMs = i64MtimeMs;
    pstBot[uBotCnt].u64Size = u64Sz;
    uBotCnt++;
  }
  dm_fs_req_cleanup(&stScan);

  if (uBotCnt > BF_TOOL_OUT_SPILL_MAX_FILES_BOT)
  {
    qsort(pstBot, uBotCnt, sizeof(*pstBot), bf__spill_cmp_mtime);
    for (uI = 0u; uI < (uBotCnt - BF_TOOL_OUT_SPILL_MAX_FILES_BOT); uI++)
    {
      bf__spill_unlink(pstBot[uI].acPath);
      uRemoved++;
    }
  }
  for (uI = (uBotCnt > BF_TOOL_OUT_SPILL_MAX_FILES_BOT)
                ? (uBotCnt - BF_TOOL_OUT_SPILL_MAX_FILES_BOT)
                : 0u;
       uI < uBotCnt; uI++)
  {
    if (*puAllCnt >= *puAllCap)
    {
      uint32 uNewCap = (0u == *puAllCap) ? 128u : (*puAllCap * 2u);
      bf__spill_entry_st *pstNew =
          (NULL != *ppAll)
              ? (bf__spill_entry_st *)dm_realloc_tag(*ppAll, (size_t)uNewCap * sizeof(*pstNew))
              : (bf__spill_entry_st *)dm_malloc_tag((size_t)uNewCap * sizeof(*pstNew),
                                                    DM_MEM_TAG_SCENARIO);
      if (NULL == pstNew)
      {
        break;
      }
      *ppAll = pstNew;
      *puAllCap = uNewCap;
    }
    (*ppAll)[(*puAllCnt)++] = pstBot[uI];
    *puTotalBytes += pstBot[uI].u64Size;
  }
  if (NULL != pstBot)
  {
    dm_free_tag(pstBot);
  }
  return uRemoved;
}

uint32 bf_tool_output_spill_cleanup(dm_in const char *pcBaseDirOpt, dm_in int64 i64NowMsOpt,
                                    dm_in int64 i64TtlMsOpt)
{
  char acBase[560];
  dm_fs_st stProjScan;
  dm_dirent_st stProjEnt;
  bf__spill_entry_st *pstAll = NULL;
  uint32 uAllCnt = 0u;
  uint32 uAllCap = 0u;
  uint64 u64TotalBytes = 0u;
  uint32 uRemoved = 0u;
  int64 i64Now = (i64NowMsOpt > 0) ? i64NowMsOpt : bf_now_utc_ms();
  int64 i64Ttl = (i64TtlMsOpt > 0) ? i64TtlMsOpt : BF_TOOL_OUT_SPILL_TTL_MS;
  int64 i64Cutoff = (i64Now > i64Ttl) ? (i64Now - i64Ttl) : 0;

  if ((NULL != pcBaseDirOpt) && ('\0' != pcBaseDirOpt[0]))
  {
    bf_str_copy(acBase, sizeof(acBase), pcBaseDirOpt);
  }
  else if ('\0' != g_stBizTool.acDataDir[0])
  {
    int iBaseN = snprintf(acBase, sizeof(acBase), "%s/tmp/tool_out", g_stBizTool.acDataDir);
    if ((iBaseN < 0) || ((size_t)iBaseN >= sizeof(acBase)))
    {
      return 0u;
    }
  }
  else
  {
    return 0u;
  }
  if (DM_FALSE == bf__tool_path_is_dir(acBase))
  {
    return 0u;
  }
  memset(&stProjScan, 0, sizeof(stProjScan));
  if (dm_fs_scandir(NULL, &stProjScan, acBase, 0, NULL) < 0)
  {
    dm_fs_req_cleanup(&stProjScan);
    return 0u;
  }
  while (DM_EOF != dm_fs_scandir_next(&stProjScan, &stProjEnt))
  {
    char acProjDir[600];
    dm_fs_st stBotScan;
    dm_dirent_st stBotEnt;
    if ((NULL == stProjEnt.name) || ('p' != stProjEnt.name[0]))
    {
      continue;
    }
    int iProjN = snprintf(acProjDir, sizeof(acProjDir), "%s/%s", acBase, stProjEnt.name);
    if ((iProjN < 0) || ((size_t)iProjN >= sizeof(acProjDir)))
    {
      continue;
    }
    memset(&stBotScan, 0, sizeof(stBotScan));
    if (dm_fs_scandir(NULL, &stBotScan, acProjDir, 0, NULL) < 0)
    {
      dm_fs_req_cleanup(&stBotScan);
      continue;
    }
    while (DM_EOF != dm_fs_scandir_next(&stBotScan, &stBotEnt))
    {
      char acBotDir[620];
      if ((NULL == stBotEnt.name) || ('b' != stBotEnt.name[0]))
      {
        continue;
      }
      int iBotN = snprintf(acBotDir, sizeof(acBotDir), "%s/%s", acProjDir, stBotEnt.name);
      if ((iBotN < 0) || ((size_t)iBotN >= sizeof(acBotDir)))
      {
        continue;
      }
      uRemoved +=
          bf__spill_scan_bot_dir(acBotDir, i64Cutoff, &pstAll, &uAllCnt, &uAllCap, &u64TotalBytes);
    }
    dm_fs_req_cleanup(&stBotScan);
  }
  dm_fs_req_cleanup(&stProjScan);

  if ((u64TotalBytes > BF_TOOL_OUT_SPILL_MAX_TOTAL_BYTES) && (uAllCnt > 0u))
  {
    uint32 uI = 0u;
    qsort(pstAll, uAllCnt, sizeof(*pstAll), bf__spill_cmp_mtime);
    for (uI = 0u; (uI < uAllCnt) && (u64TotalBytes > BF_TOOL_OUT_SPILL_HYSTERESIS_BYTES); uI++)
    {
      bf__spill_unlink(pstAll[uI].acPath);
      u64TotalBytes =
          (u64TotalBytes >= pstAll[uI].u64Size) ? (u64TotalBytes - pstAll[uI].u64Size) : 0u;
      uRemoved++;
    }
  }
  if (NULL != pstAll)
  {
    dm_free_tag(pstAll);
  }
  g_i64LastSpillSweepMs = i64Now;
  g_u32SpillWritesSinceSweep = 0u;
  return uRemoved;
}

static bool_t bf__outf_write_spill(dm_in const bf_tool_out_filter_req_st *pstReq,
                                   dm_out bf_tool_out_filter_res_st *pstOut)
{
  char acBase[560];
  char acDir[620];
  const char *pcKind = (BF_TOOL_OUT_BROWSER_CDP == pstReq->eKind) ? "cdp" : "term";
  const char *pcExt = (BF_TOOL_OUT_BROWSER_CDP == pstReq->eKind) ? "json" : "log";
  int64 i64Now = bf_now_utc_ms();
  size_t uWriteLen = pstReq->uRawLen;
  uint32 u32Seq = 0u;
  int iN = 0;

  if ((NULL != pstReq->pcSpillDirOpt) && ('\0' != pstReq->pcSpillDirOpt[0]))
  {
    bf_str_copy(acBase, sizeof(acBase), pstReq->pcSpillDirOpt);
  }
  else if ('\0' != g_stBizTool.acDataDir[0])
  {
    iN = snprintf(acBase, sizeof(acBase), "%s/tmp/tool_out", g_stBizTool.acDataDir);
    if ((iN < 0) || ((size_t)iN >= sizeof(acBase)))
    {
      bf_str_copy(pstOut->acSpillPath, sizeof(pstOut->acSpillPath), "(spill_write_failed)");
      return DM_FALSE;
    }
  }
  else
  {
    bf_str_copy(pstOut->acSpillPath, sizeof(pstOut->acSpillPath), "(spill_write_failed)");
    return DM_FALSE;
  }
  iN = snprintf(acDir, sizeof(acDir), "%s/p%lld/b%lld", acBase,
                (long long)((pstReq->i64ProjID > 0) ? pstReq->i64ProjID : 0),
                (long long)((pstReq->i64BotID > 0) ? pstReq->i64BotID : 0));
  if ((iN < 0) || ((size_t)iN >= sizeof(acDir)))
  {
    bf_str_copy(pstOut->acSpillPath, sizeof(pstOut->acSpillPath), "(spill_write_failed)");
    return DM_FALSE;
  }
  if (DM_OK != dm_fs_mkdir_p(acDir, 0700))
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "TOOL_SPILL_MKDIR_FAIL"}), "dir=%s", acDir);
    bf_str_copy(pstOut->acSpillPath, sizeof(pstOut->acSpillPath), "(spill_write_failed)");
    return DM_FALSE;
  }
  u32Seq = ++g_u32SpillSeq;
  iN = snprintf(pstOut->acSpillPath, sizeof(pstOut->acSpillPath), "%s/out_%lld_%04u_%s.%s", acDir,
                (long long)i64Now, (unsigned)(u32Seq % 10000u), pcKind, pcExt);
  if ((iN < 0) || ((size_t)iN >= sizeof(pstOut->acSpillPath)))
  {
    bf_str_copy(pstOut->acSpillPath, sizeof(pstOut->acSpillPath), "(spill_write_failed)");
    return DM_FALSE;
  }
  if (uWriteLen > BF_TOOL_OUT_SPILL_MAX_BYTES)
  {
    uWriteLen = bf__outf_utf8_floor(pstReq->pcRaw, BF_TOOL_OUT_SPILL_MAX_BYTES);
    pstOut->bSpillTruncated = DM_TRUE;
  }
  if (DM_OK != dm_fs_write_atomic(pstOut->acSpillPath, pstReq->pcRaw, uWriteLen, 0600))
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "TOOL_SPILL_WRITE_FAIL"}), "path=%s",
                pstOut->acSpillPath);
    bf_str_copy(pstOut->acSpillPath, sizeof(pstOut->acSpillPath), "(spill_write_failed)");
    return DM_FALSE;
  }
  pstOut->bSpillSaved = DM_TRUE;
  g_u32SpillWritesSinceSweep++;
  if ((g_u32SpillWritesSinceSweep >= 8u) || ((i64Now - g_i64LastSpillSweepMs) >= 300000LL))
  {
    (void)bf_tool_output_spill_cleanup(acBase, i64Now, BF_TOOL_OUT_SPILL_TTL_MS);
  }
  return DM_TRUE;
}

/* ============================ 模板组装：Mode C / Diff Overflow / Mode A+B
 * ============================ */

static int bf__outf_append_cstr(dm_io bf__tool_buf_st *pstB, dm_in const char *pcStr)
{
  return bf__tool_buf_append(pstB, pcStr, (NULL != pcStr) ? strlen(pcStr) : 0u);
}

static int bf__outf_finish_buf(dm_io bf__tool_buf_st *pstB,
                               dm_out bf_tool_out_filter_res_st *pstOut)
{
  static const char s_acEnd[] = "\n[/TOOL_OUTPUT_FILTERED]";
  size_t uEndLen = sizeof(s_acEnd) - 1u;
  size_t uMaxBody = BF_TOOL_OUT_VIEW_MAX_BYTES - uEndLen;
  int iRc = DM_OK;

  if (pstB->uLen > uMaxBody)
  {
    pstB->uLen = bf__outf_utf8_floor(pstB->pcData, uMaxBody);
  }
  iRc = bf__tool_buf_append(pstB, s_acEnd, uEndLen);
  if (DM_OK != iRc)
  {
    if (NULL != pstB->pcData)
    {
      dm_free_tag(pstB->pcData);
    }
    return iRc;
  }
  pstOut->pcFilteredText = pstB->pcData;
  pstOut->uFilteredLen = pstB->uLen;
  return DM_OK;
}

static int bf__outf_build_header(dm_io bf__tool_buf_st *pstB,
                                 dm_in const bf_tool_out_filter_req_st *pstReq,
                                 dm_in const bf_tool_out_filter_res_st *pstOut,
                                 dm_in const char *pcHint)
{
  char acHdr[1024];
  char acExit[32];
  const char *pcTool = (NULL != pstReq->pcToolName) ? pstReq->pcToolName : "tool";

  if (DM_TRUE == pstReq->bHasExitCode)
  {
    (void)snprintf(acExit, sizeof(acExit), "%d", (int)pstReq->i32ExitCode);
  }
  else
  {
    bf_str_copy(acExit, sizeof(acExit), "unknown");
  }
  (void)snprintf(acHdr, sizeof(acHdr),
                 "[TOOL_OUTPUT_FILTERED]\n"
                 "tool: %s | exit_code: %s | total_lines: %zu | total_bytes: %zu\n"
                 "omitted_lines: %zu | omitted_bytes: %zu | first_error_line: %zu%s%s\n"
                 "full_output_file: %s\n"
                 "hint: %s\n",
                 pcTool, acExit, pstOut->uTotalLines, pstOut->uTotalBytes, pstOut->uOmittedLines,
                 pstOut->uOmittedBytes, pstOut->uFirstErrorLine,
                 (DM_TRUE == pstOut->bDiffExemptOverflow) ? " | diff_exempt_overflow: true" : "",
                 (DM_TRUE == pstOut->bSpillTruncated) ? " | spill_truncated: true" : "",
                 pstOut->acSpillPath, pcHint);
  return bf__outf_append_cstr(pstB, acHdr);
}

static int bf__outf_build_diff_overflow(dm_in const bf_tool_out_filter_req_st *pstReq,
                                        dm_io bf_tool_out_filter_res_st *pstOut)
{
  bf__tool_buf_st stB;
  size_t uHeadCap = 7168u;
  size_t uHeadLen = 0u;
  int iRc = DM_OK;

  memset(&stB, 0, sizeof(stB));
  pstOut->bFiltered = DM_TRUE;
  pstOut->bDiffExemptOverflow = DM_TRUE;
  (void)bf__outf_write_spill(pstReq, pstOut);
  uHeadLen =
      (pstReq->uRawLen < uHeadCap) ? pstReq->uRawLen : bf__outf_utf8_floor(pstReq->pcRaw, uHeadCap);
  pstOut->uOmittedBytes = (pstReq->uRawLen > uHeadLen) ? (pstReq->uRawLen - uHeadLen) : 0u;
  iRc = bf__outf_build_header(&stB, pstReq, pstOut,
                              "Diff exceeded 128 KiB pass-through cap. Full diff was saved to "
                              "full_output_file; read hunks directly from that file.");
  if (DM_OK == iRc)
  {
    iRc = bf__outf_append_cstr(&stB, "--- DIFF_HEAD ---\n");
  }
  if ((DM_OK == iRc) && (uHeadLen > 0u))
  {
    iRc = bf__tool_buf_append(&stB, pstReq->pcRaw, uHeadLen);
  }
  if (DM_OK != iRc)
  {
    dm_free_tag(stB.pcData);
    return iRc;
  }
  return bf__outf_finish_buf(&stB, pstOut);
}

static int bf__outf_build_mode_c(dm_in const bf_tool_out_filter_req_st *pstReq,
                                 dm_io bf_tool_out_filter_res_st *pstOut)
{
  static const char *const s_apcJsonErrs[] = {"\"error\":{", "\"error\":\"",
                                              "\"exceptionDetails\":", "\"isError\":true"};
  bf__tool_buf_st stB;
  size_t uHeadLen =
      bf__outf_utf8_floor(pstReq->pcRaw, (pstReq->uRawLen < 2048u) ? pstReq->uRawLen : 2048u);
  size_t uTailStart = (pstReq->uRawLen > 2048u) ? bf__outf_utf8_ceil(pstReq->pcRaw, pstReq->uRawLen,
                                                                     pstReq->uRawLen - 2048u)
                                                : 0u;
  const char *pcErrHit = NULL;
  size_t uErrStart = 0u;
  size_t uErrEnd = 0u;
  size_t uShownBytes = 0u;
  size_t uI = 0u;
  int iRc = DM_OK;

  memset(&stB, 0, sizeof(stB));
  pstOut->bFiltered = DM_TRUE;
  (void)bf__outf_write_spill(pstReq, pstOut);
  for (uI = 0u; uI < ARRAY_SIZE(s_apcJsonErrs); uI++)
  {
    const char *pcFound = bf__outf_find_mem(pstReq->pcRaw, pstReq->uRawLen, s_apcJsonErrs[uI]);
    if ((NULL != pcFound) && ((NULL == pcErrHit) || (pcFound < pcErrHit)))
    {
      pcErrHit = pcFound;
    }
  }
  if (NULL != pcErrHit)
  {
    size_t uHitOff = (size_t)(pcErrHit - pstReq->pcRaw);
    pstOut->bHasErrorAnchor = DM_TRUE;
    pstOut->uFirstErrorLine = 1u;
    uErrStart =
        (uHitOff > 256u) ? bf__outf_utf8_ceil(pstReq->pcRaw, pstReq->uRawLen, uHitOff - 256u) : 0u;
    uErrEnd = ((uHitOff + 1792u) < pstReq->uRawLen) ? (uHitOff + 1792u) : pstReq->uRawLen;
    if ((uErrEnd - uErrStart) > 2048u)
    {
      uErrEnd = uErrStart + 2048u;
    }
    uErrEnd = bf__outf_utf8_floor(pstReq->pcRaw, uErrEnd);
    if (uErrStart < uHeadLen)
    {
      uErrStart = uHeadLen;
    }
    if (uErrEnd > uTailStart)
    {
      uErrEnd = uTailStart;
    }
  }
  uShownBytes = uHeadLen + ((uTailStart < pstReq->uRawLen) ? (pstReq->uRawLen - uTailStart) : 0u) +
                ((uErrEnd > uErrStart) ? (uErrEnd - uErrStart) : 0u);
  pstOut->uOmittedBytes = (pstReq->uRawLen > uShownBytes) ? (pstReq->uRawLen - uShownBytes) : 0u;
  iRc = bf__outf_build_header(&stB, pstReq, pstOut,
                              "Output was condensed to Head + Error-Excerpt + Tail. Read "
                              "full_output_file if you need omitted context.");
  if (DM_OK == iRc)
  {
    iRc = bf__outf_append_cstr(&stB, "--- HEAD ---\n");
  }
  if (DM_OK == iRc)
  {
    iRc = bf__tool_buf_append(&stB, pstReq->pcRaw, uHeadLen);
  }
  if ((DM_OK == iRc) && (uErrEnd > uErrStart))
  {
    iRc = bf__outf_append_cstr(&stB, "\n--- FIRST_ERROR_EXCERPT ---\n");
    if (DM_OK == iRc)
    {
      iRc = bf__tool_buf_append(&stB, pstReq->pcRaw + uErrStart, uErrEnd - uErrStart);
    }
  }
  if ((DM_OK == iRc) && (uTailStart < pstReq->uRawLen))
  {
    iRc = bf__outf_append_cstr(&stB, "\n--- TAIL ---\n");
    if (DM_OK == iRc)
    {
      iRc = bf__tool_buf_append(&stB, pstReq->pcRaw + uTailStart, pstReq->uRawLen - uTailStart);
    }
  }
  if (DM_OK != iRc)
  {
    dm_free_tag(stB.pcData);
    return iRc;
  }
  return bf__outf_finish_buf(&stB, pstOut);
}

typedef struct bf__err_anchor_scan
{
  size_t uTotalLines;
  size_t uHeadEndLine;
  size_t uHeadEndOff;
  size_t auPreRingOff[11];
  size_t uRingCount;
  bool_t bHasP1;
  bool_t bHasP2;
  size_t uErrLine;
  size_t uErrWinStartLine;
  size_t uErrWinStartOff;
  size_t uErrWinEndLine;
  size_t uErrWinEndOff;
  size_t uTailStartLine;
  size_t uTailStartOff;
} bf__err_anchor_scan_st;

static void bf__outf_scan_forward(dm_in const bf_tool_out_filter_req_st *pstReq,
                                  dm_out bf__err_anchor_scan_st *pstS)
{
  size_t uOff = 0u;
  size_t uLineNo = 0u;
  bool_t bWantP2 =
      ((DM_TRUE == pstReq->bHasExitCode) && (0 != pstReq->i32ExitCode)) ? DM_TRUE : DM_FALSE;

  memset(pstS, 0, sizeof(*pstS));
  while (uOff < pstReq->uRawLen)
  {
    size_t uStart = uOff;
    size_t uEnd = uOff;
    size_t uContentLen = 0u;
    uint8 u8Pri = 0u;

    while ((uEnd < pstReq->uRawLen) && ('\n' != pstReq->pcRaw[uEnd]))
    {
      uEnd++;
    }
    uContentLen = uEnd - uStart;
    if ((uEnd < pstReq->uRawLen) && ('\n' == pstReq->pcRaw[uEnd]))
    {
      uEnd++;
    }
    uLineNo++;
    if (DM_FALSE == pstS->bHasP1)
    {
      u8Pri = bf__outf_line_err_priority(pstReq->pcRaw + uStart, uContentLen);
      if ((1u == u8Pri) || ((2u == u8Pri) && (DM_TRUE == bWantP2) && (DM_FALSE == pstS->bHasP2)))
      {
        size_t uBack = (pstS->uRingCount < 10u) ? pstS->uRingCount : 10u;
        size_t uBackIdx = (pstS->uRingCount - uBack) % 11u;
        pstS->bHasP1 = (1u == u8Pri) ? DM_TRUE : DM_FALSE;
        pstS->bHasP2 = (2u == u8Pri) ? DM_TRUE : pstS->bHasP2;
        pstS->uErrLine = uLineNo;
        pstS->uErrWinStartLine = uLineNo - uBack;
        pstS->uErrWinStartOff = (0u == uBack) ? uStart : pstS->auPreRingOff[uBackIdx];
        pstS->uErrWinEndLine = uLineNo;
        pstS->uErrWinEndOff = uEnd;
      }
    }
    if ((pstS->uErrLine > 0u) && (uLineNo > pstS->uErrLine) &&
        (uLineNo <= (pstS->uErrLine + 30u)) && ((uEnd - pstS->uErrWinStartOff) <= 3072u))
    {
      pstS->uErrWinEndLine = uLineNo;
      pstS->uErrWinEndOff = uEnd;
    }
    pstS->auPreRingOff[pstS->uRingCount % 11u] = uStart;
    pstS->uRingCount++;
    uOff = uEnd;
  }
  pstS->uTotalLines = uLineNo;
}

static void bf__outf_compute_head_tail(dm_in const bf_tool_out_filter_req_st *pstReq,
                                       dm_in size_t uHeadMaxLines, dm_in size_t uHeadMaxBytes,
                                       dm_in size_t uTailMaxLines, dm_in size_t uTailMaxBytes,
                                       dm_io bf__err_anchor_scan_st *pstS)
{
  size_t uOff = 0u;
  size_t uLine = 0u;
  size_t uTailLines = 0u;
  size_t uRev = pstReq->uRawLen;

  pstS->uHeadEndLine = 0u;
  pstS->uHeadEndOff = 0u;
  while ((uOff < pstReq->uRawLen) && (uLine < uHeadMaxLines))
  {
    size_t uEnd = uOff;
    while ((uEnd < pstReq->uRawLen) && ('\n' != pstReq->pcRaw[uEnd]))
    {
      uEnd++;
    }
    if ((uEnd < pstReq->uRawLen) && ('\n' == pstReq->pcRaw[uEnd]))
    {
      uEnd++;
    }
    if ((uEnd > uHeadMaxBytes) && (uLine > 0u))
    {
      break;
    }
    if (uEnd > uHeadMaxBytes)
    {
      uEnd = bf__outf_utf8_floor(pstReq->pcRaw, uHeadMaxBytes);
    }
    uLine++;
    pstS->uHeadEndLine = uLine;
    pstS->uHeadEndOff = uEnd;
    uOff = uEnd;
    if (uEnd >= uHeadMaxBytes)
    {
      break;
    }
  }

  if ((uRev > 0u) && ('\n' == pstReq->pcRaw[uRev - 1u]))
  {
    uRev--;
  }
  while ((uRev > 0u) && (uTailLines < uTailMaxLines))
  {
    size_t uPrev = uRev;
    while ((uPrev > 0u) && ('\n' != pstReq->pcRaw[uPrev - 1u]))
    {
      uPrev--;
    }
    if (((pstReq->uRawLen - uPrev) > uTailMaxBytes) && (uTailLines > 0u))
    {
      break;
    }
    uRev = uPrev;
    uTailLines++;
    if ((pstReq->uRawLen - uRev) >= uTailMaxBytes)
    {
      uRev = bf__outf_utf8_ceil(pstReq->pcRaw, pstReq->uRawLen, pstReq->uRawLen - uTailMaxBytes);
      break;
    }
    if (uRev > 0u)
    {
      uRev--;
    }
  }
  pstS->uTailStartOff = (uTailLines > 0u) ? uRev : pstReq->uRawLen;
  pstS->uTailStartLine =
      (pstS->uTotalLines >= uTailLines) ? (pstS->uTotalLines - uTailLines + 1u) : 1u;
}

static int bf__outf_build_lines(dm_in const bf_tool_out_filter_req_st *pstReq,
                                dm_io bf_tool_out_filter_res_st *pstOut)
{
  bf__err_anchor_scan_st stS;
  bf__tool_buf_st stB;
  bool_t bModeB = DM_FALSE;
  bool_t bShowErr = DM_FALSE;
  size_t uShownLines = 0u;
  size_t uShownBytes = 0u;
  char acSec[128];
  int iRc = DM_OK;

  memset(&stB, 0, sizeof(stB));
  bf__outf_scan_forward(pstReq, &stS);
  pstOut->bFiltered = DM_TRUE;
  pstOut->uTotalLines = stS.uTotalLines;
  (void)bf__outf_write_spill(pstReq, pstOut);

  bModeB =
      (((DM_TRUE == pstReq->bHasExitCode) && (0 != pstReq->i32ExitCode)) || (DM_TRUE == stS.bHasP1))
          ? DM_TRUE
          : DM_FALSE;
  if ((DM_TRUE == bModeB) && (stS.uErrLine > 0u))
  {
    pstOut->bHasErrorAnchor = DM_TRUE;
    pstOut->uFirstErrorLine = stS.uErrLine;
    bf__outf_compute_head_tail(pstReq, 20u, 1536u, 35u, 2560u, &stS);
    if ((stS.uErrWinStartOff >= stS.uHeadEndOff) && (stS.uErrWinStartOff < stS.uTailStartOff))
    {
      bShowErr = DM_TRUE;
      if (stS.uErrWinEndOff > stS.uTailStartOff)
      {
        stS.uErrWinEndOff = stS.uTailStartOff;
        if (stS.uErrWinEndLine >= stS.uTailStartLine)
        {
          stS.uErrWinEndLine = (stS.uTailStartLine > 1u) ? (stS.uTailStartLine - 1u) : 1u;
        }
      }
    }
    else
    {
      bf__outf_compute_head_tail(pstReq, 20u, 2048u, 55u, 4608u, &stS);
    }
  }
  else if (DM_TRUE == bModeB)
  {
    bf__outf_compute_head_tail(pstReq, 20u, 2048u, 55u, 4608u, &stS);
  }
  else
  {
    bf__outf_compute_head_tail(pstReq, 30u, 2560u, 45u, 4096u, &stS);
  }

  if (stS.uHeadEndOff >= stS.uTailStartOff)
  {
    stS.uTailStartOff = stS.uHeadEndOff;
    stS.uTailStartLine = stS.uHeadEndLine + 1u;
    bShowErr = DM_FALSE;
  }
  uShownLines = stS.uHeadEndLine;
  uShownBytes = stS.uHeadEndOff;
  if ((DM_TRUE == bShowErr) && (stS.uErrWinEndOff > stS.uErrWinStartOff))
  {
    uShownLines += (stS.uErrWinEndLine >= stS.uErrWinStartLine)
                       ? (stS.uErrWinEndLine - stS.uErrWinStartLine + 1u)
                       : 0u;
    uShownBytes += (stS.uErrWinEndOff - stS.uErrWinStartOff);
  }
  if (stS.uTailStartOff < pstReq->uRawLen)
  {
    uShownLines +=
        (stS.uTotalLines >= stS.uTailStartLine) ? (stS.uTotalLines - stS.uTailStartLine + 1u) : 0u;
    uShownBytes += (pstReq->uRawLen - stS.uTailStartOff);
  }
  pstOut->uOmittedLines = (stS.uTotalLines > uShownLines) ? (stS.uTotalLines - uShownLines) : 0u;
  pstOut->uOmittedBytes = (pstReq->uRawLen > uShownBytes) ? (pstReq->uRawLen - uShownBytes) : 0u;

  iRc = bf__outf_build_header(
      &stB, pstReq, pstOut,
      "Output was condensed to Head + First-Error + Tail. Read line ranges from "
      "full_output_file or search with rg if you need omitted context.");
  if (DM_OK == iRc)
  {
    (void)snprintf(acSec, sizeof(acSec), "--- HEAD (L1-L%zu) ---\n", stS.uHeadEndLine);
    iRc = bf__outf_append_cstr(&stB, acSec);
  }
  if ((DM_OK == iRc) && (stS.uHeadEndOff > 0u))
  {
    iRc = bf__tool_buf_append(&stB, pstReq->pcRaw, stS.uHeadEndOff);
  }
  if ((DM_OK == iRc) && (DM_TRUE == bShowErr) && (stS.uErrWinEndOff > stS.uErrWinStartOff))
  {
    (void)snprintf(acSec, sizeof(acSec), "\n--- FIRST_ERROR_WINDOW (L%zu-L%zu, anchor=L%zu) ---\n",
                   stS.uErrWinStartLine, stS.uErrWinEndLine, stS.uErrLine);
    iRc = bf__outf_append_cstr(&stB, acSec);
    if (DM_OK == iRc)
    {
      iRc = bf__tool_buf_append(&stB, pstReq->pcRaw + stS.uErrWinStartOff,
                                stS.uErrWinEndOff - stS.uErrWinStartOff);
    }
  }
  if ((DM_OK == iRc) && (stS.uTailStartOff < pstReq->uRawLen))
  {
    (void)snprintf(acSec, sizeof(acSec), "\n--- TAIL (L%zu-L%zu) ---\n", stS.uTailStartLine,
                   stS.uTotalLines);
    iRc = bf__outf_append_cstr(&stB, acSec);
    if (DM_OK == iRc)
    {
      iRc = bf__tool_buf_append(&stB, pstReq->pcRaw + stS.uTailStartOff,
                                pstReq->uRawLen - stS.uTailStartOff);
    }
  }
  if (DM_OK != iRc)
  {
    dm_free_tag(stB.pcData);
    return iRc;
  }
  return bf__outf_finish_buf(&stB, pstOut);
}

int bf_tool_output_filter_apply(dm_in const bf_tool_out_filter_req_st *pstReq,
                                dm_out bf_tool_out_filter_res_st *pstOut)
{
  size_t uTotalLines = 0u;
  bool_t bIsDiff = DM_FALSE;

  if ((NULL == pstReq) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->uTotalBytes = pstReq->uRawLen;
  if ((NULL == pstReq->pcRaw) || (0u == pstReq->uRawLen))
  {
    return DM_OK;
  }
  uTotalLines = bf__outf_count_lines(pstReq->pcRaw, pstReq->uRawLen);
  pstOut->uTotalLines = uTotalLines;

  if ((BF_TOOL_OUT_EXEMPT_SOURCE_READ == pstReq->eKind) ||
      (BF_TOOL_OUT_EXEMPT_GIT_DIFF == pstReq->eKind))
  {
    return DM_OK;
  }
  if (BF_TOOL_OUT_BROWSER_CDP != pstReq->eKind)
  {
    bIsDiff = ((DM_TRUE == pstReq->bHintIsDiff) ||
               (DM_TRUE == bf__outf_probe_is_diff(pstReq->pcRaw, pstReq->uRawLen)))
                  ? DM_TRUE
                  : DM_FALSE;
    if (DM_TRUE == bIsDiff)
    {
      if (pstReq->uRawLen <= BF_TOOL_OUT_DIFF_PASS_MAX_BYTES)
      {
        return DM_OK;
      }
      return bf__outf_build_diff_overflow(pstReq, pstOut);
    }
  }
  if ((pstReq->uRawLen <= BF_TOOL_OUT_BYTE_THRESHOLD) &&
      (uTotalLines <= BF_TOOL_OUT_LINE_THRESHOLD))
  {
    return DM_OK;
  }
  if ((BF_TOOL_OUT_BROWSER_CDP == pstReq->eKind) ||
      ((uTotalLines < 10u) && (pstReq->uRawLen > BF_TOOL_OUT_BYTE_THRESHOLD)))
  {
    return bf__outf_build_mode_c(pstReq, pstOut);
  }
  return bf__outf_build_lines(pstReq, pstOut);
}

void bf_tool_output_filter_free(dm_io bf_tool_out_filter_res_st *pstRes)
{
  if (NULL == pstRes)
  {
    return;
  }
  if (NULL != pstRes->pcFilteredText)
  {
    dm_free_tag(pstRes->pcFilteredText);
    pstRes->pcFilteredText = NULL;
  }
  pstRes->uFilteredLen = 0u;
}
