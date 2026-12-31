/**
 ******************************************************************************
 * @file    bf_svc_audio_vad.h
 * @brief   BF-867 L1 旁路只读 VAD（300–3400Hz 级联 Butterworth + 频带占比防噪 +
 *          双窗口防死锁 + 感知电平 0..100 + 只读 PCM 有声门控，0 OS 宏、0 向上依赖）。
 ******************************************************************************
 */
#ifndef BF_SVC_AUDIO_VAD_H
#define BF_SVC_AUDIO_VAD_H

#include <dm/type.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_AUDIO_SAMPLE_RATE 16000u
#define BF_AUDIO_VAD_FRAME_SAMPLES 160u  /* 10ms @ 16kHz */
#define BF_AUDIO_VAD_ONSET_FRAMES 3u     /* 30ms 连续人声即判开口（T4-ISS-01） */
#define BF_AUDIO_VAD_HANGOVER_FRAMES 24u /* 240ms 尾音挂起（防音节停顿误切） */
#define BF_AUDIO_VAD_WIN_FRAMES 40u      /* 400ms 平稳度双窗口 */

typedef struct bf_audio_biquad
{
  float fZ1;
  float fZ2;
} bf_audio_biquad_st;

typedef struct bf_audio_vad
{
  bf_audio_biquad_st stHpf;
  bf_audio_biquad_st stLpf;
  float fNoiseFloorDb;
  float fWinMinDb;
  float fWinMaxDb;
  uint32 u32FrameCount;
  uint32 u32WinFrames;
  uint32 u32OnsetStreak;
  uint32 u32HangoverLeft;
  bool_t bSpeechActive;
  bool_t bUtterSpeechSeen;
} bf_audio_vad_st;

void bf_svc_audio_vad_init(dm_out bf_audio_vad_st *pstVad);
void bf_svc_audio_vad_reset(dm_io bf_audio_vad_st *pstVad);
bool_t bf_svc_audio_vad_feed_frame(dm_io bf_audio_vad_st *pstVad, dm_in const int16 *pi16Pcm,
                                   dm_in size_t uSamples);
uint8 bf_svc_audio_vad_calc_level(dm_in const int16 *pi16Pcm, dm_in size_t uSamples);
bool_t bf_svc_audio_vad_has_speech_pcm(dm_in const int16 *pi16Pcm, dm_in size_t uSamples);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_AUDIO_VAD_H */
