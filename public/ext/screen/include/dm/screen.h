/**
 ******************************************************************************
 * @file    screen.h
 * @brief   DM 跨平台屏幕快照捕获与运行平台标识公开接口。
 *          - dm_screen_capture_file() 仅允许在后台线程池调用，严禁阻塞主循环；
 *          - 公共头零 OS/第三方头依赖。
 ******************************************************************************
 */
#ifndef DM_SCREEN_H
#define DM_SCREEN_H

#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* 单帧屏幕捕获输出元信息 */
typedef struct dm_screen_cap_res
{
  uint32 u32Width;
  uint32 u32Height;
  char acMime[32]; /* 例如 "image/jpeg" / "image/bmp" / "image/png" */
} dm_screen_cap_res_st;

/* 返回运行平台短标识："macos" / "windows" / "linux" / "unknown" */
const char *dm_os_platform_tag(void);

/*
 * 捕获当前桌面画面并写入 pcOutPath（仅限后台工作线程调用）。
 * - u32MaxWidth: 输出最大宽度（0 表示不缩放；原始宽度更小时不放大）；
 * - 成功返回 DM_OK 并填写 pstRes；
 * - 平台未提供原生内核捕获驱动返回 DM_UNSUPPORTED；
 * - 锁屏/安全桌面/无可用图形会话或权限不足返回 DM_PERM。
 */
int dm_screen_capture_file(dm_in const char *pcOutPath, dm_in uint32 u32MaxWidth,
                           dm_out dm_screen_cap_res_st *pstRes);

typedef enum dm_screen_input_kind
{
  DM_SCR_IN_CLICK = 1,
  DM_SCR_IN_DBLCLICK = 2,
  DM_SCR_IN_RCLICK = 3,
  DM_SCR_IN_DRAG = 4,
  DM_SCR_IN_SCROLL = 5,
  DM_SCR_IN_KEY = 6,
  DM_SCR_IN_TYPE = 7,
  DM_SCR_IN_HOTKEY = 8
} dm_screen_input_kind_et;

#define DM_SCR_MOD_SHIFT 0x01u
#define DM_SCR_MOD_CTRL 0x02u
#define DM_SCR_MOD_ALT 0x04u
#define DM_SCR_MOD_META 0x08u

typedef struct dm_screen_input_req
{
  dm_screen_input_kind_et eKind;
  bool_t bNormCoord; /* DM_TRUE: 使用 dNormX/Y (0.0..1.0) 按主屏逻辑宽高换算 */
  double dNormX;
  double dNormY;
  double dNormToX;
  double dNormToY;
  int32 i32X;
  int32 i32Y;
  int32 i32ToX;
  int32 i32ToY;
  int32 i32DeltaX;     /* scroll 水平偏移 */
  int32 i32DeltaY;     /* scroll 垂直偏移 */
  uint32 u32Modifiers; /* DM_SCR_MOD_* 位掩码 */
  const char *pcKey;   /* key / hotkey 键名，如 "Enter"、"Backspace"、"cmd+c" */
  const char *pcText;  /* type UTF-8 文本 */
} dm_screen_input_req_st;

/* 查询主显示器的逻辑点宽高（仅限后台工作线程调用） */
int dm_screen_primary_bounds(dm_out uint32 *pu32Width, dm_out uint32 *pu32Height);

/* 跨平台原生键鼠输入注入（仅限后台工作线程调用；未实现平台返 DM_UNSUPPORTED；缺权限返 DM_PERM） */
int dm_screen_input_inject(dm_in const dm_screen_input_req_st *pstReq);

#ifdef __cplusplus
}
#endif

#endif /* DM_SCREEN_H */
