/**
 ******************************************************************************
 * @file    bf_biz_voice_pipe.h
 * @brief   BF-867 L2 语音采集与流式分段管线公开契约（单模型分段直出、33ms 按需心跳、
 *          0 空闲定时器、0.60s 预卷、BF-897 自适应停顿切段、22s 强制切段+0.35s 重叠、
 *          1.19s 仅说话期预览、120s 静音停麦、5s remote_pcm 断流保护、代次栅栏）。
 ******************************************************************************
 */
#ifndef BF_BIZ_VOICE_PIPE_H
#define BF_BIZ_VOICE_PIPE_H

#include "biz/voice/bf_biz_voice_asr.h"
#include "svc/audio/bf_svc_audio_cap.h"

#include <dm/errno.h>
#include <dm/type.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_VOICE_PIPE_E_EMPTY (-206008)
#define BF_VOICE_PIPE_TICK_MS 33u
#define BF_VOICE_PIPE_PREROLL_SAMPLES 9600u /* 0.60s @ 16kHz（T4-ISS-01 首字保护） */
#define BF_VOICE_PIPE_OVERLAP_SAMPLES 5600u /* 0.35s @ 16kHz (22s forced cut) */
#define BF_VOICE_PIPE_TAIL_SAMPLES 1600u    /* 0.10s @ 16kHz (pause cut) */
#define BF_VOICE_PIPE_MAX_SEG_TICKS 666u    /* 22.0s */
#define BF_VOICE_PIPE_MAX_SEG_SAMPLES (22u * BF_AUDIO_SAMPLE_RATE)
#define BF_VOICE_PIPE_MIN_SEG_SAMPLES (BF_AUDIO_SAMPLE_RATE / 4u)
#define BF_VOICE_PIPE_MIN_UTTER_SAMPLES ((BF_AUDIO_SAMPLE_RATE * 3u) / 10u)
#define BF_VOICE_PIPE_PREVIEW_TICKS 36u        /* 1.19s speech-only preview */
#define BF_VOICE_PIPE_SEG_LONG_TICKS 90u       /* ~3.0s short/long split */
#define BF_VOICE_PIPE_SILENCE_STOP_MS 120000u  /* 120s auto-stop */
#define BF_VOICE_PIPE_REMOTE_STALL_MS 5000u    /* 5s remote_pcm stall */
#define BF_VOICE_PIPE_REMOTE_MAX_SAMPLES 3200u /* 6400B s16 PCM */

typedef enum bf_voice_state
{
  BF_VST_IDLE = 0,
  BF_VST_REC = 1,
  BF_VST_ASR = 2,
  BF_VST_ERROR = 5
} bf_voice_state_et;

typedef enum bf_voice_mode
{
  BF_VOICE_MODE_DESKTOP_MIC = 0,
  BF_VOICE_MODE_REMOTE_PCM = 1
} bf_voice_mode_et;

typedef struct bf_voice_ev
{
  uint64 u64SessionID;
  int64 i64ConvID;
  bf_voice_state_et eState;
  uint8 u8Level0_100;
  bool_t bSpeechActive;
  uint32 u32ElapsedMs;
  uint32 u32SegSeq;
  const char *pcPreviewText;
  const char *pcFinalText;
  const char *pcEffectiveDevice;
  const char *pcDeviceFallbackFrom;
  bool_t bHasFailoverMeta;
  bool_t bFailoverUsed;
  const char *pcExecutedOnDeviceID;
  int32 i32WarnCode;
  int32 i32ErrCode;
  const char *pcErrMsg;
} bf_voice_ev_st;

typedef struct bf_voice_start_req
{
  int64 i64ConvID;
  bf_voice_mode_et eMode;
  const char *pcPreferredMicOpt;
} bf_voice_start_req_st;

typedef struct bf_voice_start_res
{
  uint64 u64SessionID;
  char acEffectiveDevice[BF_AUDIO_DEV_NAME_CAP];
  char acDeviceFallbackFrom[BF_AUDIO_DEV_NAME_CAP];
} bf_voice_start_res_st;

typedef void (*bf_voice_ev_cb)(dm_in const bf_voice_ev_st *pstEv, dm_io void *pvUser);

typedef void (*bf_voice_pipe_asr_done_cb)(dm_in uint64 u64SessionID, dm_in int iRc,
                                          dm_in const char *pcTextOpt, dm_in bool_t bHasMeta,
                                          dm_in bool_t bFailoverUsed,
                                          dm_in const char *pcExecDevOpt, dm_io void *pvUser);

typedef int (*bf_voice_pipe_asr_fn)(dm_in uint64 u64SessionID, dm_in const int16 *pi16Samples,
                                    dm_in size_t uSampleCount, dm_in bool_t bPreview,
                                    dm_in bf_voice_pipe_asr_done_cb pfDone, dm_io void *pvUser,
                                    dm_io void *pvExecCtx);

typedef struct bf_voice_pipe_opt
{
  const bf_audio_cap_opt_st *pstCapOpt; /* NULL => 默认 miniaudio 采集配置 */
  uint32 u32TickMs;                     /* 0 => 33ms */
  uint32 u32SilenceStopMs;              /* 0 => 120000ms */
  uint32 u32RemoteStallMs;              /* 0 => 5000ms */
  uint32 u32PauseShortMsOpt;            /* 0 => 读取 bf_voice_asr_cfg_get() (默认 1400ms) */
  uint32 u32PauseLongMsOpt;             /* 0 => 读取 bf_voice_asr_cfg_get() (默认 1200ms) */
  uint32 u32MaxSegTicksOpt;             /* 0 => 666 (22.0s) */
  uint32 u32PreviewTicksOpt;            /* 0 => 36 (1.19s) */
  uint32 u32SegLongTicksOpt;            /* 0 => 90 (~3.0s) */
  bf_voice_pipe_asr_fn pfAsrExec;       /* NULL => 默认零 b64 bf_voice_asr_transcribe_pcm */
  void *pvAsrCtx;
  bf_voice_ev_cb pfOnEv;
  void *pvEvUser;
} bf_voice_pipe_opt_st;

typedef struct bf_voice_pipe bf_voice_pipe_t;

int bf_voice_pipe_create(dm_in const bf_voice_pipe_opt_st *pstOpt,
                         dm_out bf_voice_pipe_t **ppstOut);
void bf_voice_pipe_destroy(dm_io bf_voice_pipe_t *pstPipe);

int bf_voice_pipe_start(dm_io bf_voice_pipe_t *pstPipe, dm_in const bf_voice_start_req_st *pstReq,
                        dm_out bf_voice_start_res_st *pstResOut);
int bf_voice_pipe_stop(dm_io bf_voice_pipe_t *pstPipe, dm_in uint64 u64SessionID);
int bf_voice_pipe_cancel(dm_io bf_voice_pipe_t *pstPipe, dm_in uint64 u64SessionID);
int bf_voice_pipe_feed_pcm(dm_io bf_voice_pipe_t *pstPipe, dm_in uint64 u64SessionID,
                           dm_in uint32 u32Seq, dm_in const int16 *pi16Samples,
                           dm_in size_t uSampleCount);

int bf_voice_pipe_set_preferred_mic(dm_io bf_voice_pipe_t *pstPipe, dm_in const char *pcMic);
int bf_voice_pipe_close_standby(dm_io bf_voice_pipe_t *pstPipe);
int bf_voice_pipe_list_devices(dm_out bf_audio_dev_info_st *pastOut, dm_in uint32 u32Cap,
                               dm_out uint32 *pu32CountOut);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_VOICE_PIPE_H */
