/**
 ******************************************************************************
 * @file    bf_svc_audio_cap.h
 * @brief   BF-867 L1 跨平台音频采集服务公开契约（miniaudio + 可插拔后端 +
 *          15s/120s 分级热待机 + <=1.92MB 有界环形缓冲 + 移动端外源 PCM 注入）。
 ******************************************************************************
 */
#ifndef BF_SVC_AUDIO_CAP_H
#define BF_SVC_AUDIO_CAP_H

#include "svc/audio/bf_svc_audio_vad.h"

#include <dm/errno.h>
#include <dm/type.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_AUDIO_E_MIC_PERM (-206006)
#define BF_AUDIO_E_MIC_BUSY (-206007)
#define BF_AUDIO_WARN_29MIN 1001

#define BF_AUDIO_MAX_RING_SAMPLES 960000u /* 60s @ 16kHz = 1.92MB 硬上限 */
#define BF_AUDIO_WARN_SEC_DEFAULT 1740u   /* 29 min */
#define BF_AUDIO_MAX_SEC_DEFAULT 1800u    /* 30 min */
#define BF_AUDIO_STANDBY_FAST_MS 15000u
#define BF_AUDIO_STANDBY_SLOW_MS 120000u
#define BF_AUDIO_SLOW_START_THRESH_MS 150u
#define BF_AUDIO_DEV_NAME_CAP 128u
#define BF_AUDIO_DEV_LIST_MAX 16u

typedef struct bf_svc_audio_cap bf_svc_audio_cap_t;

typedef struct bf_pcm_buf
{
  uint64 u64SessionID;
  int16 *pi16Samples;
  size_t uSampleCount;
  uint32 u32SampleRate;
  uint32 u32DurationMs;
} bf_pcm_buf_st;

typedef struct bf_audio_vad_snap
{
  uint8 u8Level0_100;
  bool_t bSpeechActive;
  bool_t bUtterSpeechSeen;
  float fNoiseFloorDb;
} bf_audio_vad_snap_st;

typedef struct bf_audio_drain_opt
{
  uint64 u64SessionID;
  size_t uMinSamples;
  size_t uMaxSamples;
  size_t uKeepTailSamples;
  bool_t bPeekOnly;
} bf_audio_drain_opt_st;

typedef struct bf_audio_dev_info
{
  char acId[BF_AUDIO_DEV_NAME_CAP];
  char acName[BF_AUDIO_DEV_NAME_CAP];
  bool_t bIsDefault;
} bf_audio_dev_info_st;

typedef struct bf_audio_dev_status
{
  char acEffectiveDevice[BF_AUDIO_DEV_NAME_CAP];
  char acFallbackFrom[BF_AUDIO_DEV_NAME_CAP];
} bf_audio_dev_status_st;

typedef void (*bf_audio_pcm_cb)(dm_in const int16 *pi16Samples, dm_in size_t uSampleCount,
                                dm_io void *pvUser);
typedef void (*bf_audio_done_cb)(dm_in int iErr, dm_io bf_pcm_buf_st *pstOwnedBuf,
                                 dm_io void *pvUser);
typedef void (*bf_audio_warn_cb)(dm_in uint64 u64SessionID, dm_in int iWarnCode,
                                 dm_io void *pvUser);

typedef struct bf_audio_events
{
  bf_audio_warn_cb pfOnWarn;
  bf_audio_done_cb pfOnAutoStop;
  void *pvUser;
} bf_audio_events_st;

/* 跨平台音频采集后端抽象（默认绑定 bf_svc_audio_ma_backend_get()，支持无麦 L1 后端替换） */
typedef struct bf_audio_backend
{
  void *pvCtx;
  int (*pfOpen)(dm_io void *pvCtx, dm_in const char *pcPreferredMic, dm_in bf_audio_pcm_cb pfOnPcm,
                dm_io void *pvPcmUser, dm_out bf_audio_dev_status_st *pstStatusOut);
  int (*pfStart)(dm_io void *pvCtx);
  int (*pfStop)(dm_io void *pvCtx);
  void (*pfClose)(dm_io void *pvCtx);
} bf_audio_backend_st;

typedef struct bf_audio_cap_opt
{
  const char *pcPreferredMic;
  uint32 u32WarnSec;
  uint32 u32MaxSec;
  uint32 u32StandbyFastMs;
  uint32 u32StandbySlowMs;
  uint32 u32SlowStartThreshMs;
  const bf_audio_backend_st *pstBackend; /* NULL => miniaudio 默认后端 */
  bf_audio_events_st stEvents;
} bf_audio_cap_opt_st;

const bf_audio_backend_st *bf_svc_audio_ma_backend_get(void);
int bf_svc_audio_ma_list_devices(dm_out bf_audio_dev_info_st *pastOut, dm_in uint32 u32Cap,
                                 dm_out uint32 *pu32CountOut);

int bf_svc_audio_cap_create(dm_in const bf_audio_cap_opt_st *pstOpt,
                            dm_out bf_svc_audio_cap_t **ppstOut);
void bf_svc_audio_cap_destroy(dm_io bf_svc_audio_cap_t *pstCap);

int bf_svc_audio_cap_set_preferred_mic(dm_io bf_svc_audio_cap_t *pstCap, dm_in const char *pcMic);

int bf_svc_audio_cap_start(dm_io bf_svc_audio_cap_t *pstCap, dm_in uint64 u64SessionID,
                           dm_in bool_t bExternalPcm);
int bf_svc_audio_cap_feed_external_pcm(dm_io bf_svc_audio_cap_t *pstCap, dm_in uint64 u64SessionID,
                                       dm_in const int16 *pi16Samples, dm_in size_t uSampleCount);
int bf_svc_audio_cap_stop_async(dm_io bf_svc_audio_cap_t *pstCap, dm_in uint64 u64SessionID,
                                dm_in bf_audio_done_cb pfDone, dm_io void *pvUser);
int bf_svc_audio_cap_cancel(dm_io bf_svc_audio_cap_t *pstCap, dm_in uint64 u64SessionID);
int bf_svc_audio_cap_close_standby(dm_io bf_svc_audio_cap_t *pstCap);

int bf_svc_audio_cap_drain_opt(dm_io bf_svc_audio_cap_t *pstCap,
                               dm_in const bf_audio_drain_opt_st *pstOpt,
                               dm_out bf_pcm_buf_st **ppstOut);
int bf_svc_audio_cap_trim_leading_pcm(dm_io bf_svc_audio_cap_t *pstCap, dm_in uint64 u64SessionID,
                                      dm_in size_t uKeepTailSamples);

void bf_svc_audio_cap_snap_get(dm_in bf_svc_audio_cap_t *pstCap,
                               dm_out bf_audio_vad_snap_st *pstVadOpt,
                               dm_out bf_audio_dev_status_st *pstDevOpt);
void bf_pcm_buf_free(dm_io bf_pcm_buf_st *pstBuf);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_AUDIO_CAP_H */
