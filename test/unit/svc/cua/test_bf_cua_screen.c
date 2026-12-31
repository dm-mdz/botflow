/**
 * @file test_bf_cua_screen.c
 * @brief #4948 Phase A (D7 CUA Screen Relocation) L1 CTest:
 *        - BF-DM-A001: Win11 GDI+ capture + magic header verification + SLUB 0B leak
 *        - BF-DM-A002: Idempotent bf_cua_screen_fini() + gdiplus.dll unload + re-capture +
 *                      cold-state bf_svc_cua_mgr_fini() wiring
 *        - BF-DM-A003: NULL / empty argument rejection returning DM_INVALID & zeroing out params
 *        - BF-DM-A005: POSIX DM_UNSUPPORTED stubs + noop fini
 */

#include "svc/cua/bf_cua_screen.h"
#include "svc/cua/bf_svc_cua_mgr.h"

#include <dm.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#endif

#define TSCR_CHECK(cond)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: check failed: %s\n", __FILE__, __LINE__, #cond);              \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#if defined(_WIN32)
static void tscr__unlink(const char *pcPath)
{
  dm_fs_st stFs;

  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_unlink(NULL, &stFs, pcPath, NULL);
  dm_fs_req_cleanup(&stFs);
}

static void tscr__make_tmp_path(char *pcOut, size_t uCap, const char *pcSuffix)
{
  char acDir[256];
  size_t uLen = sizeof(acDir);

  memset(acDir, 0, sizeof(acDir));
  if ((0 != dm_os_tmpdir(acDir, &uLen)) || ('\0' == acDir[0]))
  {
    (void)snprintf(acDir, sizeof(acDir), ".");
  }
  (void)snprintf(pcOut, uCap, "%s/bf_cua_screen_test_%llu_%s", acDir,
                 (unsigned long long)dm_os_getpid(), pcSuffix);
}
#endif

static void tscr_case_a003_invalid_args(void)
{
  bf_cua_screen_cap_res_st stRes;
  uint32 u32W = 999u;
  uint32 u32H = 888u;

  stRes.u32Width = 123u;
  stRes.u32Height = 456u;
  memcpy(stRes.acMime, "dirty", 6u);
  TSCR_CHECK(DM_INVALID == bf_cua_screen_capture_file(NULL, 1280u, &stRes));
  TSCR_CHECK(0u == stRes.u32Width);
  TSCR_CHECK(0u == stRes.u32Height);
  TSCR_CHECK('\0' == stRes.acMime[0]);

  stRes.u32Width = 321u;
  stRes.u32Height = 654u;
  memcpy(stRes.acMime, "dirty", 6u);
  TSCR_CHECK(DM_INVALID == bf_cua_screen_capture_file("", 1280u, &stRes));
  TSCR_CHECK(0u == stRes.u32Width);
  TSCR_CHECK(0u == stRes.u32Height);
  TSCR_CHECK('\0' == stRes.acMime[0]);

  TSCR_CHECK(DM_INVALID == bf_cua_screen_capture_file("dummy.jpg", 1280u, NULL));

  TSCR_CHECK(DM_INVALID == bf_cua_screen_primary_bounds(NULL, &u32H));
  TSCR_CHECK(0u == u32H);
  TSCR_CHECK(DM_INVALID == bf_cua_screen_primary_bounds(&u32W, NULL));
  TSCR_CHECK(0u == u32W);
  TSCR_CHECK(DM_INVALID == bf_cua_screen_primary_bounds(NULL, NULL));

  TSCR_CHECK(DM_INVALID == bf_cua_screen_input_inject(NULL));
  printf("[PASS] BF-DM-A003 invalid/NULL/empty args rejected & zeroed\n");
}

#if defined(_WIN32)
static void tscr__verify_capture_magic(const char *pcPath, const bf_cua_screen_cap_res_st *pstRes)
{
  char *pcRaw = NULL;
  size_t uRawLen = 0u;
  const uint8 *pu8 = NULL;

  TSCR_CHECK(pstRes->u32Width > 0u);
  TSCR_CHECK(pstRes->u32Width <= 1280u);
  TSCR_CHECK(pstRes->u32Height > 0u);
  TSCR_CHECK((0 == strcmp(pstRes->acMime, "image/jpeg")) ||
             (0 == strcmp(pstRes->acMime, "image/bmp")));

  TSCR_CHECK(DM_OK == dm_fs_read_file(pcPath, 4u * 1024u * 1024u, &pcRaw, &uRawLen));
  TSCR_CHECK((NULL != pcRaw) && (uRawLen > 32u));
  pu8 = (const uint8 *)pcRaw;
  if (0 == strcmp(pstRes->acMime, "image/jpeg"))
  {
    TSCR_CHECK((0xFFu == pu8[0]) && (0xD8u == pu8[1]));
  }
  else
  {
    TSCR_CHECK((0x42u == pu8[0]) && (0x4Du == pu8[1]));
  }
  dm_free(pcRaw);
}

static void tscr_case_a001_a002_win_gdip_lifecycle(void)
{
  char acPath1[384];
  char acPath2[384];
  bf_cua_screen_cap_res_st stRes1;
  bf_cua_screen_cap_res_st stRes2;
  bf_cua_screen_input_req_st stReq;
  uint32 u32W = 0u;
  uint32 u32H = 0u;
  bool_t bHadGdipBefore = (NULL != GetModuleHandleW(L"gdiplus.dll")) ? DM_TRUE : DM_FALSE;

  tscr__make_tmp_path(acPath1, sizeof(acPath1), "cap1.jpg");
  tscr__make_tmp_path(acPath2, sizeof(acPath2), "cap2.jpg");
  tscr__unlink(acPath1);
  tscr__unlink(acPath2);

  /* Cold-state idempotent fini before any capture or cua_mgr_init */
  bf_cua_screen_fini();
  bf_svc_cua_mgr_fini();

  /* BF-DM-A001: capture + magic verify + fini */
  TSCR_CHECK(DM_OK == bf_cua_screen_capture_file(acPath1, 1280u, &stRes1));
  tscr__verify_capture_magic(acPath1, &stRes1);
  tscr__unlink(acPath1);

  bf_cua_screen_fini();
  if ((DM_FALSE == bHadGdipBefore) && (0 == strcmp(stRes1.acMime, "image/jpeg")))
  {
    TSCR_CHECK(NULL == GetModuleHandleW(L"gdiplus.dll"));
  }
  printf("[PASS] BF-DM-A001 Win11 GDI+ capture (%ux%u %s) & clean fini\n",
         (unsigned)stRes1.u32Width, (unsigned)stRes1.u32Height, stRes1.acMime);

  /* BF-DM-A002: re-capture after fini + cold-state bf_svc_cua_mgr_fini() unload + double fini */
  TSCR_CHECK(DM_OK == bf_cua_screen_capture_file(acPath2, 1280u, &stRes2));
  tscr__verify_capture_magic(acPath2, &stRes2);
  tscr__unlink(acPath2);

  bf_svc_cua_mgr_fini();
  bf_cua_screen_fini();
  bf_cua_screen_fini();
  if ((DM_FALSE == bHadGdipBefore) && (0 == strcmp(stRes2.acMime, "image/jpeg")))
  {
    TSCR_CHECK(NULL == GetModuleHandleW(L"gdiplus.dll"));
  }

  TSCR_CHECK(DM_OK == bf_cua_screen_primary_bounds(&u32W, &u32H));
  TSCR_CHECK((u32W > 0u) && (u32H > 0u));

  memset(&stReq, 0, sizeof(stReq));
  stReq.eKind = BF_CUA_SCR_IN_CLICK;
  TSCR_CHECK(DM_UNSUPPORTED == bf_cua_screen_input_inject(&stReq));
  printf("[PASS] BF-DM-A002 Win11 re-capture, idempotent fini & gdiplus.dll unload\n");
}
#elif defined(__APPLE__)
static void tscr_case_mac_contract(void)
{
  bf_cua_screen_cap_res_st stRes;

  TSCR_CHECK(DM_UNSUPPORTED == bf_cua_screen_capture_file("/tmp/bf_cua_noop.jpg", 1280u, &stRes));
  TSCR_CHECK((0u == stRes.u32Width) && (0u == stRes.u32Height));
  bf_cua_screen_fini();
  bf_svc_cua_mgr_fini();
  printf("[PASS] macOS capture DM_UNSUPPORTED & idempotent fini\n");
}
#else
static void tscr_case_a005_posix_stubs(void)
{
  bf_cua_screen_cap_res_st stRes;
  bf_cua_screen_input_req_st stReq;
  uint32 u32W = 123u;
  uint32 u32H = 456u;

  memset(&stReq, 0, sizeof(stReq));
  stReq.eKind = BF_CUA_SCR_IN_CLICK;
  TSCR_CHECK(DM_UNSUPPORTED == bf_cua_screen_capture_file("/tmp/bf_cua_noop.jpg", 1280u, &stRes));
  TSCR_CHECK((0u == stRes.u32Width) && (0u == stRes.u32Height));
  TSCR_CHECK(DM_UNSUPPORTED == bf_cua_screen_primary_bounds(&u32W, &u32H));
  TSCR_CHECK((0u == u32W) && (0u == u32H));
  TSCR_CHECK(DM_UNSUPPORTED == bf_cua_screen_input_inject(&stReq));
  bf_cua_screen_fini();
  bf_svc_cua_mgr_fini();
  printf("[PASS] BF-DM-A005 POSIX stubs DM_UNSUPPORTED & noop fini\n");
}
#endif

int main(void)
{
  uint64 u64LeakBefore = 0u;
  uint64 u64LeakAfter = 0u;

  u64LeakBefore = dm_mem_leaked_bytes();

  tscr_case_a003_invalid_args();
#if defined(_WIN32)
  tscr_case_a001_a002_win_gdip_lifecycle();
#elif defined(__APPLE__)
  tscr_case_mac_contract();
#else
  tscr_case_a005_posix_stubs();
#endif

  u64LeakAfter = dm_mem_leaked_bytes();
  if (u64LeakAfter != u64LeakBefore)
  {
    dm_mem_dump();
  }
  TSCR_CHECK(u64LeakAfter == u64LeakBefore);
  printf("[PASS] test_bf_cua_screen SLUB leaked=%llu bytes\n",
         (unsigned long long)(u64LeakAfter - u64LeakBefore));
  return 0;
}
