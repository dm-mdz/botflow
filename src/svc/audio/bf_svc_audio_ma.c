/**
 ******************************************************************************
 * @file    bf_svc_audio_ma.c
 * @brief   BF-867 L1 miniaudio 跨平台采集后端适配器（0 OS 宏：
 *          wasapi.noHardwareOffloading=MA_TRUE 无条件设置、热插拔 context 重建、
 *          2s 缺麦缓存、preferred_mic 模糊匹配与默认回退记录、权限/占用错误码映射）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.audio.ma"

#include "common/bf_common_util.h"
#include "svc/audio/bf_svc_audio_cap.h"

#include <dm.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <string.h>

#if defined(BF_HAVE_MINIAUDIO)
#include <miniaudio.h>

#define BF_MA_MISSING_CACHE_MS 2000u

typedef struct bf_ma_state
{
  bool_t bCtxInit;
  bool_t bDevInit;
  bool_t bDevStarted;
  ma_context stCtx;
  ma_device stDev;
  bf_audio_pcm_cb pfOnPcm;
  void *pvPcmUser;
  uint64 u64MissCacheUntilMs;
  char acMissMic[BF_AUDIO_DEV_NAME_CAP];
} bf_ma_state_st;

static bf_ma_state_st g_stMa;

static int ma__map_err(dm_in ma_result eRes)
{
  if (MA_SUCCESS == eRes)
    return DM_OK;
  if ((MA_ACCESS_DENIED == eRes) || (MA_NO_BACKEND == eRes))
    return BF_AUDIO_E_MIC_PERM;
  if ((MA_BUSY == eRes) || (MA_DEVICE_ALREADY_INITIALIZED == eRes) ||
      (MA_DEVICE_NOT_STARTED == eRes) || (MA_NO_DEVICE == eRes))
    return BF_AUDIO_E_MIC_BUSY;
  return DM_IO;
}

static bool_t ma__is_auto_mic(dm_in const char *pcMic)
{
  return ((NULL == pcMic) || ('\0' == pcMic[0]) || (0 == strcmp(pcMic, "auto")) ||
          (0 == strcmp(pcMic, "default")))
             ? DM_TRUE
             : DM_FALSE;
}

static int ma__ensure_ctx(dm_io bf_ma_state_st *pstS, dm_in bool_t bForceRebuild)
{
  ma_result eRes = MA_SUCCESS;

  if ((DM_TRUE == bForceRebuild) && (DM_TRUE == pstS->bCtxInit))
  {
    (void)ma_context_uninit(&pstS->stCtx);
    pstS->bCtxInit = DM_FALSE;
  }
  if (DM_FALSE == pstS->bCtxInit)
  {
    eRes = ma_context_init(NULL, 0, NULL, &pstS->stCtx);
    if (MA_SUCCESS != eRes)
    {
      DM_LOG_WARN("miniaudio context_init failed: %d", (int)eRes);
      return ma__map_err(eRes);
    }
    pstS->bCtxInit = DM_TRUE;
  }
  return DM_OK;
}

static void ma__data_cb(ma_device *pstDev, void *pvOut, const void *pvIn, ma_uint32 u32FrameCount)
{
  bf_ma_state_st *pstS = (bf_ma_state_st *)pstDev->pUserData;

  (void)pvOut;
  if ((NULL != pstS) && (NULL != pvIn) && (u32FrameCount > 0u) && (NULL != pstS->pfOnPcm))
    pstS->pfOnPcm((const int16 *)pvIn, (size_t)u32FrameCount, pstS->pvPcmUser);
}

static bool_t ma__find_capture_dev(dm_io bf_ma_state_st *pstS, dm_in const char *pcPreferred,
                                   dm_out ma_device_id *pstIdOut, dm_out bool_t *pbHasIdOut,
                                   dm_out bf_audio_dev_status_st *pstStatusOut)
{
  ma_device_info *pstDevs = NULL;
  ma_uint32 u32Cnt = 0u;
  ma_uint32 u32I = 0u;
  ma_result eRes = MA_SUCCESS;
  const ma_device_info *pstDef = NULL;
  const ma_device_info *pstHit = NULL;

  *pbHasIdOut = DM_FALSE;
  eRes = ma_context_get_devices(&pstS->stCtx, NULL, NULL, &pstDevs, &u32Cnt);
  if (((MA_SUCCESS != eRes) || (0u == u32Cnt)) && (DM_OK == ma__ensure_ctx(pstS, DM_TRUE)))
    eRes = ma_context_get_devices(&pstS->stCtx, NULL, NULL, &pstDevs, &u32Cnt);
  if ((MA_SUCCESS != eRes) || (NULL == pstDevs) || (0u == u32Cnt))
    return DM_FALSE;

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((0 != pstDevs[u32I].isDefault) && (NULL == pstDef))
      pstDef = &pstDevs[u32I];
    if ((DM_FALSE == ma__is_auto_mic(pcPreferred)) && (NULL == pstHit) &&
        ((0 == strcmp(pstDevs[u32I].name, pcPreferred)) ||
         (NULL != strstr(pstDevs[u32I].name, pcPreferred))))
      pstHit = &pstDevs[u32I];
  }
  if (NULL == pstDef)
    pstDef = &pstDevs[0];
  *pbHasIdOut = DM_TRUE;
  if (NULL != pstHit)
  {
    *pstIdOut = pstHit->id;
    bf_str_copy(pstStatusOut->acEffectiveDevice, sizeof(pstStatusOut->acEffectiveDevice),
                pstHit->name);
    pstStatusOut->acFallbackFrom[0] = '\0';
    return DM_TRUE;
  }
  *pstIdOut = pstDef->id;
  bf_str_copy(pstStatusOut->acEffectiveDevice, sizeof(pstStatusOut->acEffectiveDevice),
              pstDef->name);
  if (DM_FALSE == ma__is_auto_mic(pcPreferred))
  {
    bf_str_copy(pstStatusOut->acFallbackFrom, sizeof(pstStatusOut->acFallbackFrom), pcPreferred);
    pstS->u64MissCacheUntilMs = (dm_hrtime() / 1000000ULL) + BF_MA_MISSING_CACHE_MS;
    bf_str_copy(pstS->acMissMic, sizeof(pstS->acMissMic), pcPreferred);
  }
  return DM_TRUE;
}

static void ma__close(dm_io void *pvCtx)
{
  bf_ma_state_st *pstS = (bf_ma_state_st *)pvCtx;

  if ((NULL != pstS) && (DM_TRUE == pstS->bDevInit))
  {
    ma_device_uninit(&pstS->stDev);
    pstS->bDevInit = DM_FALSE;
    pstS->bDevStarted = DM_FALSE;
  }
}

static int ma__open(dm_io void *pvCtx, dm_in const char *pcPreferredMic,
                    dm_in bf_audio_pcm_cb pfOnPcm, dm_io void *pvPcmUser,
                    dm_out bf_audio_dev_status_st *pstStatusOut)
{
  bf_ma_state_st *pstS = (bf_ma_state_st *)pvCtx;
  ma_device_config stCfg;
  ma_device_id stDevId;
  bool_t bHasId = DM_FALSE;
  bool_t bSkipMatch = DM_FALSE;
  ma_result eRes = MA_SUCCESS;
  int iRc = DM_OK;

  if ((NULL == pstS) || (NULL == pstStatusOut))
    return DM_INVALID;
  memset(pstStatusOut, 0, sizeof(*pstStatusOut));
  ma__close(pstS);

  iRc = ma__ensure_ctx(pstS, DM_FALSE);
  if (DM_OK != iRc)
    return iRc;
  if ((DM_FALSE == ma__is_auto_mic(pcPreferredMic)) &&
      (0 == strcmp(pstS->acMissMic, pcPreferredMic)) &&
      ((dm_hrtime() / 1000000ULL) < pstS->u64MissCacheUntilMs))
    bSkipMatch = DM_TRUE;

  memset(&stDevId, 0, sizeof(stDevId));
  (void)ma__find_capture_dev(pstS, (DM_TRUE == bSkipMatch) ? NULL : pcPreferredMic, &stDevId,
                             &bHasId, pstStatusOut);
  if ((DM_TRUE == bSkipMatch) && ('\0' == pstStatusOut->acFallbackFrom[0]))
    bf_str_copy(pstStatusOut->acFallbackFrom, sizeof(pstStatusOut->acFallbackFrom), pcPreferredMic);
  if ('\0' == pstStatusOut->acEffectiveDevice[0])
    bf_str_copy(pstStatusOut->acEffectiveDevice, sizeof(pstStatusOut->acEffectiveDevice),
                "default");

  stCfg = ma_device_config_init(ma_device_type_capture);
  stCfg.capture.format = ma_format_s16;
  stCfg.capture.channels = 1u;
  stCfg.sampleRate = BF_AUDIO_SAMPLE_RATE;
  stCfg.dataCallback = ma__data_cb;
  stCfg.pUserData = pstS;
  stCfg.periodSizeInMilliseconds = 10u;
  stCfg.wasapi.noHardwareOffloading = MA_TRUE;
  if (DM_TRUE == bHasId)
    stCfg.capture.pDeviceID = &stDevId;

  pstS->pfOnPcm = pfOnPcm;
  pstS->pvPcmUser = pvPcmUser;
  eRes = ma_device_init(&pstS->stCtx, &stCfg, &pstS->stDev);
  if ((MA_SUCCESS != eRes) && (DM_OK == ma__ensure_ctx(pstS, DM_TRUE)))
  {
    stCfg.capture.pDeviceID = NULL;
    eRes = ma_device_init(&pstS->stCtx, &stCfg, &pstS->stDev);
  }
  if (MA_SUCCESS != eRes)
  {
    DM_LOG_WARN("miniaudio device_init failed: %d", (int)eRes);
    return ma__map_err(eRes);
  }
  pstS->bDevInit = DM_TRUE;
  pstS->bDevStarted = DM_FALSE;
  return DM_OK;
}

static int ma__start(dm_io void *pvCtx)
{
  bf_ma_state_st *pstS = (bf_ma_state_st *)pvCtx;
  ma_result eRes = MA_SUCCESS;

  if ((NULL == pstS) || (DM_FALSE == pstS->bDevInit))
    return DM_INVALID;
  if (DM_TRUE == pstS->bDevStarted)
    return DM_OK;
  eRes = ma_device_start(&pstS->stDev);
  if (MA_SUCCESS != eRes)
    return ma__map_err(eRes);
  pstS->bDevStarted = DM_TRUE;
  return DM_OK;
}

static int ma__stop(dm_io void *pvCtx)
{
  bf_ma_state_st *pstS = (bf_ma_state_st *)pvCtx;
  ma_result eRes = MA_SUCCESS;

  if ((NULL == pstS) || (DM_FALSE == pstS->bDevInit) || (DM_FALSE == pstS->bDevStarted))
    return DM_OK;
  eRes = ma_device_stop(&pstS->stDev);
  pstS->bDevStarted = DM_FALSE;
  return ma__map_err(eRes);
}

static const bf_audio_backend_st g_stMaBackend = {&g_stMa, ma__open, ma__start, ma__stop,
                                                  ma__close};

const bf_audio_backend_st *bf_svc_audio_ma_backend_get(void)
{
  return &g_stMaBackend;
}

int bf_svc_audio_ma_list_devices(dm_out bf_audio_dev_info_st *pastOut, dm_in uint32 u32Cap,
                                 dm_out uint32 *pu32CountOut)
{
  ma_context stTmpCtx;
  ma_device_info *pstDevs = NULL;
  ma_uint32 u32Cnt = 0u;
  ma_uint32 u32I = 0u;
  uint32 u32Out = 0u;
  ma_result eRes = MA_SUCCESS;

  if (NULL != pu32CountOut)
    *pu32CountOut = 0u;
  if ((NULL == pastOut) || (0u == u32Cap) || (NULL == pu32CountOut))
    return DM_INVALID;
  eRes = ma_context_init(NULL, 0, NULL, &stTmpCtx);
  if (MA_SUCCESS != eRes)
    return ma__map_err(eRes);
  eRes = ma_context_get_devices(&stTmpCtx, NULL, NULL, &pstDevs, &u32Cnt);
  if ((MA_SUCCESS == eRes) && (NULL != pstDevs))
  {
    for (u32I = 0u; (u32I < u32Cnt) && (u32Out < u32Cap); u32I++)
    {
      memset(&pastOut[u32Out], 0, sizeof(pastOut[u32Out]));
      bf_str_copy(pastOut[u32Out].acId, sizeof(pastOut[u32Out].acId), pstDevs[u32I].name);
      bf_str_copy(pastOut[u32Out].acName, sizeof(pastOut[u32Out].acName), pstDevs[u32I].name);
      pastOut[u32Out].bIsDefault = (0 != pstDevs[u32I].isDefault) ? DM_TRUE : DM_FALSE;
      u32Out++;
    }
  }
  (void)ma_context_uninit(&stTmpCtx);
  *pu32CountOut = u32Out;
  return ma__map_err(eRes);
}

#else

static int ma__stub_open(dm_io void *pvCtx, dm_in const char *pcPreferredMic,
                         dm_in bf_audio_pcm_cb pfOnPcm, dm_io void *pvPcmUser,
                         dm_out bf_audio_dev_status_st *pstStatusOut)
{
  (void)pvCtx;
  (void)pcPreferredMic;
  (void)pfOnPcm;
  (void)pvPcmUser;
  (void)pstStatusOut;
  return BF_AUDIO_E_MIC_BUSY;
}

static int ma__stub_noop(dm_io void *pvCtx)
{
  (void)pvCtx;
  return DM_OK;
}

static void ma__stub_close(dm_io void *pvCtx)
{
  (void)pvCtx;
}

static const bf_audio_backend_st g_stMaBackend = {NULL, ma__stub_open, ma__stub_noop, ma__stub_noop,
                                                  ma__stub_close};

const bf_audio_backend_st *bf_svc_audio_ma_backend_get(void)
{
  return &g_stMaBackend;
}

int bf_svc_audio_ma_list_devices(dm_out bf_audio_dev_info_st *pastOut, dm_in uint32 u32Cap,
                                 dm_out uint32 *pu32CountOut)
{
  (void)pastOut;
  (void)u32Cap;
  if (NULL != pu32CountOut)
    *pu32CountOut = 0u;
  return DM_OK;
}

#endif

void bf_pcm_buf_free(dm_io bf_pcm_buf_st *pstBuf)
{
  if (NULL != pstBuf)
  {
    dm_free_tag(pstBuf->pi16Samples);
    dm_free_tag(pstBuf);
  }
}
