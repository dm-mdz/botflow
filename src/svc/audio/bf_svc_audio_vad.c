/**
 ******************************************************************************
 * @file    bf_svc_audio_vad.c
 * @brief   BF-867 L1 旁路只读 VAD 核心实现（严格对齐 Yiwei_C @ ac9c850 声学参数：
 *          300-3400Hz 级联 DF-II Transposed Biquad、0.40f 功率频带占比防噪、
 *          <0.55f 冷启动底噪快收敛、400ms 双窗口防死锁、感知电平 0..100、双判据只读门控）。
 ******************************************************************************
 */

#include "svc/audio/bf_svc_audio_vad.h"

#include <math.h>
#include <string.h>

/* 300Hz 2阶 Butterworth 高通 & 3400Hz 2阶 Butterworth 低通 (fs=16000Hz) */
#define BF_VAD_HPF_B0 0.92006616f
#define BF_VAD_HPF_B1 (-1.84013232f)
#define BF_VAD_HPF_B2 0.92006616f
#define BF_VAD_HPF_A1 (-1.83373266f)
#define BF_VAD_HPF_A2 0.84653197f
#define BF_VAD_LPF_B0 0.22711796f
#define BF_VAD_LPF_B1 0.45423593f
#define BF_VAD_LPF_B2 0.22711796f
#define BF_VAD_LPF_A1 (-0.27666461f)
#define BF_VAD_LPF_A2 0.18513647f

#define BF_VAD_FLOOR_INIT_DB (-62.0f)
#define BF_VAD_FLOOR_MIN_DB (-75.0f)
#define BF_VAD_FLOOR_MAX_DB (-28.0f)
#define BF_VAD_DB_FLOOR (-96.0f)
#define BF_VAD_ABS_ON_DB (-56.0f)
#define BF_VAD_ABS_OFF_DB (-59.0f)
#define BF_VAD_SNR_ON_DB 6.0f
#define BF_VAD_SNR_OFF_DB 3.5f
#define BF_VAD_MOD_ABS_MIN_DB (-57.0f)
#define BF_VAD_MOD_SNR_MIN_DB 5.5f
#define BF_VAD_BAND_RATIO_MIN 0.30f
#define BF_VAD_COLD_RATIO_MAX 0.55f
#define BF_VAD_COLD_FRAMES 20u
#define BF_VAD_STAT_SPREAD_DB 4.5f
#define BF_VAD_DOM_DB_MIN (-29.0f)
#define BF_VAD_DOM_RATIO_MIN 0.55f
#define BF_VAD_HIST_BINS 32u
#define BF_VAD_HIST_MIN_DB (-80.0f)
#define BF_VAD_HIST_SPAN_DB 52.0f
#define BF_VAD_HIST_STEP_DB (BF_VAD_HIST_SPAN_DB / (float)BF_VAD_HIST_BINS)
#define BF_VAD_LVL_MIN_DB (-58.0)
#define BF_VAD_LVL_MAX_DB (-20.0)
#define BF_VAD_LVL_GAMMA 0.55

static float vad__clamp_floor(dm_in float fDb)
{
  if (fDb < BF_VAD_FLOOR_MIN_DB)
    return BF_VAD_FLOOR_MIN_DB;
  if (fDb > BF_VAD_FLOOR_MAX_DB)
    return BF_VAD_FLOOR_MAX_DB;
  return fDb;
}

static void vad__frame_energy(dm_io bf_audio_biquad_st *pstHpf, dm_io bf_audio_biquad_st *pstLpf,
                              dm_in const int16 *pi16Pcm, dm_in size_t uSamples,
                              dm_out float *pfBandDbOut, dm_out float *pfBandRatioOut)
{
  float fFullSq = 0.0f;
  float fBandSq = 0.0f;
  size_t uI = 0u;
  float fRms = 0.0f;
  float fDb = BF_VAD_DB_FLOOR;

  for (uI = 0u; uI < uSamples; uI++)
  {
    float fX = (float)pi16Pcm[uI] * (1.0f / 32768.0f);
    float fH = (BF_VAD_HPF_B0 * fX) + pstHpf->fZ1;
    float fB = 0.0f;
    pstHpf->fZ1 = (BF_VAD_HPF_B1 * fX) - (BF_VAD_HPF_A1 * fH) + pstHpf->fZ2;
    pstHpf->fZ2 = (BF_VAD_HPF_B2 * fX) - (BF_VAD_HPF_A2 * fH);
    fB = (BF_VAD_LPF_B0 * fH) + pstLpf->fZ1;
    pstLpf->fZ1 = (BF_VAD_LPF_B1 * fH) - (BF_VAD_LPF_A1 * fB) + pstLpf->fZ2;
    pstLpf->fZ2 = (BF_VAD_LPF_B2 * fH) - (BF_VAD_LPF_A2 * fB);
    fFullSq += fX * fX;
    fBandSq += fB * fB;
  }
  fRms = sqrtf(fBandSq / (float)uSamples);
  fDb = (fRms > 1e-5f) ? (20.0f * log10f(fRms)) : BF_VAD_DB_FLOOR;
  *pfBandDbOut = (fDb < BF_VAD_DB_FLOOR) ? BF_VAD_DB_FLOOR : fDb;
  *pfBandRatioOut = fBandSq / (fFullSq + 1e-12f);
}

void bf_svc_audio_vad_init(dm_out bf_audio_vad_st *pstVad)
{
  if (NULL == pstVad)
    return;
  memset(pstVad, 0, sizeof(*pstVad));
  pstVad->fNoiseFloorDb = BF_VAD_FLOOR_INIT_DB;
  pstVad->fWinMinDb = 0.0f;
  pstVad->fWinMaxDb = BF_VAD_DB_FLOOR;
}

void bf_svc_audio_vad_reset(dm_io bf_audio_vad_st *pstVad)
{
  float fPrevFloor = BF_VAD_FLOOR_INIT_DB;
  if (NULL == pstVad)
    return;
  fPrevFloor = vad__clamp_floor(pstVad->fNoiseFloorDb);
  bf_svc_audio_vad_init(pstVad);
  pstVad->fNoiseFloorDb = fPrevFloor;
}

static void vad__update_floor(dm_io bf_audio_vad_st *pstVad, dm_in float fBandDb,
                              dm_in float fBandRatio)
{
  bool_t bCold = (pstVad->u32FrameCount < BF_VAD_COLD_FRAMES) ? DM_TRUE : DM_FALSE;

  if (0u == pstVad->u32WinFrames)
  {
    pstVad->fWinMinDb = fBandDb;
    pstVad->fWinMaxDb = fBandDb;
  }
  else
  {
    if (fBandDb < pstVad->fWinMinDb)
      pstVad->fWinMinDb = fBandDb;
    if (fBandDb > pstVad->fWinMaxDb)
      pstVad->fWinMaxDb = fBandDb;
  }
  pstVad->u32WinFrames++;

  if ((DM_TRUE == bCold) && (fBandRatio < BF_VAD_COLD_RATIO_MAX))
  {
    pstVad->fNoiseFloorDb =
        (0u == pstVad->u32FrameCount)
            ? vad__clamp_floor(fBandDb)
            : vad__clamp_floor((0.65f * pstVad->fNoiseFloorDb) + (0.35f * fBandDb));
  }
  else if (DM_FALSE == pstVad->bSpeechActive)
  {
    float fAlpha = (fBandRatio < BF_VAD_COLD_RATIO_MAX)
                       ? ((fBandDb < pstVad->fNoiseFloorDb) ? 0.18f : 0.08f)
                       : ((fBandDb < pstVad->fNoiseFloorDb) ? 0.12f : 0.025f);
    pstVad->fNoiseFloorDb =
        vad__clamp_floor(((1.0f - fAlpha) * pstVad->fNoiseFloorDb) + (fAlpha * fBandDb));
  }

  if (pstVad->u32WinFrames >= BF_AUDIO_VAD_WIN_FRAMES)
  {
    if (((pstVad->fWinMaxDb - pstVad->fWinMinDb) <= BF_VAD_STAT_SPREAD_DB) &&
        (pstVad->fWinMinDb > (pstVad->fNoiseFloorDb + 2.0f)))
      pstVad->fNoiseFloorDb =
          vad__clamp_floor((0.50f * pstVad->fNoiseFloorDb) + (0.50f * pstVad->fWinMinDb));
    pstVad->u32WinFrames = 0u;
    pstVad->fWinMinDb = 0.0f;
    pstVad->fWinMaxDb = BF_VAD_DB_FLOOR;
  }
}

bool_t bf_svc_audio_vad_feed_frame(dm_io bf_audio_vad_st *pstVad, dm_in const int16 *pi16Pcm,
                                   dm_in size_t uSamples)
{
  float fBandDb = BF_VAD_DB_FLOOR;
  float fBandRatio = 0.0f;
  float fNeedAbs = 0.0f;
  float fNeedSnr = 0.0f;
  bool_t bVoiceFrame = DM_FALSE;

  if ((NULL == pstVad) || (NULL == pi16Pcm) || (0u == uSamples))
    return DM_FALSE;

  vad__frame_energy(&pstVad->stHpf, &pstVad->stLpf, pi16Pcm, uSamples, &fBandDb, &fBandRatio);
  if ((pstVad->u32FrameCount < BF_VAD_COLD_FRAMES) && (fBandRatio < BF_VAD_COLD_RATIO_MAX))
  {
    vad__update_floor(pstVad, fBandDb, fBandRatio);
    pstVad->u32FrameCount++;
    pstVad->u32OnsetStreak = pstVad->u32HangoverLeft = 0u;
    pstVad->bSpeechActive = DM_FALSE;
    return DM_FALSE;
  }

  fNeedAbs = (DM_TRUE == pstVad->bSpeechActive) ? BF_VAD_ABS_OFF_DB : BF_VAD_ABS_ON_DB;
  fNeedSnr = (DM_TRUE == pstVad->bSpeechActive) ? BF_VAD_SNR_OFF_DB : BF_VAD_SNR_ON_DB;
  if ((fBandDb >= fNeedAbs) && ((fBandDb - pstVad->fNoiseFloorDb) >= fNeedSnr) &&
      (fBandRatio >= BF_VAD_BAND_RATIO_MIN))
    bVoiceFrame = DM_TRUE;

  if (DM_TRUE == bVoiceFrame)
  {
    pstVad->u32OnsetStreak++;
    pstVad->u32HangoverLeft = BF_AUDIO_VAD_HANGOVER_FRAMES;
    if (pstVad->u32OnsetStreak >= BF_AUDIO_VAD_ONSET_FRAMES)
    {
      pstVad->bSpeechActive = DM_TRUE;
      pstVad->bUtterSpeechSeen = DM_TRUE;
    }
  }
  else
  {
    pstVad->u32OnsetStreak = 0u;
    if (pstVad->u32HangoverLeft > 0u)
      pstVad->u32HangoverLeft--;
    else
      pstVad->bSpeechActive = DM_FALSE;
  }

  vad__update_floor(pstVad, fBandDb, fBandRatio);
  pstVad->u32FrameCount++;
  return pstVad->bSpeechActive;
}

uint8 bf_svc_audio_vad_calc_level(dm_in const int16 *pi16Pcm, dm_in size_t uSamples)
{
  double dSq = 0.0;
  double dRms = 0.0;
  double dDb = -100.0;
  size_t uI = 0u;

  if ((NULL == pi16Pcm) || (0u == uSamples))
    return 0u;
  for (uI = 0u; uI < uSamples; uI++)
  {
    double dV = (double)pi16Pcm[uI] / 32768.0;
    dSq += dV * dV;
  }
  dRms = sqrt(dSq / (double)uSamples);
  if (dRms <= 1e-6)
    return 0u;
  dDb = 20.0 * log10(dRms);
  if (dDb <= BF_VAD_LVL_MIN_DB)
    return 0u;
  if (dDb >= BF_VAD_LVL_MAX_DB)
    return 100u;
  return (uint8)(pow((dDb - BF_VAD_LVL_MIN_DB) / (BF_VAD_LVL_MAX_DB - BF_VAD_LVL_MIN_DB),
                     BF_VAD_LVL_GAMMA) *
                     100.0 +
                 0.5);
}

bool_t bf_svc_audio_vad_has_speech_pcm(dm_in const int16 *pi16Pcm, dm_in size_t uSamples)
{
  size_t uFrames = 0u, uI = 0u;
  bf_audio_biquad_st stHpf = {0.0f, 0.0f}, stLpf = {0.0f, 0.0f};
  uint32 au32Hist[BF_VAD_HIST_BINS];
  float fMinDb = 0.0f, fMaxDb = BF_VAD_DB_FLOOR;
  float fFloor = BF_VAD_FLOOR_INIT_DB, fThreshSnr = BF_VAD_ABS_ON_DB,
        fThreshMod = BF_VAD_MOD_ABS_MIN_DB;
  uint32 u32SnrRun = 0u, u32ModRun = 0u, u32DomRun = 0u;
  bool_t bStationary = DM_FALSE;

  if ((NULL == pi16Pcm) || (0u == uSamples))
    return DM_FALSE;
  uFrames = uSamples / BF_AUDIO_VAD_FRAME_SAMPLES;
  if (uFrames < BF_AUDIO_VAD_ONSET_FRAMES)
    return DM_FALSE;
  memset(au32Hist, 0, sizeof(au32Hist));

  for (uI = 0u; uI < uFrames; uI++)
  {
    float fDb = BF_VAD_DB_FLOOR, fRatio = 0.0f;
    vad__frame_energy(&stHpf, &stLpf, pi16Pcm + (uI * BF_AUDIO_VAD_FRAME_SAMPLES),
                      BF_AUDIO_VAD_FRAME_SAMPLES, &fDb, &fRatio);
    if ((0u == uI) || (fDb < fMinDb))
      fMinDb = fDb;
    if (fDb > fMaxDb)
      fMaxDb = fDb;
    float fNorm = (fDb - BF_VAD_HIST_MIN_DB) / BF_VAD_HIST_STEP_DB;
    uint32 u32B =
        (fNorm <= 0.0f)
            ? 0u
            : ((fNorm >= (float)(BF_VAD_HIST_BINS - 1u)) ? (BF_VAD_HIST_BINS - 1u) : (uint32)fNorm);
    au32Hist[u32B]++;
  }
  if (fMaxDb < BF_VAD_MOD_ABS_MIN_DB)
    return DM_FALSE;
  if (uFrames >= BF_AUDIO_VAD_WIN_FRAMES)
  {
    uint32 u32Tgt = (uint32)(uFrames / 10u), u32Acc = 0u, u32B = 0u;
    float fP10 = BF_VAD_FLOOR_MAX_DB;
    for (u32B = 0u; u32B < BF_VAD_HIST_BINS; u32B++)
    {
      u32Acc += au32Hist[u32B];
      if (u32Acc > u32Tgt)
      {
        fP10 = BF_VAD_HIST_MIN_DB + (((float)u32B + 0.5f) * BF_VAD_HIST_STEP_DB);
        break;
      }
    }
    fFloor = vad__clamp_floor(fP10);
  }
  else
  {
    fFloor = vad__clamp_floor(fMinDb);
  }
  bStationary = ((fMaxDb - fFloor) <= BF_VAD_STAT_SPREAD_DB) ? DM_TRUE : DM_FALSE;
  fThreshSnr = ((fFloor + BF_VAD_SNR_ON_DB) > BF_VAD_ABS_ON_DB) ? (fFloor + BF_VAD_SNR_ON_DB)
                                                                : BF_VAD_ABS_ON_DB;
  fThreshMod = ((fFloor + BF_VAD_MOD_SNR_MIN_DB) > BF_VAD_MOD_ABS_MIN_DB)
                   ? (fFloor + BF_VAD_MOD_SNR_MIN_DB)
                   : BF_VAD_MOD_ABS_MIN_DB;

  memset(&stHpf, 0, sizeof(stHpf));
  memset(&stLpf, 0, sizeof(stLpf));
  for (uI = 0u; uI < uFrames; uI++)
  {
    float fDb = BF_VAD_DB_FLOOR, fRatio = 0.0f;
    vad__frame_energy(&stHpf, &stLpf, pi16Pcm + (uI * BF_AUDIO_VAD_FRAME_SAMPLES),
                      BF_AUDIO_VAD_FRAME_SAMPLES, &fDb, &fRatio);
    if ((DM_FALSE == bStationary) && (fDb >= fThreshSnr) && (fRatio >= BF_VAD_BAND_RATIO_MIN))
    {
      if (++u32SnrRun >= BF_AUDIO_VAD_ONSET_FRAMES)
        return DM_TRUE;
    }
    else
      u32SnrRun = 0u;
    if ((DM_FALSE == bStationary) && ((fMaxDb - fFloor) >= BF_VAD_MOD_SNR_MIN_DB) &&
        (fDb >= fThreshMod) && (fRatio >= BF_VAD_BAND_RATIO_MIN))
    {
      if (++u32ModRun >= BF_AUDIO_VAD_ONSET_FRAMES)
        return DM_TRUE;
    }
    else
      u32ModRun = 0u;
    if ((fDb >= BF_VAD_DOM_DB_MIN) && (fRatio >= BF_VAD_DOM_RATIO_MIN))
    {
      if (++u32DomRun >= BF_AUDIO_VAD_ONSET_FRAMES)
        return DM_TRUE;
    }
    else
      u32DomRun = 0u;
  }
  return DM_FALSE;
}
