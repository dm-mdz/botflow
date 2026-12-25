/**
 ******************************************************************************
 * @file    test_biz_tool_output_filter.c
 * @brief   BF-549 改动 6 单元测试（覆盖 TC-W4-549-L1-01 / TC-W4-549-L1-02，
 *          对应 T6-01 ~ T6-06 + 0 内存泄漏校验）。
 ******************************************************************************
 */

#include "biz/tool/bf_biz_tool_output_filter.h"

#include <dm.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ(a, b) ASSERT_TRUE((a) == (b))

static bool_t is_valid_utf8(const char *pcStr, size_t uLen)
{
  const uint8 *pu = (const uint8 *)pcStr;
  size_t uI = 0u;
  while (uI < uLen)
  {
    uint8 b0 = pu[uI];
    size_t uNeed = 0u;
    if (b0 <= 0x7Fu)
      uNeed = 1u;
    else if ((b0 >= 0xC2u) && (b0 <= 0xDFu))
      uNeed = 2u;
    else if ((b0 >= 0xE0u) && (b0 <= 0xEFu))
      uNeed = 3u;
    else if ((b0 >= 0xF0u) && (b0 <= 0xF4u))
      uNeed = 4u;
    else
      return DM_FALSE;
    if ((uI + uNeed) > uLen)
      return DM_FALSE;
    if (((uNeed >= 2u) && ((pu[uI + 1u] & 0xC0u) != 0x80u)) ||
        ((uNeed >= 3u) && ((pu[uI + 2u] & 0xC0u) != 0x80u)) ||
        ((uNeed == 4u) && ((pu[uI + 3u] & 0xC0u) != 0x80u)))
      return DM_FALSE;
    uI += uNeed;
  }
  return DM_TRUE;
}

static char *build_1200_line_test_log(size_t *puOutLen)
{
  size_t uCap = 128u * 1024u;
  char *pcBuf = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  size_t uPos = 0u;
  size_t uLine = 1u;

  if (NULL == pcBuf)
    return NULL;
  for (uLine = 1u; uLine <= 1200u; uLine++)
  {
    int iN = 0;
    if (412u == uLine)
    {
      iN = snprintf(pcBuf + uPos, uCap - uPos,
                    "[  FAILED  ] Suite8.Case412 assertion_error at core.c:412 (expected 0)\n");
    }
    else if ((uLine > 412u) && (uLine <= 427u))
    {
      iN = snprintf(pcBuf + uPos, uCap - uPos,
                    "    frame #%zu: in worker_dispatch_step() src/core/engine.c:%zu\n",
                    uLine - 412u, uLine);
    }
    else
    {
      iN = snprintf(pcBuf + uPos, uCap - uPos,
                    "[  PASSED  ] line=%04zu building module_step_%04zu ok duration=12ms\n", uLine,
                    uLine);
    }
    if (iN > 0)
      uPos += (size_t)iN;
  }
  pcBuf[uPos] = '\0';
  *puOutLen = uPos;
  return pcBuf;
}

static int test_t6_01_02_03_error_anchor_and_false_positive(const char *pcSpillDir)
{
  size_t uLogLen = 0u;
  char *pcLog = build_1200_line_test_log(&uLogLen);
  bf_tool_out_filter_req_st stReq;
  bf_tool_out_filter_res_st stRes;
  char *pcDisk = NULL;
  size_t uDiskLen = 0u;

  ASSERT_TRUE(NULL != pcLog);
  ASSERT_TRUE(uLogLen > 60u * 1024u);

  /* T6-01: 1200 行 80KiB 日志中间 L412 首错捞出 + 原文落盘逐字节一致 */
  memset(&stReq, 0, sizeof(stReq));
  memset(&stRes, 0, sizeof(stRes));
  stReq.eKind = BF_TOOL_OUT_TERM_CMD;
  stReq.i64ProjID = 7;
  stReq.i64BotID = 11;
  stReq.pcToolName = "botflow_tool_term_read";
  stReq.pcSpillDirOpt = pcSpillDir;
  stReq.pcRaw = pcLog;
  stReq.uRawLen = uLogLen;
  stReq.bHasExitCode = DM_TRUE;
  stReq.i32ExitCode = 1;
  ASSERT_EQ(bf_tool_output_filter_apply(&stReq, &stRes), DM_OK);
  ASSERT_EQ(stRes.bFiltered, DM_TRUE);
  ASSERT_EQ(stRes.bSpillSaved, DM_TRUE);
  ASSERT_EQ(stRes.bHasErrorAnchor, DM_TRUE);
  ASSERT_EQ(stRes.uFirstErrorLine, 412u);
  ASSERT_TRUE(stRes.uFilteredLen <= BF_TOOL_OUT_VIEW_MAX_BYTES);
  ASSERT_TRUE(NULL != strstr(stRes.pcFilteredText, "HEAD"));
  ASSERT_TRUE(NULL != strstr(stRes.pcFilteredText, "FIRST_ERROR_WINDOW"));
  ASSERT_TRUE(NULL != strstr(stRes.pcFilteredText, "Suite8.Case412"));
  ASSERT_TRUE(NULL != strstr(stRes.pcFilteredText, "TAIL"));
  ASSERT_TRUE(NULL != strstr(stRes.acSpillPath, "p7/b11/"));
  ASSERT_EQ(dm_fs_read_file(stRes.acSpillPath, 256u * 1024u, &pcDisk, &uDiskLen), DM_OK);
  ASSERT_EQ(uDiskLen, uLogLen);
  ASSERT_EQ(memcmp(pcDisk, pcLog, uLogLen), 0);
  dm_free(pcDisk);
  bf_tool_output_filter_free(&stRes);

  /* T6-02: 未知退出码 (bHasExitCode=DM_FALSE) 仍命中 P1 锚点并标 exit_code: unknown */
  memset(&stRes, 0, sizeof(stRes));
  stReq.bHasExitCode = DM_FALSE;
  ASSERT_EQ(bf_tool_output_filter_apply(&stReq, &stRes), DM_OK);
  ASSERT_EQ(stRes.bFiltered, DM_TRUE);
  ASSERT_EQ(stRes.bHasErrorAnchor, DM_TRUE);
  ASSERT_EQ(stRes.uFirstErrorLine, 412u);
  ASSERT_TRUE(NULL != strstr(stRes.pcFilteredText, "exit_code: unknown"));
  bf_tool_output_filter_free(&stRes);
  dm_free_tag(pcLog);

  /* T6-03: 假阳性免疫 ("0 warnings, 0 errors." / "0 failed") -> 模式 A */
  {
    size_t uCap = 64u * 1024u;
    char *pcClean = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
    size_t uPos = 0u;
    size_t uI = 0u;
    ASSERT_TRUE(NULL != pcClean);
    for (uI = 1u; uI <= 600u; uI++)
    {
      int iN =
          snprintf(pcClean + uPos, uCap - uPos,
                   "step %03zu build ok: 0 warnings, 0 errors. 0 failed tests in target.\n", uI);
      if (iN > 0)
        uPos += (size_t)iN;
    }
    pcClean[uPos] = '\0';
    memset(&stReq, 0, sizeof(stReq));
    memset(&stRes, 0, sizeof(stRes));
    stReq.eKind = BF_TOOL_OUT_TERM_CMD;
    stReq.i64ProjID = 7;
    stReq.i64BotID = 11;
    stReq.pcSpillDirOpt = pcSpillDir;
    stReq.pcRaw = pcClean;
    stReq.uRawLen = uPos;
    stReq.bHasExitCode = DM_TRUE;
    stReq.i32ExitCode = 0;
    ASSERT_EQ(bf_tool_output_filter_apply(&stReq, &stRes), DM_OK);
    ASSERT_EQ(stRes.bFiltered, DM_TRUE);
    ASSERT_EQ(stRes.bHasErrorAnchor, DM_FALSE);
    ASSERT_EQ(stRes.uFirstErrorLine, 0u);
    ASSERT_TRUE(NULL == strstr(stRes.pcFilteredText, "FIRST_ERROR_WINDOW"));
    bf_tool_output_filter_free(&stRes);
    dm_free_tag(pcClean);
  }
  printf("  [PASS] TC-W4-549-L1-01 (T6-01/02/03 error anchor + unknown exit + false-positive)\n");
  return 0;
}

static int test_t6_04_05_06_exempt_cdp_and_cleanup(const char *pcSpillDir)
{
  bf_tool_out_filter_req_st stReq;
  bf_tool_out_filter_res_st stRes;
  char *pcBuf = NULL;
  size_t uLen = 0u;

  /* T6-04: 源码/多样 diff 豁免 + >128KiB 超大 diff 溢出兜底 */
  pcBuf = (char *)dm_malloc_tag(160u * 1024u, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pcBuf);
  memset(pcBuf, 'A', 100u * 1024u);
  pcBuf[100u * 1024u] = '\0';

  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = 8;
  stReq.i64BotID = 12;
  stReq.pcSpillDirOpt = pcSpillDir;
  stReq.pcRaw = pcBuf;
  stReq.uRawLen = 100u * 1024u;

  stReq.eKind = BF_TOOL_OUT_EXEMPT_SOURCE_READ;
  ASSERT_EQ(bf_tool_output_filter_apply(&stReq, &stRes), DM_OK);
  ASSERT_EQ(stRes.bFiltered, DM_FALSE);
  ASSERT_EQ(stRes.bSpillSaved, DM_FALSE);
  bf_tool_output_filter_free(&stRes);

  stReq.eKind = BF_TOOL_OUT_EXEMPT_GIT_DIFF;
  ASSERT_EQ(bf_tool_output_filter_apply(&stReq, &stRes), DM_OK);
  ASSERT_EQ(stRes.bFiltered, DM_FALSE);
  ASSERT_EQ(stRes.bSpillSaved, DM_FALSE);
  bf_tool_output_filter_free(&stRes);

  /* 标准 diff -u (90 KiB) */
  uLen = (size_t)snprintf(pcBuf, 160u * 1024u,
                          "--- a/src/foo.c\n+++ b/src/foo.c\n@@ -1,3 +1,4 @@\n+int x = 1;\n");
  memset(pcBuf + uLen, 'x', 90u * 1024u - uLen);
  pcBuf[90u * 1024u] = '\0';
  stReq.eKind = BF_TOOL_OUT_TERM_CMD;
  stReq.uRawLen = 90u * 1024u;
  stReq.bHintIsDiff = DM_FALSE;
  ASSERT_EQ(bf_tool_output_filter_apply(&stReq, &stRes), DM_OK);
  ASSERT_EQ(stRes.bFiltered, DM_FALSE);
  ASSERT_EQ(stRes.bSpillSaved, DM_FALSE);
  bf_tool_output_filter_free(&stRes);

  /* git show 长 commit 头 (~1.5KiB) + diff --git (90 KiB) */
  uLen = (size_t)snprintf(pcBuf, 160u * 1024u, "commit deadbeef\nAuthor: Dev\n\n");
  memset(pcBuf + uLen, 'm', 1500u);
  uLen += 1500u;
  uLen += (size_t)snprintf(pcBuf + uLen, 160u * 1024u - uLen,
                           "\ndiff --git a/a.c b/a.c\n--- a/a.c\n+++ b/a.c\n@@ -1 +1 @@\n+ok\n");
  memset(pcBuf + uLen, 'y', 90u * 1024u - uLen);
  pcBuf[90u * 1024u] = '\0';
  ASSERT_EQ(bf_tool_output_filter_apply(&stReq, &stRes), DM_OK);
  ASSERT_EQ(stRes.bFiltered, DM_FALSE);
  ASSERT_EQ(stRes.bSpillSaved, DM_FALSE);
  bf_tool_output_filter_free(&stRes);

  /* bHintIsDiff=DM_TRUE 90 KiB */
  memset(pcBuf, 'z', 90u * 1024u);
  pcBuf[90u * 1024u] = '\0';
  stReq.bHintIsDiff = DM_TRUE;
  ASSERT_EQ(bf_tool_output_filter_apply(&stReq, &stRes), DM_OK);
  ASSERT_EQ(stRes.bFiltered, DM_FALSE);
  ASSERT_EQ(stRes.bSpillSaved, DM_FALSE);
  bf_tool_output_filter_free(&stRes);

  /* 150 KiB (>128 KiB) 超大 diff 溢出兜底 */
  uLen = (size_t)snprintf(pcBuf, 160u * 1024u, "diff --git a/big.c b/big.c\n@@ -1 +1 @@\n");
  memset(pcBuf + uLen, 'd', 150u * 1024u - uLen);
  pcBuf[150u * 1024u] = '\0';
  stReq.bHintIsDiff = DM_FALSE;
  stReq.uRawLen = 150u * 1024u;
  ASSERT_EQ(bf_tool_output_filter_apply(&stReq, &stRes), DM_OK);
  ASSERT_EQ(stRes.bFiltered, DM_TRUE);
  ASSERT_EQ(stRes.bSpillSaved, DM_TRUE);
  ASSERT_EQ(stRes.bDiffExemptOverflow, DM_TRUE);
  ASSERT_TRUE(NULL != strstr(stRes.pcFilteredText, "diff_exempt_overflow: true"));
  ASSERT_TRUE(stRes.uFilteredLen <= BF_TOOL_OUT_VIEW_MAX_BYTES);
  bf_tool_output_filter_free(&stRes);

  /* T6-05: 120 KiB 单行 CDP JSON ("error":null 负例 vs UTF-8 中文 + "error":{"code":-32000} 正例)
   */
  {
    const char *pcPrefix = "{\"id\":1,\"error\":null,\"data\":\"";
    size_t uP = strlen(pcPrefix);
    memcpy(pcBuf, pcPrefix, uP);
    memset(pcBuf + uP, 'a', 120u * 1024u - uP - 2u);
    memcpy(pcBuf + 120u * 1024u - 2u, "\"}", 3u);
    memset(&stReq, 0, sizeof(stReq));
    stReq.eKind = BF_TOOL_OUT_BROWSER_CDP;
    stReq.i64ProjID = 8;
    stReq.i64BotID = 12;
    stReq.pcSpillDirOpt = pcSpillDir;
    stReq.pcRaw = pcBuf;
    stReq.uRawLen = 120u * 1024u;
    ASSERT_EQ(bf_tool_output_filter_apply(&stReq, &stRes), DM_OK);
    ASSERT_EQ(stRes.bFiltered, DM_TRUE);
    ASSERT_EQ(stRes.bSpillSaved, DM_TRUE);
    ASSERT_EQ(stRes.bHasErrorAnchor, DM_FALSE);
    ASSERT_TRUE(NULL != strstr(stRes.acSpillPath, ".json"));
    ASSERT_TRUE(stRes.uFilteredLen <= BF_TOOL_OUT_VIEW_MAX_BYTES);
    ASSERT_EQ(is_valid_utf8(stRes.pcFilteredText, stRes.uFilteredLen), DM_TRUE);
    bf_tool_output_filter_free(&stRes);

    /* 正例：带多字节中文 + "error":{"code":-32000} */
    {
      const char *pcZh = "\xE4\xB8\xAD\xE6\x96\x87\xE8\x8A\x82\xE7\x82\xB9"; /* "中文节点" 12B */
      size_t uPos = (size_t)snprintf(pcBuf, 160u * 1024u, "{\"id\":2,\"items\":\"");
      while (uPos < 58u * 1024u)
      {
        memcpy(pcBuf + uPos, pcZh, 12u);
        uPos += 12u;
      }
      uPos += (size_t)snprintf(pcBuf + uPos, 160u * 1024u - uPos,
                               "\",\"error\":{\"code\":-32000,\"msg\":\"boom\"},\"tail\":\"");
      while (uPos < 120u * 1024u - 2u)
      {
        pcBuf[uPos++] = 't';
      }
      memcpy(pcBuf + uPos, "\"}", 3u);
      uPos += 2u;
      stReq.uRawLen = uPos;
      ASSERT_EQ(bf_tool_output_filter_apply(&stReq, &stRes), DM_OK);
      ASSERT_EQ(stRes.bFiltered, DM_TRUE);
      ASSERT_EQ(stRes.bSpillSaved, DM_TRUE);
      ASSERT_EQ(stRes.bHasErrorAnchor, DM_TRUE);
      ASSERT_TRUE(NULL != strstr(stRes.pcFilteredText, "-32000"));
      ASSERT_TRUE(stRes.uFilteredLen <= BF_TOOL_OUT_VIEW_MAX_BYTES);
      ASSERT_EQ(is_valid_utf8(stRes.pcFilteredText, stRes.uFilteredLen), DM_TRUE);
      bf_tool_output_filter_free(&stRes);
    }
  }

  /* T6-06: 40 份溢出文件 + 清理至单 Bot <= 32 份且支持过期 TTL 清理 */
  {
    char acCleanDir[448];
    char acBotDir[512];
    uint32 u32I = 0u;
    uint32 u32Removed = 0u;
    uint32 u32Remain = 0u;
    dm_fs_st stScan;
    dm_dirent_st stEnt;

    (void)snprintf(acCleanDir, sizeof(acCleanDir), "%s/cleanup_sub", pcSpillDir);
    (void)snprintf(acBotDir, sizeof(acBotDir), "%s/p9/b99", acCleanDir);
    ASSERT_EQ(dm_fs_mkdir_p(acBotDir, 0700), DM_OK);
    for (u32I = 0u; u32I < 40u; u32I++)
    {
      char acF[576];
      (void)snprintf(acF, sizeof(acF), "%s/out_%06u_term.log", acBotDir, (unsigned)u32I);
      ASSERT_EQ(dm_fs_write_atomic(acF, "payload", 7u, 0600), DM_OK);
    }
    u32Removed = bf_tool_output_spill_cleanup(acCleanDir, (int64)time(NULL) * 1000LL,
                                              BF_TOOL_OUT_SPILL_TTL_MS);
    ASSERT_TRUE(u32Removed >= 8u);
    memset(&stScan, 0, sizeof(stScan));
    ASSERT_TRUE(dm_fs_scandir(NULL, &stScan, acBotDir, 0, NULL) >= 0);
    while (DM_EOF != dm_fs_scandir_next(&stScan, &stEnt))
    {
      u32Remain++;
    }
    dm_fs_req_cleanup(&stScan);
    ASSERT_TRUE(u32Remain <= BF_TOOL_OUT_SPILL_MAX_FILES_BOT);

    /* 模拟时间推进 > 24h，全部按 TTL 清理归零 */
    u32Removed = bf_tool_output_spill_cleanup(
        acCleanDir, (int64)time(NULL) * 1000LL + BF_TOOL_OUT_SPILL_TTL_MS + 60000LL,
        BF_TOOL_OUT_SPILL_TTL_MS);
    ASSERT_EQ(u32Removed, u32Remain);
  }

  dm_free_tag(pcBuf);
  printf("  [PASS] TC-W4-549-L1-02 (T6-04/05/06 diff exempt + overflow + Mode C CDP + spill "
         "cleanup)\n");
  return 0;
}

int main(void)
{
  char acTmp[256];
  size_t uTmpLen = sizeof(acTmp);
  char acSpillDir[384];
  int iRc = 0;

  ASSERT_EQ(dm_os_tmpdir(acTmp, &uTmpLen), 0);
  (void)snprintf(acSpillDir, sizeof(acSpillDir), "%s/bf549_filter_test_%lld", acTmp,
                 (long long)time(NULL));
  ASSERT_EQ(dm_fs_mkdir_p(acSpillDir, 0700), DM_OK);

  printf("[test_biz_tool_output_filter] starting BF-549 suite...\n");
  if (0 == iRc)
    iRc = test_t6_01_02_03_error_anchor_and_false_positive(acSpillDir);
  if (0 == iRc)
    iRc = test_t6_04_05_06_exempt_cdp_and_cleanup(acSpillDir);

  (void)dm_fs_rm_rf(acSpillDir);
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
  }
  ASSERT_EQ(dm_mem_leaked_bytes(), 0u);
  if (0 == iRc)
    printf("[PASS] test_biz_tool_output_filter ALL PASSED (0 leaked bytes)\n");
  return iRc;
}
