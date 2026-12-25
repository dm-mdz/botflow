/**
 ******************************************************************************
 * @file    screen_plat.c
 * @brief   DM Windows 平台桌面原生 GDI 截屏（优先 GDI+ JPEG 编码，自动回退
 *          24-bit BMP）与运行平台标识实现。仅在 Windows 平台编译。
 ******************************************************************************
 */

#if defined(_WIN32)

#include <dm/screen.h>
#include <dm.h>

#include <windows.h>

#include <string.h>
#include <wchar.h>

#ifndef CAPTUREBLT
#define CAPTUREBLT 0x40000000u
#endif

#define DM__SCR_GDIP_ENC_LONG 4u
#define DM__SCR_JPEG_QUALITY 68u
#define DM__SCR_MAX_BMP_BYTES (3u * 1024u * 1024u)

typedef struct dm__gdip_startup_in
{
  UINT32 u32Version;
  void *pvDebugCb;
  BOOL bSuppressBgThread;
  BOOL bSuppressExtCodecs;
} dm__gdip_startup_in_st;

typedef struct dm__gdip_enc_param
{
  GUID stGuid;
  ULONG ulNumValues;
  ULONG ulType;
  void *pvValue;
} dm__gdip_enc_param_st;

typedef struct dm__gdip_enc_params
{
  UINT uCount;
  dm__gdip_enc_param_st astParam[1];
} dm__gdip_enc_params_st;

typedef struct dm__gdip_codec_info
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
} dm__gdip_codec_info_st;

typedef int(WINAPI *dm__gdip_startup_fn)(ULONG_PTR *pulToken, const dm__gdip_startup_in_st *pstIn,
                                         void *pvOut);
typedef void(WINAPI *dm__gdip_shutdown_fn)(ULONG_PTR ulToken);
typedef int(WINAPI *dm__gdip_from_hbmp_fn)(HBITMAP hBmp, HPALETTE hPal, void **ppvImg);
typedef int(WINAPI *dm__gdip_enc_size_fn)(UINT *puNum, UINT *puSize);
typedef int(WINAPI *dm__gdip_enc_list_fn)(UINT uNum, UINT uSize, dm__gdip_codec_info_st *pstList);
typedef int(WINAPI *dm__gdip_save_file_fn)(void *pvImg, const WCHAR *pwPath, const CLSID *pstClsid,
                                           const dm__gdip_enc_params_st *pstParams);
typedef int(WINAPI *dm__gdip_dispose_fn)(void *pvImg);

typedef struct dm__gdip_api
{
  bool_t bReady;
  HMODULE hMod;
  ULONG_PTR ulToken;
  CLSID stJpegClsid;
  dm__gdip_from_hbmp_fn pfFromHbmp;
  dm__gdip_save_file_fn pfSaveFile;
  dm__gdip_dispose_fn pfDispose;
} dm__gdip_api_st;

static INIT_ONCE g_stDmGdipOnce = INIT_ONCE_STATIC_INIT;
static dm__gdip_api_st g_stDmGdip;

static bool_t dm__win_load_sym(dm_in HMODULE hMod, dm_in const char *pcName, dm_out void *pvFnOut)
{
  FARPROC pfn = GetProcAddress(hMod, pcName);
  if (NULL == pfn)
  {
    return DM_FALSE;
  }
  memcpy(pvFnOut, &pfn, sizeof(pfn));
  return DM_TRUE;
}

static bool_t dm__win_find_jpeg_clsid(dm_in dm__gdip_enc_size_fn pfSize,
                                      dm_in dm__gdip_enc_list_fn pfList, dm_out CLSID *pstOut)
{
  UINT uNum = 0u;
  UINT uBytes = 0u;
  UINT uI = 0u;
  dm__gdip_codec_info_st *pstInfo = NULL;
  bool_t bFound = DM_FALSE;

  if ((0 != pfSize(&uNum, &uBytes)) || (0u == uNum) || (uBytes < sizeof(*pstInfo)))
  {
    return DM_FALSE;
  }
  pstInfo = (dm__gdip_codec_info_st *)HeapAlloc(GetProcessHeap(), 0u, (SIZE_T)uBytes);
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
  (void)HeapFree(GetProcessHeap(), 0u, pstInfo);
  return bFound;
}

static BOOL CALLBACK dm__win_gdip_init_once(PINIT_ONCE pstOnce, PVOID pvParam, PVOID *ppvCtx)
{
  dm__gdip_startup_fn pfStartup = NULL;
  dm__gdip_shutdown_fn pfShutdown = NULL;
  dm__gdip_enc_size_fn pfEncSize = NULL;
  dm__gdip_enc_list_fn pfEncList = NULL;
  dm__gdip_startup_in_st stIn;
  HMODULE hMod = NULL;

  (void)pstOnce;
  (void)pvParam;
  (void)ppvCtx;
  memset(&g_stDmGdip, 0, sizeof(g_stDmGdip));
  hMod = LoadLibraryW(L"gdiplus.dll");
  if (NULL == hMod)
  {
    return TRUE;
  }
  if ((DM_FALSE == dm__win_load_sym(hMod, "GdiplusStartup", &pfStartup)) ||
      (DM_FALSE == dm__win_load_sym(hMod, "GdiplusShutdown", &pfShutdown)) ||
      (DM_FALSE == dm__win_load_sym(hMod, "GdipCreateBitmapFromHBITMAP", &g_stDmGdip.pfFromHbmp)) ||
      (DM_FALSE == dm__win_load_sym(hMod, "GdipGetImageEncodersSize", &pfEncSize)) ||
      (DM_FALSE == dm__win_load_sym(hMod, "GdipGetImageEncoders", &pfEncList)) ||
      (DM_FALSE == dm__win_load_sym(hMod, "GdipSaveImageToFile", &g_stDmGdip.pfSaveFile)) ||
      (DM_FALSE == dm__win_load_sym(hMod, "GdipDisposeImage", &g_stDmGdip.pfDispose)))
  {
    (void)FreeLibrary(hMod);
    return TRUE;
  }
  memset(&stIn, 0, sizeof(stIn));
  stIn.u32Version = 1u;
  if (0 != pfStartup(&g_stDmGdip.ulToken, &stIn, NULL))
  {
    (void)FreeLibrary(hMod);
    return TRUE;
  }
  if (DM_FALSE == dm__win_find_jpeg_clsid(pfEncSize, pfEncList, &g_stDmGdip.stJpegClsid))
  {
    pfShutdown(g_stDmGdip.ulToken);
    g_stDmGdip.ulToken = 0u;
    (void)FreeLibrary(hMod);
    return TRUE;
  }
  g_stDmGdip.hMod = hMod;
  g_stDmGdip.bReady = DM_TRUE;
  return TRUE;
}

static bool_t dm__win_save_jpeg_gdip(dm_in HBITMAP hBmp, dm_in const WCHAR *pwPath)
{
  static const GUID s_stEncQuality = {
      0x1d5be4b5u, 0xfa4au, 0x452du, {0x9cu, 0xddu, 0x5du, 0xb3u, 0x51u, 0x05u, 0xe7u, 0xebu}};
  void *pvImg = NULL;
  ULONG ulQuality = DM__SCR_JPEG_QUALITY;
  dm__gdip_enc_params_st stParams;
  int iSt = -1;

  (void)InitOnceExecuteOnce(&g_stDmGdipOnce, dm__win_gdip_init_once, NULL, NULL);
  if (DM_FALSE == g_stDmGdip.bReady)
  {
    return DM_FALSE;
  }
  if ((0 != g_stDmGdip.pfFromHbmp(hBmp, NULL, &pvImg)) || (NULL == pvImg))
  {
    return DM_FALSE;
  }
  memset(&stParams, 0, sizeof(stParams));
  stParams.uCount = 1u;
  stParams.astParam[0].stGuid = s_stEncQuality;
  stParams.astParam[0].ulNumValues = 1u;
  stParams.astParam[0].ulType = DM__SCR_GDIP_ENC_LONG;
  stParams.astParam[0].pvValue = &ulQuality;
  iSt = g_stDmGdip.pfSaveFile(pvImg, pwPath, &g_stDmGdip.stJpegClsid, &stParams);
  (void)g_stDmGdip.pfDispose(pvImg);
  return (0 == iSt) ? DM_TRUE : DM_FALSE;
}

static bool_t dm__win_write_all(dm_in HANDLE hFile, dm_in const void *pvBuf, dm_in DWORD dwLen)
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

static bool_t dm__win_save_bmp_file(dm_in HDC hScreen, dm_in HBITMAP hBmp, dm_in uint32 u32W,
                                    dm_in uint32 u32H, dm_in const WCHAR *pwPath)
{
  DWORD dwStride = ((DWORD)u32W * 3u + 3u) & ~3u;
  DWORD dwImgBytes = dwStride * (DWORD)u32H;
  BITMAPINFO stBi;
  BITMAPFILEHEADER stFh;
  void *pvPixels = NULL;
  HANDLE hFile = INVALID_HANDLE_VALUE;
  bool_t bOk = DM_FALSE;

  if ((0u == u32W) || (0u == u32H) || (dwImgBytes > DM__SCR_MAX_BMP_BYTES))
  {
    return DM_FALSE;
  }
  pvPixels = HeapAlloc(GetProcessHeap(), 0u, (SIZE_T)dwImgBytes);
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
          ((DM_TRUE == dm__win_write_all(hFile, &stFh, (DWORD)sizeof(stFh))) &&
           (DM_TRUE == dm__win_write_all(hFile, &stBi.bmiHeader, (DWORD)sizeof(stBi.bmiHeader))) &&
           (DM_TRUE == dm__win_write_all(hFile, pvPixels, dwImgBytes)))
              ? DM_TRUE
              : DM_FALSE;
      (void)CloseHandle(hFile);
    }
  }
  (void)HeapFree(GetProcessHeap(), 0u, pvPixels);
  return bOk;
}

const char *dm_os_platform_tag(void)
{
  return "windows";
}

int dm_screen_capture_file(dm_in const char *pcOutPath, dm_in uint32 u32MaxWidth,
                           dm_out dm_screen_cap_res_st *pstRes)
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

  if ((NULL == pcOutPath) || ('\0' == pcOutPath[0]) || (NULL == pstRes))
  {
    return DM_INVALID;
  }
  memset(pstRes, 0, sizeof(*pstRes));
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
      (void)DeleteObject(hBmp);
    if (NULL != hMemDC)
      (void)DeleteDC(hMemDC);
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
  else if (DM_TRUE == dm__win_save_jpeg_gdip(hBmp, awPath))
  {
    pstRes->u32Width = u32OutW;
    pstRes->u32Height = u32OutH;
    memcpy(pstRes->acMime, "image/jpeg", 11u);
    iRc = DM_OK;
  }
  else if (DM_TRUE == dm__win_save_bmp_file(hScreen, hBmp, u32OutW, u32OutH, awPath))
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

int dm_screen_primary_bounds(dm_out uint32 *pu32Width, dm_out uint32 *pu32Height)
{
  int iW = 0;
  int iH = 0;

  if ((NULL == pu32Width) || (NULL == pu32Height))
  {
    return DM_INVALID;
  }
  iW = GetSystemMetrics(SM_CXSCREEN);
  iH = GetSystemMetrics(SM_CYSCREEN);
  if ((iW <= 0) || (iH <= 0))
  {
    *pu32Width = 0u;
    *pu32Height = 0u;
    return DM_FAILD;
  }
  *pu32Width = (uint32)iW;
  *pu32Height = (uint32)iH;
  return DM_OK;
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

extern int g_iDmScreenWinStub;

#endif /* _WIN32 */
