/**
 ******************************************************************************
 * @file    bf_test_loopback_init.c
 * @brief   BF-659 test-only pre-main constructor forcing BOTFLOW_BIND_LOOPBACK=1
 *          when unset so direct .exe CTest runs never trigger Windows Defender
 *          Firewall popups (preserving TC-BF654-01 save/unset/restore), plus
 *          portable per-test CTest sandbox dir setup & atexit cleanup.
 ******************************************************************************
 */

#include <dm/adapter.h>
#include <dm/fs_util.h>

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static char s_acSandboxDir[512];

static void bf_test__cleanup_sandbox_atexit(void)
{
  if (('\0' != s_acSandboxDir[0]) && (NULL != strstr(s_acSandboxDir, "ctest_tmp")))
  {
    (void)dm_fs_rm_rf(s_acSandboxDir);
  }
}

static void bf_test__ensure_sandbox_dir(void)
{
  char acOwner[16];
  size_t uOwnerSz = sizeof(acOwner);
  size_t uSz = sizeof(s_acSandboxDir);

  s_acSandboxDir[0] = '\0';
  if ((0 == dm_os_getenv("BF_TEST_SANDBOX_OWNER", acOwner, &uOwnerSz)) && ('\0' != acOwner[0]))
  {
    return;
  }
  if ((0 == dm_os_getenv("BF_TEST_SANDBOX_DIR", s_acSandboxDir, &uSz)) &&
      ('\0' != s_acSandboxDir[0]) && (NULL != strstr(s_acSandboxDir, "ctest_tmp")))
  {
    (void)dm_fs_mkdir_p(s_acSandboxDir, 0700);
#ifdef _WIN32
    (void)_putenv_s("BF_TEST_SANDBOX_OWNER", "1");
#endif
    (void)dm_os_setenv("BF_TEST_SANDBOX_OWNER", "1");
    (void)atexit(bf_test__cleanup_sandbox_atexit);
  }
  else
  {
    s_acSandboxDir[0] = '\0';
  }
}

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

static void bf_test__premain_init(void)
{
  bf_test__ensure_loopback_env();
  bf_test__ensure_sandbox_dir();
}

#if defined(_MSC_VER)
#pragma section(".CRT$XCU", read)
__declspec(allocate(".CRT$XCU")) void (*const g_pfBfTestLoopbackInit)(void) = bf_test__premain_init;
#else
__attribute__((constructor)) static void bf_test__loopback_ctor(void)
{
  bf_test__premain_init();
}
#endif
