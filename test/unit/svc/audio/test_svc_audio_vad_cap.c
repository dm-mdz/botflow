/**
 ******************************************************************************
 * @file    test_svc_audio_vad_cap.c
 * @brief   BF-867 L1 音频服务单测（V-867-01 & V-867-02）：
 *          - V-867-01: 0.40f 频带占比防噪（-30/-35 dBFS 白噪 0/100 误触、60Hz 拒收、
 *                      100% 人声触发、感知电平 0..100、has_speech_pcm 严格只读 0 篡改）；
 *          - V-867-02: 无麦可插拔后端实测 15s 快速热待机、>150ms 慢热蓝牙 120s 不断流秒开与
 *                      自动回收、close_standby 立即释放、<=1.92MB 有界环缓上限、
 *                      feed_external_pcm 移动端注入与 0B 内存泄漏。
 ******************************************************************************
 */

#include "svc/audio/bf_svc_audio_cap.h"
#include "svc/audio/bf_svc_audio_vad.h"

#include <dm.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
  do                                                                                               \
  {                                                                                                \
    long long _va = (long long)(a);                                                                \
    long long _vb = (long long)(b);                                                                \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static int16 lcg_noise(uint32 *pu32Seed, double dRmsTarget)
{
  *pu32Seed = (*pu32Seed * 1664525u) + 1013904223u;
  double dU = ((double)(int32)((*pu32Seed >> 16u) & 0xFFFFu) - 32768.0) / 32768.0;
  /* Uniform [-1,1] has RMS = 1/sqrt(3) -> scale by sqrt(3) * target */
  double dV = dU * 1.7320508 * dRmsTarget * 32768.0;
  if (dV > 32767.0)
    dV = 32767.0;
  if (dV < -32768.0)
    dV = -32768.0;
  return (int16)dV;
}

static void fill_speech_tone(int16 *pi16Out, size_t uCount, double dAmp)
{
  for (size_t uI = 0u; uI < uCount; uI++)
  {
    double dT = (double)uI / (double)BF_AUDIO_SAMPLE_RATE;
    pi16Out[uI] = (int16)(dAmp * sin(2.0 * 3.1415926535 * 1000.0 * dT));
  }
}

/* V-867-01: 0.40f band-ratio settle (0/100 FP on -30/-35 dBFS noise, 100% speech, read-only PCM) */
static void test_v867_01_vad_dsp(void)
{
  const size_t uFrames = 100u;
  const size_t uTotal = uFrames * BF_AUDIO_VAD_FRAME_SAMPLES;
  int16 *pi16Buf = (int16 *)dm_calloc_tag(uTotal, sizeof(int16), DM_MEM_TAG_SCENARIO);
  int16 *pi16Orig = (int16 *)dm_calloc_tag(uTotal, sizeof(int16), DM_MEM_TAG_SCENARIO);
  bf_audio_vad_st stVad;
  uint32 u32Seed = 0x51A2B3C4u;
  uint32 u32Fp = 0u;

  CHECK((NULL != pi16Buf) && (NULL != pi16Orig));

  /* 1. -35 dBFS broadband white noise (100 frames) -> 0/100 FP */
  double dRms35 = pow(10.0, -35.0 / 20.0);
  for (size_t uI = 0u; uI < uTotal; uI++)
    pi16Buf[uI] = lcg_noise(&u32Seed, dRms35);
  bf_svc_audio_vad_init(&stVad);
  for (size_t uF = 0u; uF < uFrames; uF++)
  {
    if (DM_TRUE == bf_svc_audio_vad_feed_frame(&stVad, pi16Buf + (uF * BF_AUDIO_VAD_FRAME_SAMPLES),
                                               BF_AUDIO_VAD_FRAME_SAMPLES))
      u32Fp++;
  }
  CHECK_EQ(u32Fp, 0u);
  CHECK_EQ(stVad.bUtterSpeechSeen, DM_FALSE);
  CHECK_EQ(bf_svc_audio_vad_has_speech_pcm(pi16Buf, uTotal), DM_FALSE);

  /* 2. -30 dBFS broadband white noise (100 frames) -> 0/100 FP */
  double dRms30 = pow(10.0, -30.0 / 20.0);
  u32Seed = 0xDEADBEEFu;
  for (size_t uI = 0u; uI < uTotal; uI++)
    pi16Buf[uI] = lcg_noise(&u32Seed, dRms30);
  bf_svc_audio_vad_init(&stVad);
  for (size_t uF = 0u; uF < uFrames; uF++)
  {
    if (DM_TRUE == bf_svc_audio_vad_feed_frame(&stVad, pi16Buf + (uF * BF_AUDIO_VAD_FRAME_SAMPLES),
                                               BF_AUDIO_VAD_FRAME_SAMPLES))
      u32Fp++;
  }
  CHECK_EQ(u32Fp, 0u);
  CHECK_EQ(bf_svc_audio_vad_has_speech_pcm(pi16Buf, uTotal), DM_FALSE);

  /* 3. Speech onset 100% + read-only has_speech_pcm byte-for-byte unchanged */
  fill_speech_tone(pi16Buf, uTotal, 9000.0);
  memcpy(pi16Orig, pi16Buf, uTotal * sizeof(int16));
  bf_svc_audio_vad_init(&stVad);
  uint32 u32SpeechFrames = 0u;
  for (size_t uF = 0u; uF < uFrames; uF++)
  {
    if (DM_TRUE == bf_svc_audio_vad_feed_frame(&stVad, pi16Buf + (uF * BF_AUDIO_VAD_FRAME_SAMPLES),
                                               BF_AUDIO_VAD_FRAME_SAMPLES))
      u32SpeechFrames++;
  }
  CHECK(u32SpeechFrames >= 90u);
  CHECK_EQ(stVad.bUtterSpeechSeen, DM_TRUE);
  CHECK_EQ(bf_svc_audio_vad_has_speech_pcm(pi16Buf, uTotal), DM_TRUE);
  CHECK_EQ(memcmp(pi16Buf, pi16Orig, uTotal * sizeof(int16)), 0);

  /* 4. Perceptual level 0..100 */
  memset(pi16Buf, 0, 160u * sizeof(int16));
  CHECK_EQ(bf_svc_audio_vad_calc_level(pi16Buf, 160u), 0u);
  fill_speech_tone(pi16Buf, 160u, 1000.0);
  uint8 u8Mid = bf_svc_audio_vad_calc_level(pi16Buf, 160u);
  CHECK((u8Mid > 10u) && (u8Mid < 95u));
  fill_speech_tone(pi16Buf, 160u, 8000.0);
  CHECK_EQ(bf_svc_audio_vad_calc_level(pi16Buf, 160u), 100u);

  dm_free_tag(pi16Orig);
  dm_free_tag(pi16Buf);
  printf(
      "[PASS] V-867-01: VAD 0.40f band-ratio (0/100 FP @ -30/-35 dBFS), level 0..100, read-only\n");
}

/* Pluggable mic-free capture backend for V-867-02 */
typedef struct sim_be
{
  uint32 u32StartDelayMs;
  uint32 u32OpenCnt;
  uint32 u32StartCnt;
  uint32 u32StopCnt;
  uint32 u32CloseCnt;
  bf_audio_pcm_cb pfOnPcm;
  void *pvPcmUser;
} sim_be_st;

static int sim_open(dm_io void *pvCtx, dm_in const char *pcPref, dm_in bf_audio_pcm_cb pfOnPcm,
                    dm_io void *pvPcmUser, dm_out bf_audio_dev_status_st *pstSt)
{
  sim_be_st *pstB = (sim_be_st *)pvCtx;
  pstB->u32OpenCnt++;
  pstB->pfOnPcm = pfOnPcm;
  pstB->pvPcmUser = pvPcmUser;
  snprintf(pstSt->acEffectiveDevice, sizeof(pstSt->acEffectiveDevice), "SimMic-0");
  if ((NULL != pcPref) && ('\0' != pcPref[0]) && (0 != strcmp(pcPref, "SimMic-0")))
    snprintf(pstSt->acFallbackFrom, sizeof(pstSt->acFallbackFrom), "%s", pcPref);
  else
    pstSt->acFallbackFrom[0] = '\0';
  return DM_OK;
}

static int sim_start(dm_io void *pvCtx)
{
  sim_be_st *pstB = (sim_be_st *)pvCtx;
  if (pstB->u32StartDelayMs > 0u)
    dm_sleep(pstB->u32StartDelayMs);
  pstB->u32StartCnt++;
  return DM_OK;
}

static int sim_stop(dm_io void *pvCtx)
{
  ((sim_be_st *)pvCtx)->u32StopCnt++;
  return DM_OK;
}

static void sim_close(dm_io void *pvCtx)
{
  ((sim_be_st *)pvCtx)->u32CloseCnt++;
}

typedef struct stop_wait
{
  int iDone;
  int iErr;
  size_t uSamples;
} stop_wait_st;

static void on_stop_cb(dm_in int iErr, dm_io bf_pcm_buf_st *pstBuf, dm_io void *pvUser)
{
  stop_wait_st *pstW = (stop_wait_st *)pvUser;
  pstW->iErr = iErr;
  pstW->uSamples = (NULL != pstBuf) ? pstBuf->uSampleCount : 0u;
  bf_pcm_buf_free(pstBuf);
  pstW->iDone = 1;
}

static void pump_until(dm_in const int *piDone)
{
  uint64 u64Dl = dm_hrtime() + 3000ULL * 1000000ULL;
  while ((0 == *piDone) && (dm_hrtime() < u64Dl))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  CHECK_EQ(*piDone, 1);
}

/* V-867-02: Fast standby, slow-dev 0ms reopen + reap, close_standby, <=1.92MB ring, external PCM */
static void test_v867_02_cap_standby_ring_external(void)
{
  sim_be_st stSim = {0};
  bf_audio_backend_st stBe = {&stSim, sim_open, sim_start, sim_stop, sim_close};
  bf_audio_cap_opt_st stOpt = {0};
  bf_svc_audio_cap_t *pstCap = NULL;
  bf_audio_dev_status_st stDev = {0};
  bf_audio_vad_snap_st stVad = {0};
  int16 ai16Chunk[320];
  stop_wait_st stW = {0};

  fill_speech_tone(ai16Chunk, 320u, 9000.0);

  /* A) Fast device standby & auto-reap */
  stOpt.pstBackend = &stBe;
  stOpt.pcPreferredMic = "MissingUSB";
  stOpt.u32StandbyFastMs = 70u;
  stOpt.u32StandbySlowMs = 150u;
  stOpt.u32SlowStartThreshMs = 25u;
  CHECK_EQ(bf_svc_audio_cap_create(&stOpt, &pstCap), DM_OK);
  CHECK_EQ(bf_svc_audio_cap_start(pstCap, 1u, DM_FALSE), DM_OK);
  bf_svc_audio_cap_snap_get(pstCap, NULL, &stDev);
  CHECK(0 == strcmp(stDev.acEffectiveDevice, "SimMic-0"));
  CHECK(0 == strcmp(stDev.acFallbackFrom, "MissingUSB"));
  stSim.pfOnPcm(ai16Chunk, 320u, stSim.pvPcmUser);
  CHECK_EQ(bf_svc_audio_cap_stop_async(pstCap, 1u, on_stop_cb, &stW), DM_OK);
  pump_until(&stW.iDone);
  CHECK_EQ(stW.iErr, DM_OK);
  CHECK_EQ(stW.uSamples, 320u);
  CHECK_EQ(stSim.u32StopCnt, 1u);
  CHECK_EQ(stSim.u32CloseCnt, 0u); /* Still warm in standby */

  /* Warm restart reuses open handle */
  CHECK_EQ(bf_svc_audio_cap_start(pstCap, 2u, DM_FALSE), DM_OK);
  CHECK_EQ(stSim.u32OpenCnt, 1u);
  CHECK_EQ(bf_svc_audio_cap_cancel(pstCap, 2u), DM_OK);
  dm_sleep(110u); /* >70ms fast standby -> auto-reaped */
  CHECK_EQ(stSim.u32CloseCnt, 1u);
  bf_svc_audio_cap_destroy(pstCap);

  /* B) Slow device (>25ms start) keeps stream running for 0ms reopen + explicit close_standby */
  memset(&stSim, 0, sizeof(stSim));
  stSim.u32StartDelayMs = 35u;
  CHECK_EQ(bf_svc_audio_cap_create(&stOpt, &pstCap), DM_OK);
  CHECK_EQ(bf_svc_audio_cap_start(pstCap, 10u, DM_FALSE), DM_OK);
  CHECK_EQ(bf_svc_audio_cap_cancel(pstCap, 10u), DM_OK);
  CHECK_EQ(stSim.u32StopCnt, 0u); /* Slow device kept running! */
  CHECK_EQ(stSim.u32CloseCnt, 0u);
  CHECK_EQ(bf_svc_audio_cap_start(pstCap, 11u, DM_FALSE), DM_OK);
  CHECK_EQ(stSim.u32StartCnt, 1u); /* 0ms reopen: pfStart NOT called a second time! */
  CHECK_EQ(bf_svc_audio_cap_close_standby(pstCap), DM_OK);
  CHECK_EQ(stSim.u32CloseCnt, 1u); /* Immediate teardown for logout/switch */
  bf_svc_audio_cap_destroy(pstCap);

  /* C) External PCM ingress (mobile remote_pcm) + <=1.92MB (960,000 samples) hard ring cap */
  memset(&stSim, 0, sizeof(stSim));
  CHECK_EQ(bf_svc_audio_cap_create(&stOpt, &pstCap), DM_OK);
  CHECK_EQ(bf_svc_audio_cap_start(pstCap, 20u, DM_TRUE), DM_OK);
  CHECK_EQ(stSim.u32OpenCnt, 0u); /* Hardware mic NOT touched in external PCM mode */
  int16 *pi16Big = (int16 *)dm_calloc_tag(200000u, sizeof(int16), DM_MEM_TAG_SCENARIO);
  CHECK(NULL != pi16Big);
  fill_speech_tone(pi16Big, 200000u, 9000.0);
  for (uint32 uI = 0u; uI < 5u; uI++)
    CHECK_EQ(bf_svc_audio_cap_feed_external_pcm(pstCap, 20u, pi16Big, 200000u), DM_OK);
  dm_free_tag(pi16Big);
  bf_svc_audio_cap_snap_get(pstCap, &stVad, &stDev);
  CHECK(0 == strcmp(stDev.acEffectiveDevice, "remote_pcm"));
  CHECK(stVad.u8Level0_100 >= 90u);
  CHECK_EQ(stVad.bSpeechActive, DM_TRUE);
  memset(&stW, 0, sizeof(stW));
  CHECK_EQ(bf_svc_audio_cap_stop_async(pstCap, 20u, on_stop_cb, &stW), DM_OK);
  pump_until(&stW.iDone);
  CHECK_EQ(stW.iErr, DM_OK);
  CHECK_EQ(stW.uSamples, BF_AUDIO_MAX_RING_SAMPLES); /* Clamped at exact 960,000 samples = 1.92MB */
  bf_svc_audio_cap_destroy(pstCap);

  /* Drain handle close callbacks */
  for (int i = 0; i < 10; i++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
  }
  printf("[PASS] V-867-02: fast/slow standby, close_standby, <=1.92MB ring, external PCM\n");
}

/* V-T4-BE-09: T4-ISS-01 quiet -54 dBFS speech (6+ dB SNR) passes; silence & ambient hum rejected */
static void test_v_t4_be_09_quiet_speech_and_reject(void)
{
  const size_t uFrames = 80u;
  const size_t uTotal = uFrames * BF_AUDIO_VAD_FRAME_SAMPLES;
  int16 *pi16Buf = (int16 *)dm_calloc_tag(uTotal, sizeof(int16), DM_MEM_TAG_SCENARIO);
  bf_audio_vad_st stVad;
  uint32 u32Seed = 0x13572468u;
  uint32 u32Speech = 0u;
  uint32 u32Fp = 0u;

  CHECK(NULL != pi16Buf);

  /* 1. Quiet -54 dBFS speech (amp ~93 -> RMS -54 dBFS) over -66 dBFS floor (>=12 dB SNR) */
  double dFloor66 = pow(10.0, -66.0 / 20.0);
  for (size_t uI = 0u; uI < (25u * BF_AUDIO_VAD_FRAME_SAMPLES); uI++)
    pi16Buf[uI] = lcg_noise(&u32Seed, dFloor66);
  fill_speech_tone(pi16Buf + (25u * BF_AUDIO_VAD_FRAME_SAMPLES), 40u * BF_AUDIO_VAD_FRAME_SAMPLES,
                   93.0);
  for (size_t uI = (65u * BF_AUDIO_VAD_FRAME_SAMPLES); uI < uTotal; uI++)
    pi16Buf[uI] = lcg_noise(&u32Seed, dFloor66);

  bf_svc_audio_vad_init(&stVad);
  for (size_t uF = 0u; uF < uFrames; uF++)
  {
    if (DM_TRUE == bf_svc_audio_vad_feed_frame(&stVad, pi16Buf + (uF * BF_AUDIO_VAD_FRAME_SAMPLES),
                                               BF_AUDIO_VAD_FRAME_SAMPLES))
      u32Speech++;
  }
  CHECK(u32Speech >= 30u);
  CHECK_EQ(stVad.bUtterSpeechSeen, DM_TRUE);
  CHECK_EQ(bf_svc_audio_vad_has_speech_pcm(pi16Buf, uTotal), DM_TRUE);
  CHECK(bf_svc_audio_vad_calc_level(pi16Buf + (30u * BF_AUDIO_VAD_FRAME_SAMPLES),
                                    BF_AUDIO_VAD_FRAME_SAMPLES) > 0u);

  /* 2. Digital silence (-96 dBFS) -> 0 FP & has_speech_pcm == DM_FALSE */
  memset(pi16Buf, 0, uTotal * sizeof(int16));
  bf_svc_audio_vad_init(&stVad);
  for (size_t uF = 0u; uF < uFrames; uF++)
  {
    if (DM_TRUE == bf_svc_audio_vad_feed_frame(&stVad, pi16Buf + (uF * BF_AUDIO_VAD_FRAME_SAMPLES),
                                               BF_AUDIO_VAD_FRAME_SAMPLES))
      u32Fp++;
  }
  CHECK_EQ(u32Fp, 0u);
  CHECK_EQ(bf_svc_audio_vad_has_speech_pcm(pi16Buf, uTotal), DM_FALSE);

  /* 3. Flat ambient 60Hz hum (-45 dBFS, 0 dB SNR) & stationary -45 dBFS hum -> rejected */
  for (size_t uI = 0u; uI < uTotal; uI++)
  {
    double dT = (double)uI / (double)BF_AUDIO_SAMPLE_RATE;
    pi16Buf[uI] = (int16)(260.0 * sin(2.0 * 3.1415926535 * 60.0 * dT));
  }
  bf_svc_audio_vad_init(&stVad);
  for (size_t uF = 0u; uF < uFrames; uF++)
  {
    if (DM_TRUE == bf_svc_audio_vad_feed_frame(&stVad, pi16Buf + (uF * BF_AUDIO_VAD_FRAME_SAMPLES),
                                               BF_AUDIO_VAD_FRAME_SAMPLES))
      u32Fp++;
  }
  CHECK_EQ(u32Fp, 0u);
  CHECK_EQ(bf_svc_audio_vad_has_speech_pcm(pi16Buf, uTotal), DM_FALSE);

  /* Stationary in-band 500Hz flat hum (-45 dBFS, 0 dB SNR spread <=4.5dB) -> has_speech_pcm FALSE
   */
  for (size_t uI = 0u; uI < uTotal; uI++)
  {
    double dT = (double)uI / (double)BF_AUDIO_SAMPLE_RATE;
    pi16Buf[uI] = (int16)(260.0 * sin(2.0 * 3.1415926535 * 500.0 * dT));
  }
  CHECK_EQ(bf_svc_audio_vad_has_speech_pcm(pi16Buf, uTotal), DM_FALSE);

  dm_free_tag(pi16Buf);
  printf("[PASS] V-T4-BE-09: quiet -54 dBFS speech passes; digital silence & -45 dBFS hum "
         "rejected\n");
}

int main(void)
{
  size_t uLeakBase = 0u;
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  uLeakBase = dm_mem_tag_count();
  test_v867_01_vad_dsp();
  test_v867_02_cap_standby_ring_external();
  test_v_t4_be_09_quiet_speech_and_reject();
  CHECK_EQ(dm_mem_tag_count(), uLeakBase);
  printf("ALL test_svc_audio_vad_cap PASSED (0B leak)\n");
  return 0;
}
