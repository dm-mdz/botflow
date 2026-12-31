/**
 ******************************************************************************
 * @file    bf_cua_screen_plat.c
 * @brief   BotFlow CUA Windows 平台原生 GDI 截屏驱动（优先 GDI+ JPEG 编码，
 *          自动回退 24-bit BMP；全量走 DM SLUB 分配、SRWLOCK 并发保护与
 *          bf_cua_screen_fini() 幂等卸载）。仅在 Windows 平台编译。
 ******************************************************************************
 */

#if defined(_WIN32)

#include "svc/cua/bf_cua_screen.h"

#include <dm.h>
#include <dm/mem.h>

#include <windows.h>

#include <string.h>
#include <wchar.h>

#ifndef CAPTUREBLT
#define CAPTUREBLT 0x40000000u
#endif

#define BF__SCR_GDIP_ENC_LONG 4u
#define BF__SCR_JPEG_QUALITY 68u
#define BF__SCR_MAX_BMP_BYTES (3u * 1024u * 1024u)

typedef struct bf__gdip_startup_in
{
  UINT32 u32Version;
  void *pvDebugCb;
  BOOL bSuppressBgThread;
  BOOL bSuppressExtCodecs;
} bf__gdip_startup_in_st;

typedef struct bf__gdip_enc_param
{
  GUID stGuid;
  ULONG ulNumValues;
  ULONG ulType;
  void *pvValue;
} bf__gdip_enc_param_st;

typedef struct bf__gdip_enc_params
{
  UINT uCount;
  bf__gdip_enc_param_st astParam[1];
} bf__gdip_enc_params_st;

typedef struct bf__gdip_codec_info
{
  CLSID stClsid;
  GUID stFormatID;
  WCHAR *pwCodecName;
  WCHAR *pwDllName;
  WCHAR *pwFormatDesc;
  WCHAR *pwFilenameExt;
  WCHAR *pwMimeType;
  DWORD dwFlags;
  DWORD dwVersion;
  DWORD dwSigCount;
  DWORD dwSigSize;
  BYTE *pu8SigPattern;
  BYTE *pu8SigMask;
} bf__gdip_codec_info_st;

typedef int(WINAPI *bf__gdip_startup_fn)(ULONG_PTR *pulToken, const bf__gdip_startup_in_st *pstIn,
                                         void *pvOut);
typedef void(WINAPI *bf__gdip_shutdown_fn)(ULONG_PTR ulToken);
typedef int(WINAPI *bf__gdip_from_hbmp_fn)(HBITMAP hBmp, HPALETTE hPal, void **ppvImg);
typedef int(WINAPI *bf__gdip_enc_size_fn)(UINT *puNum, UINT *puSize);
typedef int(WINAPI *bf__gdip_enc_list_fn)(UINT uNum, UINT uSize, bf__gdip_codec_info_st *pstList);
typedef int(WINAPI *bf__gdip_save_file_fn)(void *pvImg, const WCHAR *pwPath, const CLSID *pstClsid,
                                           const bf__gdip_enc_params_st *pstParams);
typedef int(WINAPI *bf__gdip_dispose_fn)(void *pvImg);

typedef struct bf__gdip_api
{
  bool_t bAttempted;
  bool_t bReady;
  HMODULE hMod;
  ULONG_PTR ulToken;
  CLSID stJpegClsid;
  bf__gdip_shutdown_fn pfShutdown;
  bf__gdip_from_hbmp_fn pfFromHbmp;
  bf__gdip_save_file_fn pfSaveFile;
  bf__gdip_dispose_fn pfDispose;
} bf__gdip_api_st;

static SRWLOCK g_stBfGdipLock = SRWLOCK_INIT;
static bf__gdip_api_st g_stBfGdip;

static bool_t bf__win_load_sym(dm_in HMODULE hMod, dm_in const char *pcName, dm_out void *pvFnOut)
{
  FARPROC pfn = GetProcAddress(hMod, pcName);

  if (NULL == pfn)
  {
    return DM_FALSE;
  }
  memcpy(pvFnOut, &pfn, sizeof(pfn));
  return DM_TRUE;
}

static bool_t bf__win_find_jpeg_clsid(dm_in bf__gdip_enc_size_fn pfSize,
                                      dm_in bf__gdip_enc_list_fn pfList, dm_out CLSID *pstOut)
{
  UINT uNum = 0u;
  UINT uBytes = 0u;
  UINT uI = 0u;
  bf__gdip_codec_info_st *pstInfo = NULL;
  bool_t bFound = DM_FALSE;

  if ((0 != pfSize(&uNum, &uBytes)) || (0u == uNum) || (uBytes < sizeof(*pstInfo)))
  {
    return DM_FALSE;
  }
  pstInfo = (bf__gdip_codec_info_st *)dm_malloc_tag((size_t)uBytes, DM_MEM_TAG_SCENARIO);
  if (NULL == pstInfo)
  {
    return DM_FALSE;
  }
  if (0 == pfList(uNum, uBytes, pstInfo))
  {
    for (uI = 0u; uI < uNum; uI++)
    {
      if ((NULL != pstInfo[uI].pwMimeType) && (0 == wcscmp(pstInfo[uI].pwMimeType, L"image/jpeg")))
      {
        *pstOut = pstInfo[uI].stClsid;
        bFound = DM_TRUE;
        break;
      }
    }
  }
  dm_free_tag(pstInfo);
  return bFound;
}

static void bf__win_gdip_ensure_locked(void)
{
  bf__gdip_startup_fn pfStartup = NULL;
  bf__gdip_shutdown_fn pfShutdown = NULL;
  bf__gdip_enc_size_fn pfEncSize = NULL;
  bf__gdip_enc_list_fn pfEncList = NULL;
  bf__gdip_startup_in_st stIn;
  HMODULE hMod = NULL;

  memset(&g_stBfGdip, 0, sizeof(g_stBfGdip));
  g_stBfGdip.bAttempted = DM_TRUE;
  hMod = LoadLibraryW(L"gdiplus.dll");
  if (NULL == hMod)
  {
    return;
  }
  if ((DM_FALSE == bf__win_load_sym(hMod, "GdiplusStartup", &pfStartup)) ||
      (DM_FALSE == bf__win_load_sym(hMod, "GdiplusShutdown", &pfShutdown)) ||
      (DM_FALSE == bf__win_load_sym(hMod, "GdipCreateBitmapFromHBITMAP", &g_stBfGdip.pfFromHbmp)) ||
      (DM_FALSE == bf__win_load_sym(hMod, "GdipGetImageEncodersSize", &pfEncSize)) ||
      (DM_FALSE == bf__win_load_sym(hMod, "GdipGetImageEncoders", &pfEncList)) ||
      (DM_FALSE == bf__win_load_sym(hMod, "GdipSaveImageToFile", &g_stBfGdip.pfSaveFile)) ||
      (DM_FALSE == bf__win_load_sym(hMod, "GdipDisposeImage", &g_stBfGdip.pfDispose)))
  {
    (void)FreeLibrary(hMod);
    memset(&g_stBfGdip, 0, sizeof(g_stBfGdip));
    g_stBfGdip.bAttempted = DM_TRUE;
    return;
  }
  memset(&stIn, 0, sizeof(stIn));
  stIn.u32Version = 1u;
  if (0 != pfStartup(&g_stBfGdip.ulToken, &stIn, NULL))
  {
    (void)FreeLibrary(hMod);
    memset(&g_stBfGdip, 0, sizeof(g_stBfGdip));
    g_stBfGdip.bAttempted = DM_TRUE;
    return;
  }
  if (DM_FALSE == bf__win_find_jpeg_clsid(pfEncSize, pfEncList, &g_stBfGdip.stJpegClsid))
  {
    pfShutdown(g_stBfGdip.ulToken);
    (void)FreeLibrary(hMod);
    memset(&g_stBfGdip, 0, sizeof(g_stBfGdip));
    g_stBfGdip.bAttempted = DM_TRUE;
    return;
  }
  g_stBfGdip.hMod = hMod;
  g_stBfGdip.pfShutdown = pfShutdown;
  g_stBfGdip.bReady = DM_TRUE;
}

static bool_t bf__win_save_jpeg_gdip(dm_in HBITMAP hBmp, dm_in const WCHAR *pwPath)
{
  static const GUID s_stEncQuality = {
      0x1d5be4b5u, 0xfa4au, 0x452du, {0x9cu, 0xddu, 0x5du, 0xb3u, 0x51u, 0x05u, 0xe7u, 0xebu}};
  void *pvImg = NULL;
  ULONG ulQuality = BF__SCR_JPEG_QUALITY;
  bf__gdip_enc_params_st stParams;
  int iSt = -1;
  bool_t bOk = DM_FALSE;

  AcquireSRWLockShared(&g_stBfGdipLock);
  if (DM_FALSE == g_stBfGdip.bAttempted)
  {
    ReleaseSRWLockShared(&g_stBfGdipLock);
    AcquireSRWLockExclusive(&g_stBfGdipLock);
    if (DM_FALSE == g_stBfGdip.bAttempted)
    {
      bf__win_gdip_ensure_locked();
    }
    ReleaseSRWLockExclusive(&g_stBfGdipLock);
    AcquireSRWLockShared(&g_stBfGdipLock);
  }
  if (DM_TRUE == g_stBfGdip.bReady)
  {
    if ((0 == g_stBfGdip.pfFromHbmp(hBmp, NULL, &pvImg)) && (NULL != pvImg))
    {
      memset(&stParams, 0, sizeof(stParams));
      stParams.uCount = 1u;
      stParams.astParam[0].stGuid = s_stEncQuality;
      stParams.astParam[0].ulNumValues = 1u;
      stParams.astParam[0].ulType = BF__SCR_GDIP_ENC_LONG;
      stParams.astParam[0].pvValue = &ulQuality;
      iSt = g_stBfGdip.pfSaveFile(pvImg, pwPath, &g_stBfGdip.stJpegClsid, &stParams);
      (void)g_stBfGdip.pfDispose(pvImg);
      bOk = (0 == iSt) ? DM_TRUE : DM_FALSE;
    }
  }
  ReleaseSRWLockShared(&g_stBfGdipLock);
  return bOk;
}

static bool_t bf__win_write_all(dm_in HANDLE hFile, dm_in const void *pvBuf, dm_in DWORD dwLen)
{
  const BYTE *pu8Cur = (const BYTE *)pvBuf;
  DWORD dwRem = dwLen;

  while (dwRem > 0u)
  {
    DWORD dwW = 0u;
    if (!WriteFile(hFile, pu8Cur, dwRem, &dwW, NULL) || (0u == dwW))
    {
      return DM_FALSE;
    }
    pu8Cur += dwW;
    dwRem -= dwW;
  }
  return DM_TRUE;
}

static bool_t bf__win_save_bmp_file(dm_in HDC hScreen, dm_in HBITMAP hBmp, dm_in uint32 u32W,
                                    dm_in uint32 u32H, dm_in const WCHAR *pwPath)
{
  uint64 u64Stride = (((uint64)u32W * 3ULL) + 3ULL) & ~3ULL;
  uint64 u64ImgBytes = u64Stride * (uint64)u32H;
  DWORD dwImgBytes = 0u;
  BITMAPINFO stBi;
  BITMAPFILEHEADER stFh;
  void *pvPixels = NULL;
  HANDLE hFile = INVALID_HANDLE_VALUE;
  bool_t bOk = DM_FALSE;

  if ((0u == u32W) || (0u == u32H) || (u64ImgBytes > (uint64)BF__SCR_MAX_BMP_BYTES))
  {
    return DM_FALSE;
  }
  dwImgBytes = (DWORD)u64ImgBytes;
  pvPixels = dm_malloc_tag((size_t)dwImgBytes, DM_MEM_TAG_SCENARIO);
  if (NULL == pvPixels)
  {
    return DM_FALSE;
  }
  memset(&stBi, 0, sizeof(stBi));
  stBi.bmiHeader.biSize = (DWORD)sizeof(BITMAPINFOHEADER);
  stBi.bmiHeader.biWidth = (LONG)u32W;
  stBi.bmiHeader.biHeight = (LONG)u32H;
  stBi.bmiHeader.biPlanes = 1u;
  stBi.bmiHeader.biBitCount = 24u;
  stBi.bmiHeader.biCompression = BI_RGB;
  stBi.bmiHeader.biSizeImage = dwImgBytes;

  if ((int)u32H == GetDIBits(hScreen, hBmp, 0u, (UINT)u32H, pvPixels, &stBi, DIB_RGB_COLORS))
  {
    memset(&stFh, 0, sizeof(stFh));
    stFh.bfType = 0x4D42u;
    stFh.bfOffBits = (DWORD)(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER));
    stFh.bfSize = stFh.bfOffBits + dwImgBytes;
    hFile =
        CreateFileW(pwPath, GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (INVALID_HANDLE_VALUE != hFile)
    {
      bOk =
          ((DM_TRUE == bf__win_write_all(hFile, &stFh, (DWORD)sizeof(stFh))) &&
           (DM_TRUE == bf__win_write_all(hFile, &stBi.bmiHeader, (DWORD)sizeof(stBi.bmiHeader))) &&
           (DM_TRUE == bf__win_write_all(hFile, pvPixels, dwImgBytes)))
              ? DM_TRUE
              : DM_FALSE;
      (void)CloseHandle(hFile);
    }
  }
  dm_free_tag(pvPixels);
  return bOk;
}

int bf_cua_screen_capture_file(dm_in const char *pcOutPath, dm_in uint32 u32MaxWidth,
                               dm_out bf_cua_screen_cap_res_st *pstRes)
{
  WCHAR awPath[MAX_PATH * 2];
  HDC hScreen = NULL;
  HDC hMemDC = NULL;
  HBITMAP hBmp = NULL;
  HGDIOBJ hOld = NULL;
  int iSrcW = 0;
  int iSrcH = 0;
  uint32 u32OutW = 0u;
  uint32 u32OutH = 0u;
  BOOL bBlit = FALSE;
  int iRc = DM_IO;

  if (NULL != pstRes)
  {
    memset(pstRes, 0, sizeof(*pstRes));
  }
  if ((NULL == pcOutPath) || ('\0' == pcOutPath[0]) || (NULL == pstRes))
  {
    return DM_INVALID;
  }
  if (0 == MultiByteToWideChar(CP_UTF8, 0u, pcOutPath, -1, awPath,
                               (int)(sizeof(awPath) / sizeof(awPath[0]))))
  {
    return DM_INVALID;
  }

  hScreen = GetDC(NULL);
  if (NULL == hScreen)
  {
    return DM_PERM;
  }
  iSrcW = GetDeviceCaps(hScreen, HORZRES);
  iSrcH = GetDeviceCaps(hScreen, VERTRES);
  if ((iSrcW <= 0) || (iSrcH <= 0))
  {
    iSrcW = GetSystemMetrics(SM_CXSCREEN);
    iSrcH = GetSystemMetrics(SM_CYSCREEN);
  }
  if ((iSrcW <= 0) || (iSrcH <= 0))
  {
    (void)ReleaseDC(NULL, hScreen);
    return DM_PERM;
  }

  u32OutW = (uint32)iSrcW;
  u32OutH = (uint32)iSrcH;
  if ((u32MaxWidth > 0u) && (u32OutW > u32MaxWidth))
  {
    u32OutH = (uint32)(((uint64)u32OutH * (uint64)u32MaxWidth) / (uint64)u32OutW);
    if (0u == u32OutH)
    {
      u32OutH = 1u;
    }
    u32OutW = u32MaxWidth;
  }

  hMemDC = CreateCompatibleDC(hScreen);
  hBmp = (NULL != hMemDC) ? CreateCompatibleBitmap(hScreen, (int)u32OutW, (int)u32OutH) : NULL;
  if ((NULL == hMemDC) || (NULL == hBmp))
  {
    if (NULL != hBmp)
    {
      (void)DeleteObject(hBmp);
    }
    if (NULL != hMemDC)
    {
      (void)DeleteDC(hMemDC);
    }
    (void)ReleaseDC(NULL, hScreen);
    return DM_IO;
  }

  hOld = SelectObject(hMemDC, hBmp);
  if ((u32OutW == (uint32)iSrcW) && (u32OutH == (uint32)iSrcH))
  {
    bBlit = BitBlt(hMemDC, 0, 0, iSrcW, iSrcH, hScreen, 0, 0, SRCCOPY | CAPTUREBLT);
  }
  else
  {
    (void)SetStretchBltMode(hMemDC, HALFTONE);
    (void)SetBrushOrgEx(hMemDC, 0, 0, NULL);
    bBlit = StretchBlt(hMemDC, 0, 0, (int)u32OutW, (int)u32OutH, hScreen, 0, 0, iSrcW, iSrcH,
                       SRCCOPY | CAPTUREBLT);
  }
  (void)SelectObject(hMemDC, hOld);

  if (!bBlit)
  {
    iRc = DM_PERM;
  }
  else if (DM_TRUE == bf__win_save_jpeg_gdip(hBmp, awPath))
  {
    pstRes->u32Width = u32OutW;
    pstRes->u32Height = u32OutH;
    memcpy(pstRes->acMime, "image/jpeg", 11u);
    iRc = DM_OK;
  }
  else if (DM_TRUE == bf__win_save_bmp_file(hScreen, hBmp, u32OutW, u32OutH, awPath))
  {
    pstRes->u32Width = u32OutW;
    pstRes->u32Height = u32OutH;
    memcpy(pstRes->acMime, "image/bmp", 10u);
    iRc = DM_OK;
  }

  (void)DeleteObject(hBmp);
  (void)DeleteDC(hMemDC);
  (void)ReleaseDC(NULL, hScreen);
  return iRc;
}

int bf_cua_screen_primary_bounds(dm_out uint32 *pu32Width, dm_out uint32 *pu32Height)
{
  int iW = 0;
  int iH = 0;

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
  iW = GetSystemMetrics(SM_CXSCREEN);
  iH = GetSystemMetrics(SM_CYSCREEN);
  if ((iW <= 0) || (iH <= 0))
  {
    return DM_FAILD;
  }
  *pu32Width = (uint32)iW;
  *pu32Height = (uint32)iH;
  return DM_OK;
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
  AcquireSRWLockExclusive(&g_stBfGdipLock);
  if (DM_TRUE == g_stBfGdip.bReady)
  {
    if (NULL != g_stBfGdip.pfShutdown)
    {
      g_stBfGdip.pfShutdown(g_stBfGdip.ulToken);
    }
    if (NULL != g_stBfGdip.hMod)
    {
      (void)FreeLibrary(g_stBfGdip.hMod);
    }
  }
  memset(&g_stBfGdip, 0, sizeof(g_stBfGdip));
  ReleaseSRWLockExclusive(&g_stBfGdipLock);
}

#else

extern int g_iBfCuaScreenWinStub;

#endif /* _WIN32 */
