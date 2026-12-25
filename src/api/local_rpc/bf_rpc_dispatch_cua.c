/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_cua.c
 * @brief   P0-13 远控画布 CUA 按需录屏流（stream_start/stream_stop/capture）实现：
 *          - 未开启接管时严格 0 定时器 / 0 CPU；
 *          - 截屏严格在 dm_queue_work 工作线程内执行，无屏幕录制权限立即推送
 *            cua_state(permission_denied) 并停定时器，绝不卡死。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.cua"

#include "bf_rpc_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/tool/bf_biz_tool.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"

#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/proc_ext.h>
#include <dm/screen.h>

#include <stdio.h>
#include <string.h>

#define BF_CUA_STREAM_INTERVAL_MS 500u
#define BF_CUA_FRAME_MAX_BYTES (4u * 1024u * 1024u)

/* BF-390: 按运行平台返回精准截屏失败文案，禁止在 Windows/Linux 误报 macOS 屏幕录制权限 */
const char *bf__rpc_cua_capture_err_msg(dm_in const char *pcPlatform, dm_in int iRc)
{
  const char *pcPlat = ((NULL != pcPlatform) && ('\0' != pcPlatform[0])) ? pcPlatform : "unknown";

  if (0 == strcmp(pcPlat, "macos"))
  {
    return "缺少屏幕录制权限，请在系统设置→隐私与安全性→屏幕录制中授权 BotFlow";
  }
  if (0 == strcmp(pcPlat, "windows"))
  {
    if (DM_PERM == iRc)
    {
      return "Windows 桌面截屏失败（可能处于锁屏、UAC 安全桌面或无图形会话），请解锁桌面后重试";
    }
    return "Windows 桌面截屏失败，请确认当前会话处于活跃图形桌面后重试";
  }
  if (0 == strcmp(pcPlat, "linux"))
  {
    if (DM_UNSUPPORTED == iRc)
    {
      return "Linux 桌面缺少可用截屏后端（Wayland 请安装 grim/gnome-screenshot 或切换 X11 "
             "会话并安装 scrot）";
    }
    return "Linux 桌面截屏权限被拒绝或当前无活跃图形桌面会话";
  }
  return "桌面截屏失败，当前系统不支持或无可用图形桌面会话";
}

/* ========================================================================== */
/* 1. CUA 按需录屏流（stream_start / stream_stop / capture）                  */
/* ========================================================================== */

typedef struct bf__cua_capture_work
{
  dm_work_st stWork;
  uint32 u32Seq;
  bool_t bIsInitialStart;
  bool_t bSingleCapture;
  bool_t bNeedRawJpeg;
  bool_t bNeedLocalDataUrl;
  char acTargetDev[64];
  char acTmpFile[256];
  char acMime[32];
  char acErrMsg[192];
  int iRc;
  bool_t bPermDenied;
  uint32 u32Width;
  uint32 u32Height;
  int64 i64StartMs;
  int64 i64LatencyMs;
  char *pcDataUrl;
  uint8 *pu8RawJpeg;
  size_t uRawJpegLen;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__cua_capture_work_st;

static void bf__cb_on_timer_closed(dm_io dm_handle_st *pstH)
{
  if (NULL != pstH)
    dm_free_tag(pstH);
}

typedef struct bf__cua_stream_mgr
{
  bool_t bStreaming;
  bool_t bLocalUiSubscribed;
  bool_t bCaptureInFlight;
  uint32 u32FrameSeq;
  char acTargetDev[64];
  char acActivePeerCaller[64];
  dm_timer_st *pstTimer;
} bf__cua_stream_mgr_st;

static bf__cua_stream_mgr_st g_stCuaStream;
static bf_dfx_rl_bucket_st s_stCuaCapFailRl;

static bool_t bf__cua_env_match(dm_in const char *pcName, dm_in const char *pcExpectOpt)
{
  char acBuf[128];
  size_t uSz = sizeof(acBuf);

  if ((NULL == pcName) || ('\0' == pcName[0]))
    return DM_FALSE;
  acBuf[0] = '\0';
  if (0 != dm_os_getenv(pcName, acBuf, &uSz))
    return DM_FALSE;
  return (NULL != pcExpectOpt) ? ((0 == strcmp(acBuf, pcExpectOpt)) ? DM_TRUE : DM_FALSE)
                               : (('\0' != acBuf[0]) ? DM_TRUE : DM_FALSE);
}

bool_t bf__rpc_cua_has_local_sub(void)
{
  return g_stCuaStream.bLocalUiSubscribed;
}

void bf__rpc_cua_set_peer_caller(dm_in const char *pcSrcPeerID)
{
  if ((NULL != pcSrcPeerID) && ('\0' != pcSrcPeerID[0]))
  {
    bf_str_copy(g_stCuaStream.acActivePeerCaller, sizeof(g_stCuaStream.acActivePeerCaller),
                pcSrcPeerID);
  }
  else
  {
    g_stCuaStream.acActivePeerCaller[0] = '\0';
  }
}

const char *bf__rpc_cua_get_peer_caller(void)
{
  return ('\0' != g_stCuaStream.acActivePeerCaller[0]) ? g_stCuaStream.acActivePeerCaller : NULL;
}

static bool_t bf__cb_bin_exists(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_FALSE;
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL))
  {
    uint64 u64Mode = (uint64)dm_fs_get_statbuf(&stFs)->st_mode;
    if (0100000u == (u64Mode & 0170000u))
      bOk = DM_TRUE;
  }
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

static void bf__cb_parse_jpeg_dims(dm_in const uint8 *pu8, dm_in size_t uLen, dm_out uint32 *pu32W,
                                   dm_out uint32 *pu32H)
{
  size_t uPos = 2u;
  *pu32W = 0u;
  *pu32H = 0u;
  if ((NULL == pu8) || (uLen < 16u) || (0xFFu != pu8[0]) || (0xD8u != pu8[1]))
    return;
  while ((uPos + 9u) < uLen)
  {
    uint8 u8Marker = 0u;
    uint16 u16SegLen = 0u;
    if (0xFFu != pu8[uPos])
      break;
    while ((uPos < uLen) && (0xFFu == pu8[uPos]))
      uPos++;
    if (uPos >= uLen)
      break;
    u8Marker = pu8[uPos++];
    if ((0xD9u == u8Marker) || (0xDAu == u8Marker))
      break;
    if ((uPos + 2u) > uLen)
      break;
    u16SegLen = (uint16)(((uint16)pu8[uPos] << 8u) | (uint16)pu8[uPos + 1u]);
    if ((u16SegLen < 2u) || ((uPos + (size_t)u16SegLen) > uLen))
      break;
    if ((0xC0u == u8Marker) || (0xC1u == u8Marker) || (0xC2u == u8Marker))
    {
      if ((uPos + 7u) < uLen)
      {
        *pu32H = ((uint32)pu8[uPos + 3u] << 8u) | (uint32)pu8[uPos + 4u];
        *pu32W = ((uint32)pu8[uPos + 5u] << 8u) | (uint32)pu8[uPos + 6u];
      }
      return;
    }
    uPos += (size_t)u16SegLen;
  }
}

static const char *bf__cb_detect_image_mime(dm_in const uint8 *pu8, dm_in size_t uLen,
                                            dm_in const char *pcMimeOpt)
{
  if ((NULL != pu8) && (uLen >= 8u) && (0x89u == pu8[0]) && ('P' == pu8[1]) && ('N' == pu8[2]) &&
      ('G' == pu8[3]))
    return "image/png";
  if ((NULL != pu8) && (uLen >= 3u) && (0xFFu == pu8[0]) && (0xD8u == pu8[1]) && (0xFFu == pu8[2]))
    return "image/jpeg";
  if ((NULL != pu8) && (uLen >= 2u) && ('B' == pu8[0]) && ('M' == pu8[1]))
    return "image/bmp";
  return ((NULL != pcMimeOpt) && ('\0' != pcMimeOpt[0])) ? pcMimeOpt : "image/png";
}

static void bf__cb_parse_image_dims(dm_in const uint8 *pu8, dm_in size_t uLen, dm_out uint32 *pu32W,
                                    dm_out uint32 *pu32H)
{
  *pu32W = 0u;
  *pu32H = 0u;
  if ((NULL == pu8) || (uLen < 16u))
  {
    return;
  }
  if ((uLen >= 24u) && (0x89u == pu8[0]) && ('P' == pu8[1]) && ('N' == pu8[2]) && ('G' == pu8[3]))
  {
    *pu32W = ((uint32)pu8[16] << 24u) | ((uint32)pu8[17] << 16u) | ((uint32)pu8[18] << 8u) |
             (uint32)pu8[19];
    *pu32H = ((uint32)pu8[20] << 24u) | ((uint32)pu8[21] << 16u) | ((uint32)pu8[22] << 8u) |
             (uint32)pu8[23];
    return;
  }
  if ((uLen >= 26u) && ('B' == pu8[0]) && ('M' == pu8[1]))
  {
    int32 i32W = (int32)((uint32)pu8[18] | ((uint32)pu8[19] << 8u) | ((uint32)pu8[20] << 16u) |
                         ((uint32)pu8[21] << 24u));
    int32 i32H = (int32)((uint32)pu8[22] | ((uint32)pu8[23] << 8u) | ((uint32)pu8[24] << 16u) |
                         ((uint32)pu8[25] << 24u));
    if (i32W > 0)
      *pu32W = (uint32)i32W;
    if (i32H < 0)
      i32H = -i32H;
    if (i32H > 0)
      *pu32H = (uint32)i32H;
    return;
  }
  bf__cb_parse_jpeg_dims(pu8, uLen, pu32W, pu32H);
}

char *bf__rpc_cua_encode_frame_data_url(dm_in const uint8 *pu8Raw, dm_in size_t uRawLen,
                                        dm_in const char *pcMimeOpt, dm_out uint32 *pu32WOut,
                                        dm_out uint32 *pu32HOut)
{
  static const char s_acB64[65] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const char *pcMime = bf__cb_detect_image_mime(pu8Raw, uRawLen, pcMimeOpt);
  char acPref[64];
  size_t uPrefLen = 0u;
  size_t uB64Len = ((uRawLen + 2u) / 3u) * 4u;
  char *pcOut = NULL;
  size_t uI = 0u;
  size_t uO = 0u;
  int iN = 0;

  if ((NULL == pu8Raw) || (0u == uRawLen))
  {
    return NULL;
  }
  if ((NULL != pu32WOut) && (NULL != pu32HOut) && ((0u == *pu32WOut) || (0u == *pu32HOut)))
  {
    bf__cb_parse_image_dims(pu8Raw, uRawLen, pu32WOut, pu32HOut);
  }
  iN = snprintf(acPref, sizeof(acPref), "data:%s;base64,", pcMime);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acPref)))
  {
    return NULL;
  }
  uPrefLen = (size_t)iN;
  pcOut = (char *)dm_malloc_tag(uPrefLen + uB64Len + 1u, BF_RPC_MEM_TAG);
  if (NULL == pcOut)
  {
    return NULL;
  }
  memcpy(pcOut, acPref, uPrefLen);
  uO = uPrefLen;
  for (uI = 0u; uI < uRawLen; uI += 3u)
  {
    uint32 u32A = (uint32)pu8Raw[uI];
    uint32 u32B = ((uI + 1u) < uRawLen) ? (uint32)pu8Raw[uI + 1u] : 0u;
    uint32 u32C = ((uI + 2u) < uRawLen) ? (uint32)pu8Raw[uI + 2u] : 0u;
    uint32 u32T = (u32A << 16u) | (u32B << 8u) | u32C;
    pcOut[uO++] = s_acB64[(u32T >> 18u) & 0x3Fu];
    pcOut[uO++] = s_acB64[(u32T >> 12u) & 0x3Fu];
    pcOut[uO++] = ((uI + 1u) < uRawLen) ? s_acB64[(u32T >> 6u) & 0x3Fu] : '=';
    pcOut[uO++] = ((uI + 2u) < uRawLen) ? s_acB64[u32T & 0x3Fu] : '=';
  }
  pcOut[uO] = '\0';
  return pcOut;
}

static int bf__cua_probe_cli_step_work(dm_io bf__cua_capture_work_st *pstW, dm_in const char *pcExe,
                                       dm_in const char *const *ppcArgs, dm_in const char *pcMime,
                                       dm_in const char *pcReqSubstrOpt,
                                       dm_io bool_t *pbToolExisted)
{
  char acOut[512];
  size_t uOutLen = 0u;
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  dm_fs_st stFs;
  int iRc = DM_NOT_FOUND;

  if (DM_FALSE == bf__cb_bin_exists(pcExe))
    return DM_NOT_FOUND;
  *pbToolExisted = DM_TRUE;
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  memset(acOut, 0, sizeof(acOut));
  stOpt.pcExe = pcExe;
  stOpt.ppcArgs = ppcArgs;
  stOpt.u32TimeoutMs = 3000u;
  stOpt.u32MaxOutBytes = sizeof(acOut) - 1u;
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_TRUE;
  iRc = dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut) - 1u, &uOutLen, &stRes);
  acOut[uOutLen] = '\0';
  if ((DM_OK == iRc) && (DM_FALSE == stRes.bTimedOut) && (0 == stRes.iExitCode) &&
      ((NULL == pcReqSubstrOpt) || (NULL != strstr(acOut, pcReqSubstrOpt))))
  {
    memset(&stFs, 0, sizeof(stFs));
    if ((0 == dm_fs_stat(NULL, &stFs, pstW->acTmpFile, NULL)) &&
        (dm_fs_get_statbuf(&stFs)->st_size > 32))
    {
      dm_fs_req_cleanup(&stFs);
      bf_str_copy(pstW->acMime, sizeof(pstW->acMime), pcMime);
      return DM_OK;
    }
    dm_fs_req_cleanup(&stFs);
  }
  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_unlink(NULL, &stFs, pstW->acTmpFile, NULL);
  dm_fs_req_cleanup(&stFs);
  return DM_PERM;
}

static int bf__cua_linux_capture_work(dm_io bf__cua_capture_work_st *pstW)
{
  bool_t bHasWayland = (bf__cua_env_match("WAYLAND_DISPLAY", NULL) ||
                        bf__cua_env_match("XDG_SESSION_TYPE", "wayland"))
                           ? DM_TRUE
                           : DM_FALSE;
  bool_t bHasX11 = bf__cua_env_match("DISPLAY", NULL);
  bool_t bToolExisted = DM_FALSE;

  if ((DM_FALSE == bHasWayland) && (DM_FALSE == bHasX11))
    return (pstW->bPermDenied = DM_FALSE), DM_UNSUPPORTED;
  if (DM_TRUE == bHasWayland)
  {
    const char *apcGrim[] = {"-t", "jpeg", "-q", "65", pstW->acTmpFile, NULL};
    const char *apcSpec[] = {"-b", "-n", "-o", pstW->acTmpFile, NULL};
    const char *apcGnome[] = {"-f", pstW->acTmpFile, NULL};
    const char *apcGdbus[] = {"call",          "--session",
                              "--dest",        "org.gnome.Shell.Screenshot",
                              "--object-path", "/org/gnome/Shell/Screenshot",
                              "--method",      "org.gnome.Shell.Screenshot.Screenshot",
                              "false",         "false",
                              pstW->acTmpFile, NULL};
    if ((DM_OK == bf__cua_probe_cli_step_work(pstW, "/usr/bin/grim", apcGrim, "image/jpeg", NULL,
                                              &bToolExisted)) ||
        (DM_OK == bf__cua_probe_cli_step_work(pstW, "/usr/bin/spectacle", apcSpec, "image/png",
                                              NULL, &bToolExisted)) ||
        (DM_OK == bf__cua_probe_cli_step_work(pstW, "/usr/bin/gnome-screenshot", apcGnome,
                                              "image/png", NULL, &bToolExisted)) ||
        (DM_OK == bf__cua_probe_cli_step_work(pstW, "/usr/bin/gdbus", apcGdbus, "image/png",
                                              "(true,", &bToolExisted)))
      return DM_OK;
    return (pstW->bPermDenied = DM_FALSE), DM_UNSUPPORTED;
  }
  {
    const char *apcScrot[] = {"-o", pstW->acTmpFile, NULL};
    const char *apcImport[] = {"-window", "root", pstW->acTmpFile, NULL};
    if ((DM_OK == bf__cua_probe_cli_step_work(pstW, "/usr/bin/scrot", apcScrot, "image/png", NULL,
                                              &bToolExisted)) ||
        (DM_OK == bf__cua_probe_cli_step_work(pstW, "/usr/bin/import", apcImport, "image/png", NULL,
                                              &bToolExisted)))
      return DM_OK;
  }
  pstW->bPermDenied = bToolExisted;
  return (DM_TRUE == bToolExisted) ? DM_PERM : DM_UNSUPPORTED;
}

static int bf__cua_capture_cli_work(dm_io bf__cua_capture_work_st *pstW)
{
  char acOut[512];
  size_t uOutLen = 0u;
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  int iRc = DM_PERM;

  if (DM_TRUE == bf__cb_bin_exists("/usr/sbin/screencapture"))
  {
    const char *apcArgs[] = {"-x", "-t", "jpg", pstW->acTmpFile, NULL};
    memset(&stOpt, 0, sizeof(stOpt));
    memset(&stRes, 0, sizeof(stRes));
    stOpt.u32TimeoutMs = 3000u;
    stOpt.u32MaxOutBytes = sizeof(acOut) - 1u;
    stOpt.bHideWindow = DM_TRUE;
    stOpt.bMergeStderr = DM_TRUE;
    stOpt.pcExe = "/usr/sbin/screencapture";
    stOpt.ppcArgs = apcArgs;
    iRc = dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut) - 1u, &uOutLen, &stRes);
    if ((DM_OK == iRc) && (DM_FALSE == stRes.bTimedOut) && (0 == stRes.iExitCode))
    {
      bf_str_copy(pstW->acMime, sizeof(pstW->acMime), "image/jpeg");
      if (DM_TRUE == bf__cb_bin_exists("/usr/bin/sips"))
      {
        const char *apcSips[] = {"-Z", "1280", "-s", "formatOptions", "65", pstW->acTmpFile, NULL};
        stOpt.pcExe = "/usr/bin/sips";
        stOpt.ppcArgs = apcSips;
        (void)dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut) - 1u, &uOutLen, &stRes);
      }
      return DM_OK;
    }
    pstW->bPermDenied = DM_TRUE;
    return DM_PERM;
  }
  return bf__cua_linux_capture_work(pstW);
}

static void bf__cua_try_shrink_jpeg_work(dm_io bf__cua_capture_work_st *pstW, dm_io char **ppcRaw,
                                         dm_io size_t *puRawLen)
{
  char acOut[256];
  size_t uOutLen = 0u;
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  char *pcRaw2 = NULL;
  size_t uRawLen2 = 0u;
  const char *apcSips[] = {"-Z", "960", "-s", "formatOptions", "60", pstW->acTmpFile, NULL};

  if ((DM_FALSE == pstW->bNeedRawJpeg) || (*puRawLen <= (240u * 1024u)) ||
      (DM_FALSE == bf__cb_bin_exists("/usr/bin/sips")))
  {
    return;
  }
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.pcExe = "/usr/bin/sips";
  stOpt.ppcArgs = apcSips;
  stOpt.u32TimeoutMs = 2000u;
  stOpt.u32MaxOutBytes = sizeof(acOut) - 1u;
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_TRUE;
  if ((DM_OK != dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut) - 1u, &uOutLen, &stRes)) ||
      (0 != stRes.iExitCode))
  {
    return;
  }
  if ((DM_OK == dm_fs_read_file(pstW->acTmpFile, BF_CUA_FRAME_MAX_BYTES, &pcRaw2, &uRawLen2)) &&
      (NULL != pcRaw2) && (uRawLen2 > 32u))
  {
    dm_free(*ppcRaw);
    *ppcRaw = pcRaw2;
    *puRawLen = uRawLen2;
    pstW->u32Width = 0u;
    pstW->u32Height = 0u;
    return;
  }
  if (NULL != pcRaw2)
  {
    dm_free(pcRaw2);
  }
}

static void bf__cua_capture_work(dm_io dm_work_st *pstWork)
{
  bf__cua_capture_work_st *pstW = container_of(pstWork, bf__cua_capture_work_st, stWork);
  dm_screen_cap_res_st stCapRes;
  char *pcRaw = NULL;
  size_t uRawLen = 0u;
  int iRc = DM_UNSUPPORTED;

  memset(&stCapRes, 0, sizeof(stCapRes));
  /* BF-390: 优先调用 DM 原生跨平台截屏（Windows GDI+JPEG/BMP），未内置时再走 CLI 工具 */
  iRc = dm_screen_capture_file(pstW->acTmpFile, 1280u, &stCapRes);
  if (DM_OK == iRc)
  {
    pstW->u32Width = stCapRes.u32Width;
    pstW->u32Height = stCapRes.u32Height;
    bf_str_copy(pstW->acMime, sizeof(pstW->acMime), stCapRes.acMime);
  }
  else if (DM_UNSUPPORTED == iRc)
  {
    iRc = bf__cua_capture_cli_work(pstW);
  }
  else
  {
    pstW->bPermDenied = (DM_PERM == iRc) ? DM_TRUE : DM_FALSE;
  }

  if (DM_OK == iRc)
  {
    if ((DM_OK == dm_fs_read_file(pstW->acTmpFile, BF_CUA_FRAME_MAX_BYTES, &pcRaw, &uRawLen)) &&
        (NULL != pcRaw) && (uRawLen > 32u))
    {
      bf__cua_try_shrink_jpeg_work(pstW, &pcRaw, &uRawLen);
      if ((0u == pstW->u32Width) || (0u == pstW->u32Height))
      {
        bf__cb_parse_image_dims((const uint8 *)pcRaw, uRawLen, &pstW->u32Width, &pstW->u32Height);
      }
      if (DM_TRUE == pstW->bNeedRawJpeg)
      {
        pstW->pu8RawJpeg = (uint8 *)dm_malloc_tag(uRawLen, BF_RPC_MEM_TAG);
        if (NULL != pstW->pu8RawJpeg)
        {
          memcpy(pstW->pu8RawJpeg, pcRaw, uRawLen);
          pstW->uRawJpegLen = uRawLen;
        }
        else
        {
          iRc = DM_ALLOC;
        }
      }
      if ((DM_OK == iRc) &&
          ((DM_TRUE == pstW->bNeedLocalDataUrl) || (DM_TRUE == pstW->bSingleCapture)))
      {
        pstW->pcDataUrl = bf__rpc_cua_encode_frame_data_url(
            (const uint8 *)pcRaw, uRawLen, pstW->acMime, &pstW->u32Width, &pstW->u32Height);
        if (NULL == pstW->pcDataUrl)
        {
          iRc = DM_ALLOC;
        }
      }
      dm_free(pcRaw);
    }
    else
    {
      if (NULL != pcRaw)
      {
        dm_free(pcRaw);
      }
      pstW->bPermDenied = DM_TRUE;
      iRc = DM_PERM;
    }
  }
  if (DM_OK != iRc)
  {
    bf_str_copy(pstW->acErrMsg, sizeof(pstW->acErrMsg),
                bf__rpc_cua_capture_err_msg(dm_os_platform_tag(), iRc));
  }

  {
    dm_fs_st stUnl;
    memset(&stUnl, 0, sizeof(stUnl));
    (void)dm_fs_unlink(NULL, &stUnl, pstW->acTmpFile, NULL);
    dm_fs_req_cleanup(&stUnl);
  }
  pstW->iRc = iRc;
  pstW->i64LatencyMs = bf_now_utc_ms() - pstW->i64StartMs;
  if (pstW->i64LatencyMs < 0)
    pstW->i64LatencyMs = 0;
}

void bf__cua_capture_emit_fail(dm_in int iRc, dm_in bool_t bPermDenied,
                               dm_in const char *pcTargetDev, dm_in const char *pcErrMsgOpt,
                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stPush;
  bf_jbuf_st stResp;
  bf_dfx_ctx_st stDfx;
  bool_t bUnsupported = (DM_UNSUPPORTED == iRc) ? DM_TRUE : DM_FALSE;
  bool_t bPerm = ((DM_FALSE == bUnsupported) && ((DM_TRUE == bPermDenied) || (DM_PERM == iRc)))
                     ? DM_TRUE
                     : DM_FALSE;
  const char *pcStatus = (DM_TRUE == bPerm) ? "permission_denied"
                                            : ((DM_TRUE == bUnsupported) ? "unsupported" : "error");
  const char *pcErrCode = (DM_TRUE == bUnsupported) ? "DM_UNSUPPORTED" : "DM_PERM";
  const char *pcErrMsg = ((NULL != pcErrMsgOpt) && ('\0' != pcErrMsgOpt[0]))
                             ? pcErrMsgOpt
                             : bf__rpc_cua_capture_err_msg(dm_os_platform_tag(), iRc);

  if (DM_TRUE == g_stCuaStream.bStreaming)
  {
    bf__rpc_cua_stream_stop_internal(DM_FALSE);
  }
  memset(&stDfx, 0, sizeof(stDfx));
  stDfx.pcOp = "CUA_CAPTURE_FAIL";
  stDfx.i32Rc = iRc;
  BF_DFX_WARN_RL(&s_stCuaCapFailRl, 60000ULL, 5u, &stDfx, "rc=%d perm=%d unsup=%d", iRc, (int)bPerm,
                 (int)bUnsupported);

  bf__jbuf_init(&stPush, 384u);
  bf__jbuf_append(&stPush, "{\"kind\":\"cua_state\"");
  bf__jbuf_kv_str(&stPush, DM_TRUE, "status", pcStatus);
  bf__jbuf_kv_bool(&stPush, DM_TRUE, "permission_denied", bPerm);
  bf__jbuf_kv_bool(&stPush, DM_TRUE, "unsupported", bUnsupported);
  bf__jbuf_kv_str(&stPush, DM_TRUE, "error_code", pcErrCode);
  bf__jbuf_kv_str(&stPush, DM_TRUE, "target_device_id", (NULL != pcTargetDev) ? pcTargetDev : "");
  bf__jbuf_kv_str(&stPush, DM_TRUE, "error", pcErrMsg);
  bf__jbuf_append(&stPush, "}");
  if (NULL != stPush.pcBuf)
  {
    (void)push_emit(BF_TOPIC_TOOL_STATE, "cua_state", stPush.pcBuf, (uint32)stPush.uLen);
    bf__rpc_peer_stream_cua_state_broadcast(stPush.pcBuf, stPush.uLen);
  }
  bf__jbuf_fini(&stPush);

  if (NULL != pfDone)
  {
    bf__jbuf_init(&stResp, 384u);
    bf__jbuf_append(&stResp, "{");
    bf__jbuf_kv_bool(&stResp, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_bool(&stResp, DM_TRUE, "streaming", DM_FALSE);
    bf__jbuf_kv_bool(&stResp, DM_TRUE, "permission_denied", bPerm);
    bf__jbuf_kv_bool(&stResp, DM_TRUE, "unsupported", bUnsupported);
    bf__jbuf_kv_str(&stResp, DM_TRUE, "status", pcStatus);
    bf__jbuf_kv_str(&stResp, DM_TRUE, "error_code", pcErrCode);
    bf__jbuf_kv_str(&stResp, DM_TRUE, "error", pcErrMsg);
    bf__jbuf_append(&stResp, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stResp);
  }
}

static void bf__cua_capture_after(dm_io dm_work_st *pstWork, dm_in int iStatus)
{
  bf__cua_capture_work_st *pstW = container_of(pstWork, bf__cua_capture_work_st, stWork);
  bf_jbuf_st stPush;
  bf_jbuf_st stResp;
  bool_t bOk = ((0 == iStatus) && (DM_OK == pstW->iRc) &&
                ((NULL != pstW->pcDataUrl) || (NULL != pstW->pu8RawJpeg)))
                   ? DM_TRUE
                   : DM_FALSE;

  g_stCuaStream.bCaptureInFlight = DM_FALSE;

  if (DM_TRUE == bOk)
  {
    if ((NULL != pstW->pu8RawJpeg) && (pstW->uRawJpegLen > 0u))
    {
      bf__rpc_peer_stream_cua_broadcast(pstW->pu8RawJpeg, pstW->uRawJpegLen, pstW->u32Seq,
                                        (uint16)pstW->u32Width, (uint16)pstW->u32Height,
                                        (uint32)pstW->i64LatencyMs);
    }
    if (NULL != pstW->pcDataUrl)
    {
      bf__jbuf_init(&stPush, strlen(pstW->pcDataUrl) + 256u);
      bf__jbuf_append(&stPush, "{\"kind\":\"cua_frame\"");
      bf__jbuf_kv_str(&stPush, DM_TRUE, "target_device_id", pstW->acTargetDev);
      bf__jbuf_kv_str(&stPush, DM_TRUE, "frame_data_url", pstW->pcDataUrl);
      bf__jbuf_kv_u64(&stPush, DM_TRUE, "width", (uint64)pstW->u32Width);
      bf__jbuf_kv_u64(&stPush, DM_TRUE, "height", (uint64)pstW->u32Height);
      bf__jbuf_kv_u64(&stPush, DM_TRUE, "frame_seq", (uint64)pstW->u32Seq);
      bf__jbuf_kv_i64(&stPush, DM_TRUE, "latency_ms", pstW->i64LatencyMs);
      bf__jbuf_append(&stPush, "}");
      if (NULL != stPush.pcBuf)
      {
        /* P0-2：cua_frame 属高带宽流式帧，直接定向推给 UI/MOBILE WS，严禁写入 push_emit 2048
         * 槽重放环 */
        (void)bf__rpc_ws_send_to_role(DM_ROLE_UI | DM_ROLE_MOBILE, BF_TOPIC_TOOL_STATE,
                                      stPush.pcBuf, (uint32)stPush.uLen, DM_FALSE);
      }
      bf__jbuf_fini(&stPush);
    }

    if (NULL != pstW->pfDone)
    {
      bf__jbuf_init(&stResp, ((DM_TRUE == pstW->bSingleCapture) && (NULL != pstW->pcDataUrl))
                                 ? (strlen(pstW->pcDataUrl) + 256u)
                                 : 256u);
      bf__jbuf_append(&stResp, "{");
      bf__jbuf_kv_bool(&stResp, DM_FALSE, "ok", DM_TRUE);
      if (DM_TRUE == pstW->bIsInitialStart)
      {
        bf__jbuf_kv_bool(&stResp, DM_TRUE, "streaming", g_stCuaStream.bStreaming);
      }
      if ((DM_TRUE == pstW->bSingleCapture) && (NULL != pstW->pcDataUrl))
      {
        bf__jbuf_kv_str(&stResp, DM_TRUE, "frame_data_url", pstW->pcDataUrl);
      }
      bf__jbuf_kv_u64(&stResp, DM_TRUE, "width", (uint64)pstW->u32Width);
      bf__jbuf_kv_u64(&stResp, DM_TRUE, "height", (uint64)pstW->u32Height);
      bf__jbuf_kv_u64(&stResp, DM_TRUE, "frame_seq", (uint64)pstW->u32Seq);
      bf__jbuf_kv_i64(&stResp, DM_TRUE, "latency_ms", pstW->i64LatencyMs);
      bf__jbuf_append(&stResp, "}");
      bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stResp);
    }
  }
  else
  {
    bf__cua_capture_emit_fail(pstW->iRc, pstW->bPermDenied, pstW->acTargetDev, pstW->acErrMsg,
                              pstW->pfDone, pstW->pvUser);
  }

  if (NULL != pstW->pu8RawJpeg)
  {
    dm_free_tag(pstW->pu8RawJpeg);
  }
  if (NULL != pstW->pcDataUrl)
  {
    dm_free_tag(pstW->pcDataUrl);
  }
  dm_free_tag(pstW);
}

static int bf__cua_trigger_capture(dm_in const char *pcTargetDev, dm_in bool_t bInitialStart,
                                   dm_in bool_t bSingleCapture, dm_in bf_api_rpc_done_cb pfDone,
                                   dm_io void *pvUser)
{
  bf__cua_capture_work_st *pstW = NULL;
  char acTmpDir[192];
  size_t uTmpLen = sizeof(acTmpDir);

  if (DM_TRUE == g_stCuaStream.bCaptureInFlight)
  {
    if (NULL != pfDone)
    {
      bf_jbuf_st stResp;
      bf__jbuf_init(&stResp, 128u);
      bf__jbuf_append(&stResp, "{\"ok\":true,\"streaming\":true,\"busy\":true}");
      bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stResp);
    }
    return DM_OK;
  }

  pstW = (bf__cua_capture_work_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    if (NULL != pfDone)
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  g_stCuaStream.u32FrameSeq++;
  pstW->u32Seq = g_stCuaStream.u32FrameSeq;
  pstW->bIsInitialStart = bInitialStart;
  pstW->bSingleCapture = bSingleCapture;
  pstW->bNeedRawJpeg = (bf__rpc_peer_stream_cua_sub_count() > 0u) ? DM_TRUE : DM_FALSE;
  pstW->bNeedLocalDataUrl = g_stCuaStream.bLocalUiSubscribed;
  pstW->i64StartMs = bf_now_utc_ms();
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  bf_str_copy(pstW->acTargetDev, sizeof(pstW->acTargetDev),
              ((NULL != pcTargetDev) && ('\0' != pcTargetDev[0])) ? pcTargetDev
                                                                  : g_stLocalRpc.acLocalDeviceID);

  memset(acTmpDir, 0, sizeof(acTmpDir));
  if ((0 != dm_os_tmpdir(acTmpDir, &uTmpLen)) || ('\0' == acTmpDir[0]))
  {
    bf_str_copy(acTmpDir, sizeof(acTmpDir), "/tmp");
  }
  (void)snprintf(pstW->acTmpFile, sizeof(pstW->acTmpFile), "%s/bf_cua_f_%u_%lld.jpg", acTmpDir,
                 (unsigned)pstW->u32Seq, (long long)pstW->i64StartMs);

  g_stCuaStream.bCaptureInFlight = DM_TRUE;
  if (0 !=
      dm_queue_work(dm_default_loop(), &pstW->stWork, bf__cua_capture_work, bf__cua_capture_after))
  {
    g_stCuaStream.bCaptureInFlight = DM_FALSE;
    dm_free_tag(pstW);
    if (NULL != pfDone)
      bf__rpc_emit_err(pfDone, pvUser, DM_IO, "capture queue failed");
    return DM_IO;
  }
  return DM_OK;
}

static void bf__cua_stream_on_timer(dm_io dm_timer_st *pstTimer)
{
  (void)pstTimer;
  if (DM_FALSE == g_stCuaStream.bStreaming)
    return;
  (void)bf__cua_trigger_capture(g_stCuaStream.acTargetDev, DM_FALSE, DM_FALSE, NULL, NULL);
}

void bf__rpc_cua_stream_stop_internal(dm_in bool_t bEmitState)
{
  bool_t bWas = g_stCuaStream.bStreaming;
  g_stCuaStream.bStreaming = DM_FALSE;
  g_stCuaStream.bLocalUiSubscribed = DM_FALSE;
  if (NULL != g_stCuaStream.pstTimer)
  {
    dm_timer_st *pstT = g_stCuaStream.pstTimer;
    g_stCuaStream.pstTimer = NULL;
    (void)dm_timer_stop(pstT);
    if (!dm_is_closing((dm_handle_st *)pstT))
    {
      dm_close((dm_handle_st *)pstT, bf__cb_on_timer_closed);
    }
  }
  if ((DM_TRUE == bEmitState) && (DM_TRUE == bWas))
  {
    bf_jbuf_st stState;
    bf__jbuf_init(&stState, 160u);
    bf__jbuf_append(&stState, "{\"kind\":\"cua_state\",\"status\":\"stopped\"");
    bf__jbuf_kv_str(&stState, DM_TRUE, "target_device_id", g_stLocalRpc.acLocalDeviceID);
    bf__jbuf_append(&stState, "}");
    if (NULL != stState.pcBuf)
    {
      (void)push_emit(BF_TOPIC_TOOL_STATE, "cua_state", stState.pcBuf, (uint32)stState.uLen);
      bf__rpc_peer_stream_cua_state_broadcast(stState.pcBuf, stState.uLen);
    }
    bf__jbuf_fini(&stState);
  }
}

bool_t bf__rpc_handle_cua_stream_action(dm_in const dm_json_val_t *pstRoot,
                                        dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                        dm_out int *piRcOut)
{
  const char *pcAction = dm_json_str(pstRoot, "/action", "");
  const char *pcTargetDev =
      dm_json_str(pstRoot, "/target_device_id",
                  dm_json_str(pstRoot, "/remote_device_id", g_stLocalRpc.acLocalDeviceID));
  bf_cluster_status_st stCst;
  bf_tool_cua_action_req_st stAud;
  int iStRc = DM_OK;

  if (0 == strcmp(pcAction, "stream_stop"))
  {
    const char *pcPeerCaller = bf__rpc_cua_get_peer_caller();
    bf_jbuf_st stResp;
    if (NULL != pcPeerCaller)
    {
      bf__rpc_peer_stream_cua_sub_remove(pcPeerCaller);
    }
    else
    {
      g_stCuaStream.bLocalUiSubscribed = DM_FALSE;
    }
    if ((DM_FALSE == g_stCuaStream.bLocalUiSubscribed) &&
        (0u == bf__rpc_peer_stream_cua_sub_count()))
    {
      bf__rpc_cua_stream_stop_internal(DM_TRUE);
    }
    bf__jbuf_init(&stResp, 96u);
    bf__jbuf_append(&stResp, "{\"ok\":true,\"streaming\":false}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stResp);
    *piRcOut = DM_OK;
    return DM_TRUE;
  }
  if ((0 != strcmp(pcAction, "stream_start")) && (0 != strcmp(pcAction, "capture")))
  {
    return DM_FALSE;
  }

  /* P0-2 强制后端策略硬门控：allow_desktop_takeover 未开启时严禁任何截屏/录屏流 */
  memset(&stCst, 0, sizeof(stCst));
  iStRc = bf_cluster_status_get(&stCst);
  memset(&stAud, 0, sizeof(stAud));
  stAud.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  stAud.i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  stAud.i64TurnID = dm_json_int(pstRoot, "/turn_id", 0);
  stAud.pcAction = pcAction;
  stAud.pcTargetDesc = pcTargetDev;
  stAud.pcRemoteDeviceID = pcTargetDev;
  stAud.pcChannelKind = dm_json_str(pstRoot, "/channel_kind", "local");

  if ((DM_OK != iStRc) || (DM_FALSE == stCst.bAllowDesktopTakeover))
  {
    bf__rpc_cua_stream_stop_internal(DM_TRUE);
    (void)bf_biz_tool_cua_audit_async(&stAud, "policy_denied");
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "allow_desktop_takeover policy is disabled");
    *piRcOut = DM_PERM;
    return DM_TRUE;
  }

  (void)bf_biz_tool_cua_audit_async(&stAud, "ok");

  if (0 != strcmp(pcAction, "stream_start"))
  {
    *piRcOut = bf__cua_trigger_capture(pcTargetDev, DM_FALSE, DM_TRUE, pfDone, pvUser);
    return DM_TRUE;
  }

  {
    const char *pcPeerCaller = bf__rpc_cua_get_peer_caller();
    /* BF-523: 策略开启且显式发起 stream_start 时复位急停锁 */
    bf_biz_tool_cua_set_takeover_paused(DM_FALSE);
    if (NULL != pcPeerCaller)
    {
      int iSubRc = bf__rpc_peer_stream_cua_sub_add(pcPeerCaller);
      if (DM_OK != iSubRc)
      {
        bf__rpc_emit_err(pfDone, pvUser, iSubRc, "direct_peer_required");
        *piRcOut = iSubRc;
        return DM_TRUE;
      }
    }
    else
    {
      g_stCuaStream.bLocalUiSubscribed = DM_TRUE;
    }
    bf_str_copy(g_stCuaStream.acTargetDev, sizeof(g_stCuaStream.acTargetDev), pcTargetDev);
    g_stCuaStream.bStreaming = DM_TRUE;
    if (NULL == g_stCuaStream.pstTimer)
    {
      dm_timer_st *pstT = (dm_timer_st *)dm_calloc_tag(1u, sizeof(*pstT), BF_RPC_MEM_TAG);
      if ((NULL != pstT) && (0 == dm_timer_init(dm_default_loop(), pstT)))
      {
        g_stCuaStream.pstTimer = pstT;
        (void)dm_timer_start(pstT, bf__cua_stream_on_timer, BF_CUA_STREAM_INTERVAL_MS,
                             BF_CUA_STREAM_INTERVAL_MS);
        dm_unref((dm_handle_st *)pstT);
      }
      else if (NULL != pstT)
      {
        dm_free_tag(pstT);
      }
    }
    *piRcOut = bf__cua_trigger_capture(pcTargetDev, DM_TRUE, DM_FALSE, pfDone, pvUser);
    return DM_TRUE;
  }
}
