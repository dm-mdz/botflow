/**
 ******************************************************************************
 * @file    bf_biz_tool_host_scan.h
 * @brief   B4 主设备真实 MCP/Skill 只读扫描、去重与强制敏感脱敏引擎。
 ******************************************************************************
 */
#ifndef BF_BIZ_TOOL_HOST_SCAN_H
#define BF_BIZ_TOOL_HOST_SCAN_H

#include "common/bf_jbuf.h"

#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef int (*bf_tool_host_scan_build_cb)(dm_in const char *pcHomeDir, dm_in const char *pcKind,
                                          dm_io bf_jbuf_st *pstOut);
typedef void (*bf_tool_host_scan_done_cb)(dm_in int iRc, dm_io bf_jbuf_st *pstJsonOut,
                                          dm_io void *pvUser);

int bf_biz_tool_host_scan_build_json(dm_in const char *pcHomeDir, dm_in const char *pcKind,
                                     dm_io bf_jbuf_st *pstOut);
int bf_biz_tool_host_scan_async(dm_in const char *pcKind,
                                dm_in bf_tool_host_scan_build_cb pfBuildOpt,
                                dm_in bf_tool_host_scan_done_cb pfDone, dm_io void *pvUser);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_TOOL_HOST_SCAN_H */
