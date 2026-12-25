/**
 ******************************************************************************
 * @file    bf_test_loopback_init.c
 * @brief   BF-659 test-only pre-main constructor forcing BOTFLOW_BIND_LOOPBACK=1
 *          when unset so direct .exe CTest runs never trigger Windows Defender
 *          Firewall popups, while preserving TC-BF654-01 save/unset/restore.
 ******************************************************************************
 */

#include <dm/adapter.h>

#include <stddef.h>
#include <stdlib.h>

static void bf_test__ensure_loopback_env(void)
{
  char acBuf[16];
  size_t uSz = sizeof(acBuf);

  if ((0 == dm_os_getenv("BOTFLOW_BIND_LOOPBACK", acBuf, &uSz)) && ('\0' != acBuf[0]))
  {
    return;
  }
#ifdef _WIN32
  {
    const char *pcCrt = getenv("BOTFLOW_BIND_LOOPBACK");
    if ((NULL != pcCrt) && ('\0' != pcCrt[0]))
    {
      (void)dm_os_setenv("BOTFLOW_BIND_LOOPBACK", pcCrt);
      return;
    }
    (void)_putenv_s("BOTFLOW_BIND_LOOPBACK", "1");
    (void)dm_os_setenv("BOTFLOW_BIND_LOOPBACK", "1");
  }
#else
  (void)dm_os_setenv("BOTFLOW_BIND_LOOPBACK", "1");
#endif
}

#if defined(_MSC_VER)
#pragma section(".CRT$XCU", read)
__declspec(allocate(".CRT$XCU")) void (*const g_pfBfTestLoopbackInit)(void) =
    bf_test__ensure_loopback_env;
#else
__attribute__((constructor)) static void bf_test__loopback_ctor(void)
{
  bf_test__ensure_loopback_env();
}
#endif
