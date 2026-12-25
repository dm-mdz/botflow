/**
 ******************************************************************************
 * @file    bf_biz_tool_output_filter.h
 * @brief   BF-549 改动 6：大工具输出极简治噪（Head + 首错锚定 + Tail + 临时文件指针）
 *          与溢出文件生命周期清理公开契约。
 ******************************************************************************
 */
#ifndef BF_BIZ_TOOL_OUTPUT_FILTER_H
#define BF_BIZ_TOOL_OUTPUT_FILTER_H

#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef enum bf_tool_out_kind
{
  BF_TOOL_OUT_EXEMPT_SOURCE_READ = 0, /* 源码/设计正本 Read：绝对豁免 */
  BF_TOOL_OUT_EXEMPT_GIT_DIFF = 1,    /* git diff / patch：绝对豁免 */
  BF_TOOL_OUT_TERM_CMD = 2,           /* 受控 PTY 终端读出（botflow_tool_term_read） */
  BF_TOOL_OUT_BROWSER_CDP = 3,        /* 隔离浏览器大 JSON/DOM（botflow_browser_cdp） */
  BF_TOOL_OUT_GENERIC_LOG = 4         /* 其他受控构建/测试长日志工具 */
} bf_tool_out_kind_et;

#define BF_TOOL_OUT_BYTE_THRESHOLD 16384u
#define BF_TOOL_OUT_LINE_THRESHOLD 200u
#define BF_TOOL_OUT_DIFF_PROBE_BYTES 4096u
#define BF_TOOL_OUT_DIFF_PASS_MAX_BYTES 131072u
#define BF_TOOL_OUT_VIEW_MAX_BYTES 8192u
#define BF_TOOL_OUT_SPILL_MAX_BYTES (8u * 1024u * 1024u)
#define BF_TOOL_OUT_SPILL_TTL_MS (24LL * 3600LL * 1000LL)
#define BF_TOOL_OUT_SPILL_MAX_FILES_BOT 32u
#define BF_TOOL_OUT_SPILL_MAX_TOTAL_BYTES (64u * 1024u * 1024u)
#define BF_TOOL_OUT_SPILL_HYSTERESIS_BYTES (48u * 1024u * 1024u)

typedef struct bf_tool_out_filter_req
{
  bf_tool_out_kind_et eKind;
  int64 i64ProjID;
  int64 i64BotID;
  const char *pcToolName;
  bool_t bHintIsDiff;
  const char *pcSpillDirOpt;
  const char *pcRaw;
  size_t uRawLen;
  bool_t bHasExitCode;
  int32 i32ExitCode;
} bf_tool_out_filter_req_st;

typedef struct bf_tool_out_filter_res
{
  bool_t bFiltered;
  bool_t bSpillSaved;
  bool_t bHasErrorAnchor;
  bool_t bDiffExemptOverflow;
  bool_t bSpillTruncated;
  size_t uTotalLines;
  size_t uTotalBytes;
  size_t uOmittedLines;
  size_t uOmittedBytes;
  size_t uFirstErrorLine;
  char acSpillPath[512];
  char *pcFilteredText;
  size_t uFilteredLen;
} bf_tool_out_filter_res_st;

int bf_tool_output_filter_apply(dm_in const bf_tool_out_filter_req_st *pstReq,
                                dm_out bf_tool_out_filter_res_st *pstOut);
void bf_tool_output_filter_free(dm_io bf_tool_out_filter_res_st *pstRes);
uint32 bf_tool_output_spill_cleanup(dm_in const char *pcBaseDirOpt, dm_in int64 i64NowMsOpt,
                                    dm_in int64 i64TtlMsOpt);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_TOOL_OUTPUT_FILTER_H */
