/**
 ******************************************************************************
 * @file    screen_plat.c
 * @brief   DM POSIX 平台标识与屏幕快照桩实现（非 Windows 平台编译）。
 ******************************************************************************
 */

#if !defined(_WIN32)

#include <dm/screen.h>
#include <dm.h>

#include <string.h>

const char *dm_os_platform_tag(void)
{
#if defined(__APPLE__)
  return "macos";
#elif defined(__linux__)
  return "linux";
#else
  return "unknown";
#endif
}

int dm_screen_capture_file(dm_in const char *pcOutPath, dm_in uint32 u32MaxWidth,
                           dm_out dm_screen_cap_res_st *pstRes)
{
  (void)u32MaxWidth;
  if ((NULL == pcOutPath) || ('\0' == pcOutPath[0]) || (NULL == pstRes))
  {
    return DM_INVALID;
  }
  memset(pstRes, 0, sizeof(*pstRes));
  return DM_UNSUPPORTED;
}

int dm_screen_primary_bounds(dm_out uint32 *pu32Width, dm_out uint32 *pu32Height)
{
  if ((NULL == pu32Width) || (NULL == pu32Height))
  {
    return DM_INVALID;
  }
  *pu32Width = 0u;
  *pu32Height = 0u;
  return DM_UNSUPPORTED;
}

int dm_screen_input_inject(dm_in const dm_screen_input_req_st *pstReq)
{
  if (NULL == pstReq)
  {
    return DM_INVALID;
  }
  return DM_UNSUPPORTED;
}

#else

extern int g_iDmScreenPosixStub;

#endif /* !_WIN32 */
