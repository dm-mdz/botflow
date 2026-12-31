/**
 ******************************************************************************
 * @file    bf_cua_screen_plat.c
 * @brief   BotFlow CUA POSIX（非 Windows/非 Apple）屏幕驱动桩实现。
 ******************************************************************************
 */

#if !defined(_WIN32) && !defined(__APPLE__)

#include "svc/cua/bf_cua_screen.h"

#include <dm.h>

#include <string.h>

int bf_cua_screen_capture_file(dm_in const char *pcOutPath, dm_in uint32 u32MaxWidth,
                               dm_out bf_cua_screen_cap_res_st *pstRes)
{
  (void)u32MaxWidth;
  if (NULL != pstRes)
  {
    memset(pstRes, 0, sizeof(*pstRes));
  }
  if ((NULL == pcOutPath) || ('\0' == pcOutPath[0]) || (NULL == pstRes))
  {
    return DM_INVALID;
  }
  return DM_UNSUPPORTED;
}

int bf_cua_screen_primary_bounds(dm_out uint32 *pu32Width, dm_out uint32 *pu32Height)
{
  if (NULL != pu32Width)
  {
    *pu32Width = 0u;
  }
  if (NULL != pu32Height)
  {
    *pu32Height = 0u;
  }
  if ((NULL == pu32Width) || (NULL == pu32Height))
  {
    return DM_INVALID;
  }
  return DM_UNSUPPORTED;
}

int bf_cua_screen_input_inject(dm_in const bf_cua_screen_input_req_st *pstReq)
{
  if (NULL == pstReq)
  {
    return DM_INVALID;
  }
  return DM_UNSUPPORTED;
}

void bf_cua_screen_fini(void)
{
}

#else

extern int g_iBfCuaScreenPosixStub;

#endif /* !_WIN32 && !__APPLE__ */
