/**
 ******************************************************************************
 * @file    bf_time_plat.c
 * @brief   BF-1110 POSIX 线程安全 localtime_r 适配（CMake 按平台选编，0 OS 宏）。
 ******************************************************************************
 */

#define _POSIX_C_SOURCE 200809L

#include "common/bf_common_util.h"

#include <string.h>
#include <time.h>

bool_t bf_time_plat_localtime(dm_in time_t tSec, dm_out struct tm *pstLocOut)
{
  if (NULL == pstLocOut)
  {
    return DM_FALSE;
  }
  memset(pstLocOut, 0, sizeof(*pstLocOut));
  return (NULL != localtime_r(&tSec, pstLocOut)) ? DM_TRUE : DM_FALSE;
}
