/**
 ******************************************************************************
 * @file    bf_svc_audio_cap.c
 * @brief   BF-867 L1 音频采集引擎核心实现（专用工作线程 + 有界 <=1.92MB 环形缓冲 +
 *          15s 快速 / 120s 慢热蓝牙双档热待机 + 旁路只读 VAD + 移动端外源 PCM 注入）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.audio.cap"

#include "svc/audio/bf_svc_audio_cap.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/mem.h>
#include <string.h>

#define BF_CAP_INIT_RING_CAP 64000u
#define BF_CAP_NOW_MS() (dm_hrtime() / 1000000ULL)
#define BF_OPT_OR(o, f, d) (((NULL != (o)) && ((o)->f > 0u)) ? (o)->f : (d))

typedef enum bf_cap_cmd
{
  BF_CAP_CMD_START_HW = 1,
  BF_CAP_CMD_STOP = 2,
  BF_CAP_CMD_CANCEL = 3,
  BF_CAP_CMD_CLOSE_STANDBY = 4,
  BF_CAP_CMD_EXIT = 5
} bf_cap_cmd_et;

struct bf_svc_audio_cap
{
  bf_audio_backend_st stBe;
  char acPrefMic[BF_AUDIO_DEV_NAME_CAP], acOpenMic[BF_AUDIO_DEV_NAME_CAP];
  bf_audio_dev_status_st stDevStatus;
  uint32 u32WarnSec, u32MaxSec, u32StandbyFastMs, u32StandbySlowMs, u32SlowStartMs;
  dm_mutex_t stMu;
  dm_cond_t stCond, stDoneCond;
  dm_thread_t stThread;
  dm_async_st *pstAsync;
  bool_t bThrRun, bRec, bExtPcm, bDevOpen, bDevRun, bSlowDev, bWarnSent, bCmdPend, bCmdDone;
  bool_t bPendWarn, bPendDone, bPendAuto;
  uint64 u64Sid, u64TotalCap, u64StandbyDlMs, u64CmdSid, u64PendWarnSid;
  int16 *pi16Ring;
  size_t uRingCnt, uRingCap, uVadRem;
  bf_audio_vad_st stVad;
  int16 ai16VadRem[BF_AUDIO_VAD_FRAME_SAMPLES];
  uint8 u8Level;
  bf_cap_cmd_et eCmd;
  int iCmdRc, iPendErr, iPendWarnCode;
  bf_audio_events_st stEvents;
  bf_audio_done_cb pfStopDone;
  void *pvStopUser;
  bf_pcm_buf_st *pstPendBuf;
};

static void cap__on_async_close(dm_io dm_handle_st *pstH)
{
  dm_free_tag(pstH);
}
static bf_pcm_buf_st *cap__alloc_pcm(dm_in uint64 u64Sid, dm_in const int16 *pi16Src,
                                     dm_in size_t uCnt)
{
  bf_pcm_buf_st *pstB = (bf_pcm_buf_st *)dm_calloc_tag(1u, sizeof(*pstB), DM_MEM_TAG_SCENARIO);
  if (NULL == pstB)
    return NULL;
  pstB->u64SessionID = u64Sid;
  pstB->u32SampleRate = BF_AUDIO_SAMPLE_RATE;
  pstB->uSampleCount = uCnt;
  pstB->u32DurationMs = (uint32)((uCnt * 1000u) / BF_AUDIO_SAMPLE_RATE);
  if ((uCnt > 0u) && (NULL == (pstB->pi16Samples = (int16 *)dm_malloc_tag(uCnt * sizeof(int16),
                                                                          DM_MEM_TAG_SCENARIO))))
  {
    dm_free_tag(pstB);
    return NULL;
  }
  if (uCnt > 0u)
    memcpy(pstB->pi16Samples, pi16Src, uCnt * sizeof(int16));
  return pstB;
}

static void cap__queue_done(dm_io bf_svc_audio_cap_t *pstC, dm_in uint64 u64Sid, dm_in bool_t bAuto)
{
  bf_pcm_buf_st *pstBuf = cap__alloc_pcm(u64Sid, pstC->pi16Ring, pstC->uRingCnt);
  pstC->bRec = pstC->bExtPcm = DM_FALSE;
  pstC->uRingCnt = 0u;
  pstC->u8Level = 0u;
  bf_pcm_buf_free(pstC->pstPendBuf);
  pstC->pstPendBuf = pstBuf;
  pstC->iPendErr = (NULL != pstBuf) ? DM_OK : DM_ALLOC;
  pstC->bPendAuto = bAuto;
  pstC->bPendDone = DM_TRUE;
  if (NULL != pstC->pstAsync)
    (void)dm_async_send(pstC->pstAsync);
}

static void cap__ingest_locked(dm_io bf_svc_audio_cap_t *pstC, dm_in const int16 *pi16Pcm,
                               dm_in size_t uCnt)
{
  size_t uPos = 0u, uNeed = 0u;
  uint64 u64Warn = (uint64)pstC->u32WarnSec * (uint64)BF_AUDIO_SAMPLE_RATE;
  uint64 u64Max = (uint64)pstC->u32MaxSec * (uint64)BF_AUDIO_SAMPLE_RATE;
  if ((DM_FALSE == pstC->bRec) || (NULL == pi16Pcm) || (0u == uCnt))
    return;
  pstC->u8Level = bf_svc_audio_vad_calc_level(pi16Pcm, uCnt);
  while (uPos < uCnt)
  {
    size_t uTake = BF_AUDIO_VAD_FRAME_SAMPLES - pstC->uVadRem;
    uTake = (uTake > (uCnt - uPos)) ? (uCnt - uPos) : uTake;
    memcpy(pstC->ai16VadRem + pstC->uVadRem, pi16Pcm + uPos, uTake * sizeof(int16));
    pstC->uVadRem += uTake;
    uPos += uTake;
    if (pstC->uVadRem >= BF_AUDIO_VAD_FRAME_SAMPLES)
    {
      (void)bf_svc_audio_vad_feed_frame(&pstC->stVad, pstC->ai16VadRem, BF_AUDIO_VAD_FRAME_SAMPLES);
      pstC->uVadRem = 0u;
    }
  }
  if (uCnt >= BF_AUDIO_MAX_RING_SAMPLES)
  {
    pi16Pcm += (uCnt - BF_AUDIO_MAX_RING_SAMPLES);
    uCnt = BF_AUDIO_MAX_RING_SAMPLES;
    pstC->uRingCnt = 0u;
  }
  if ((uNeed = pstC->uRingCnt + uCnt) > BF_AUDIO_MAX_RING_SAMPLES)
  {
    size_t uDrop = uNeed - BF_AUDIO_MAX_RING_SAMPLES;
    memmove(pstC->pi16Ring, pstC->pi16Ring + uDrop, (pstC->uRingCnt - uDrop) * sizeof(int16));
    pstC->uRingCnt -= uDrop;
    uNeed = BF_AUDIO_MAX_RING_SAMPLES;
  }
  if (uNeed > pstC->uRingCap)
  {
    size_t uCap = (pstC->uRingCap > 0u) ? (pstC->uRingCap * 2u) : BF_CAP_INIT_RING_CAP;
    while (uCap < uNeed)
      uCap *= 2u;
    uCap = (uCap > BF_AUDIO_MAX_RING_SAMPLES) ? BF_AUDIO_MAX_RING_SAMPLES : uCap;
    int16 *pi16New = (NULL != pstC->pi16Ring)
                         ? (int16 *)dm_realloc_tag(pstC->pi16Ring, uCap * sizeof(int16))
                         : (int16 *)dm_malloc_tag(uCap * sizeof(int16), DM_MEM_TAG_SCENARIO);
    if (NULL == pi16New)
      return;
    pstC->pi16Ring = pi16New;
    pstC->uRingCap = uCap;
  }
  memcpy(pstC->pi16Ring + pstC->uRingCnt, pi16Pcm, uCnt * sizeof(int16));
  pstC->uRingCnt += uCnt;
  pstC->u64TotalCap += (uint64)uCnt;
  if ((u64Warn > 0u) && (DM_FALSE == pstC->bWarnSent) && (pstC->u64TotalCap >= u64Warn))
  {
    pstC->bWarnSent = pstC->bPendWarn = DM_TRUE;
    pstC->u64PendWarnSid = pstC->u64Sid;
    pstC->iPendWarnCode = BF_AUDIO_WARN_29MIN;
    if (NULL != pstC->pstAsync)
      (void)dm_async_send(pstC->pstAsync);
  }
  if ((u64Max > 0u) && (pstC->u64TotalCap >= u64Max))
    cap__queue_done(pstC, pstC->u64Sid, DM_TRUE);
}

static void cap__on_be_pcm(dm_in const int16 *pi16Samples, dm_in size_t uCnt, dm_io void *pvUser)
{
  bf_svc_audio_cap_t *pstC = (bf_svc_audio_cap_t *)pvUser;
  if ((NULL != pstC) && (NULL != pi16Samples) && (uCnt > 0u))
  {
    dm_mutex_lock(&pstC->stMu);
    if ((DM_TRUE == pstC->bRec) && (DM_FALSE == pstC->bExtPcm))
      cap__ingest_locked(pstC, pi16Samples, uCnt);
    dm_mutex_unlock(&pstC->stMu);
  }
}

static void cap__on_async_ev(dm_io dm_async_st *pstAsync)
{
  bf_svc_audio_cap_t *pstC = (bf_svc_audio_cap_t *)pstAsync->data;
  if (NULL == pstC)
    return;
  dm_mutex_lock(&pstC->stMu);
  bool_t bWarn = pstC->bPendWarn, bDone = pstC->bPendDone, bAuto = pstC->bPendAuto;
  int iErr = pstC->iPendErr, iWarn = pstC->iPendWarnCode;
  uint64 u64WSid = pstC->u64PendWarnSid;
  bf_pcm_buf_st *pstBuf = pstC->pstPendBuf;
  bf_audio_done_cb pfDone = bAuto ? pstC->stEvents.pfOnAutoStop : pstC->pfStopDone;
  void *pvDoneU = bAuto ? pstC->stEvents.pvUser : pstC->pvStopUser;
  bf_audio_warn_cb pfWarn = pstC->stEvents.pfOnWarn;
  void *pvEvU = pstC->stEvents.pvUser;
  pstC->bPendWarn = pstC->bPendDone = pstC->bPendAuto = DM_FALSE;
  pstC->pstPendBuf = NULL;
  if ((DM_TRUE == bDone) && (DM_FALSE == bAuto))
    pstC->pfStopDone = NULL;
  dm_mutex_unlock(&pstC->stMu);
  if ((DM_TRUE == bWarn) && (NULL != pfWarn))
    pfWarn(u64WSid, iWarn, pvEvU);
  if ((DM_TRUE == bDone) && (NULL != pfDone))
    pfDone(iErr, pstBuf, pvDoneU);
  else if (DM_TRUE == bDone)
    bf_pcm_buf_free(pstBuf);
}

static void cap__hw_close(dm_io bf_svc_audio_cap_t *pstC)
{
  if ((DM_TRUE == pstC->bDevRun) && (NULL != pstC->stBe.pfStop))
    (void)pstC->stBe.pfStop(pstC->stBe.pvCtx);
  if ((DM_TRUE == pstC->bDevOpen) && (NULL != pstC->stBe.pfClose))
    pstC->stBe.pfClose(pstC->stBe.pvCtx);
  pstC->bDevRun = pstC->bDevOpen = pstC->bSlowDev = DM_FALSE;
  pstC->acOpenMic[0] = '\0';
  pstC->u64StandbyDlMs = 0u;
}

static int cap__hw_start(dm_io bf_svc_audio_cap_t *pstC, dm_in const char *pcPrefMic,
                         dm_out bf_audio_dev_status_st *pstSt)
{
  int iRc = DM_OK;
  if ((DM_FALSE == pstC->bDevOpen) || (0 != strcmp(pstC->acOpenMic, pcPrefMic)))
  {
    cap__hw_close(pstC);
    if (NULL == pstC->stBe.pfOpen)
      return BF_AUDIO_E_MIC_BUSY;
    iRc = pstC->stBe.pfOpen(pstC->stBe.pvCtx, pcPrefMic, cap__on_be_pcm, pstC, pstSt);
    if (DM_OK != iRc)
      return iRc;
    pstC->bDevOpen = DM_TRUE;
    bf_str_copy(pstC->acOpenMic, sizeof(pstC->acOpenMic), pcPrefMic);
  }
  else
    *pstSt = pstC->stDevStatus;
  if (DM_FALSE == pstC->bDevRun)
  {
    uint64 u64T0 = BF_CAP_NOW_MS();
    iRc = pstC->stBe.pfStart ? pstC->stBe.pfStart(pstC->stBe.pvCtx) : DM_OK;
    if (DM_OK != iRc)
    {
      cap__hw_close(pstC);
      return iRc;
    }
    pstC->bDevRun = DM_TRUE;
    if ((BF_CAP_NOW_MS() - u64T0) >= (uint64)pstC->u32SlowStartMs)
      pstC->bSlowDev = DM_TRUE;
  }
  return DM_OK;
}

static void cap__worker_cmd(dm_io bf_svc_audio_cap_t *pstC, dm_in bf_cap_cmd_et eCmd,
                            dm_in uint64 u64Sid)
{
  if (BF_CAP_CMD_START_HW == eCmd)
  {
    char acPref[BF_AUDIO_DEV_NAME_CAP];
    bf_audio_dev_status_st stSt = {{0}, {0}};
    bf_str_copy(acPref, sizeof(acPref), pstC->acPrefMic);
    dm_mutex_unlock(&pstC->stMu);
    int iRc = cap__hw_start(pstC, acPref, &stSt);
    dm_mutex_lock(&pstC->stMu);
    if (DM_OK == iRc)
    {
      pstC->stDevStatus = stSt;
      pstC->bRec = DM_TRUE;
      pstC->bExtPcm = DM_FALSE;
      pstC->u64StandbyDlMs = 0u;
    }
    pstC->iCmdRc = iRc;
    return;
  }
  if ((BF_CAP_CMD_STOP == eCmd) && (pstC->u64Sid == u64Sid))
    cap__queue_done(pstC, u64Sid, DM_FALSE);
  else if ((BF_CAP_CMD_CLOSE_STANDBY == eCmd) || (BF_CAP_CMD_EXIT == eCmd) ||
           ((BF_CAP_CMD_CANCEL == eCmd) && ((0u == u64Sid) || (pstC->u64Sid == u64Sid))))
  {
    pstC->bRec = pstC->bExtPcm = DM_FALSE;
    pstC->uRingCnt = 0u;
    pstC->u8Level = 0u;
  }
  dm_mutex_unlock(&pstC->stMu);
  if ((BF_CAP_CMD_CLOSE_STANDBY == eCmd) || (BF_CAP_CMD_EXIT == eCmd))
    cap__hw_close(pstC);
  else if (DM_TRUE == pstC->bDevOpen)
  {
    if ((DM_FALSE == pstC->bSlowDev) && (DM_TRUE == pstC->bDevRun) && (NULL != pstC->stBe.pfStop))
    {
      (void)pstC->stBe.pfStop(pstC->stBe.pvCtx);
      pstC->bDevRun = DM_FALSE;
    }
    pstC->u64StandbyDlMs = BF_CAP_NOW_MS() + (uint64)(pstC->bSlowDev ? pstC->u32StandbySlowMs
                                                                     : pstC->u32StandbyFastMs);
  }
  dm_mutex_lock(&pstC->stMu);
  pstC->iCmdRc = DM_OK;
}

static void cap__worker_entry(void *pvArg)
{
  bf_svc_audio_cap_t *pstC = (bf_svc_audio_cap_t *)pvArg;
  dm_mutex_lock(&pstC->stMu);
  for (;;)
  {
    if (DM_FALSE == pstC->bCmdPend)
    {
      uint64 u64Now = BF_CAP_NOW_MS();
      if ((DM_FALSE == pstC->bRec) && (pstC->u64StandbyDlMs > 0u) &&
          (u64Now >= pstC->u64StandbyDlMs))
      {
        dm_mutex_unlock(&pstC->stMu);
        cap__hw_close(pstC);
        dm_mutex_lock(&pstC->stMu);
      }
      else if ((DM_FALSE == pstC->bRec) && (pstC->u64StandbyDlMs > 0u))
        (void)dm_cond_timedwait(&pstC->stCond, &pstC->stMu,
                                (pstC->u64StandbyDlMs - u64Now) * 1000000ULL);
      else
        dm_cond_wait(&pstC->stCond, &pstC->stMu);
      continue;
    }
    bf_cap_cmd_et eCmd = pstC->eCmd;
    pstC->bCmdPend = DM_FALSE;
    cap__worker_cmd(pstC, eCmd, pstC->u64CmdSid);
    pstC->bCmdDone = DM_TRUE;
    dm_cond_signal(&pstC->stDoneCond);
    if (BF_CAP_CMD_EXIT == eCmd)
      break;
  }
  dm_mutex_unlock(&pstC->stMu);
}

static int cap__cmd_sync(dm_io bf_svc_audio_cap_t *pstC, dm_in bf_cap_cmd_et eCmd,
                         dm_in uint64 u64Sid)
{
  if (NULL == pstC)
    return DM_INVALID;
  dm_mutex_lock(&pstC->stMu);
  pstC->eCmd = eCmd;
  pstC->u64CmdSid = u64Sid;
  pstC->bCmdPend = DM_TRUE;
  pstC->bCmdDone = DM_FALSE;
  pstC->iCmdRc = DM_OK;
  dm_cond_signal(&pstC->stCond);
  while (DM_FALSE == pstC->bCmdDone)
    dm_cond_wait(&pstC->stDoneCond, &pstC->stMu);
  int iRc = pstC->iCmdRc;
  dm_mutex_unlock(&pstC->stMu);
  return iRc;
}

int bf_svc_audio_cap_create(dm_in const bf_audio_cap_opt_st *pstOpt,
                            dm_out bf_svc_audio_cap_t **ppstOut)
{
  if (NULL == ppstOut)
    return DM_INVALID;
  *ppstOut = NULL;
  bf_svc_audio_cap_t *pstC =
      (bf_svc_audio_cap_t *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
    return DM_ALLOC;
  pstC->stBe =
      (pstOpt && pstOpt->pstBackend) ? *pstOpt->pstBackend : *bf_svc_audio_ma_backend_get();
  pstC->u32WarnSec = BF_OPT_OR(pstOpt, u32WarnSec, BF_AUDIO_WARN_SEC_DEFAULT);
  pstC->u32MaxSec = BF_OPT_OR(pstOpt, u32MaxSec, BF_AUDIO_MAX_SEC_DEFAULT);
  pstC->u32StandbyFastMs = BF_OPT_OR(pstOpt, u32StandbyFastMs, BF_AUDIO_STANDBY_FAST_MS);
  pstC->u32StandbySlowMs = BF_OPT_OR(pstOpt, u32StandbySlowMs, BF_AUDIO_STANDBY_SLOW_MS);
  pstC->u32SlowStartMs = BF_OPT_OR(pstOpt, u32SlowStartThreshMs, BF_AUDIO_SLOW_START_THRESH_MS);
  if (NULL != pstOpt)
  {
    pstC->stEvents = pstOpt->stEvents;
    if (NULL != pstOpt->pcPreferredMic)
      bf_str_copy(pstC->acPrefMic, sizeof(pstC->acPrefMic), pstOpt->pcPreferredMic);
  }
  bf_svc_audio_vad_init(&pstC->stVad);
  if ((0 != dm_mutex_init(&pstC->stMu)) || (0 != dm_cond_init(&pstC->stCond)) ||
      (0 != dm_cond_init(&pstC->stDoneCond)))
    return dm_free_tag(pstC), DM_IO;
  pstC->pstAsync = (dm_async_st *)dm_calloc_tag(1u, sizeof(dm_async_st), DM_MEM_TAG_SCENARIO);
  int iRc = pstC->pstAsync ? dm_async_init(dm_default_loop(), pstC->pstAsync, cap__on_async_ev)
                           : DM_ALLOC;
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC->pstAsync);
    pstC->pstAsync = NULL;
    return bf_svc_audio_cap_destroy(pstC), iRc;
  }
  pstC->pstAsync->data = pstC;
  if (0 != dm_thread_create(&pstC->stThread, cap__worker_entry, pstC))
    return bf_svc_audio_cap_destroy(pstC), DM_IO;
  pstC->bThrRun = DM_TRUE;
  *ppstOut = pstC;
  return DM_OK;
}

void bf_svc_audio_cap_destroy(dm_io bf_svc_audio_cap_t *pstC)
{
  if (NULL == pstC)
    return;
  if (DM_TRUE == pstC->bThrRun)
  {
    (void)cap__cmd_sync(pstC, BF_CAP_CMD_EXIT, 0u);
    (void)dm_thread_join(&pstC->stThread);
    pstC->bThrRun = DM_FALSE;
  }
  if ((NULL != pstC->pstAsync) && (!dm_is_closing((dm_handle_st *)pstC->pstAsync)))
  {
    pstC->pstAsync->data = NULL;
    dm_close((dm_handle_st *)pstC->pstAsync, cap__on_async_close);
  }
  bf_pcm_buf_free(pstC->pstPendBuf);
  dm_free_tag(pstC->pi16Ring);
  dm_cond_destroy(&pstC->stDoneCond);
  dm_cond_destroy(&pstC->stCond);
  dm_mutex_destroy(&pstC->stMu);
  dm_free_tag(pstC);
}

int bf_svc_audio_cap_set_preferred_mic(dm_io bf_svc_audio_cap_t *pstC, dm_in const char *pcMic)
{
  if (NULL == pstC)
    return DM_INVALID;
  dm_mutex_lock(&pstC->stMu);
  bf_str_copy(pstC->acPrefMic, sizeof(pstC->acPrefMic), (NULL != pcMic) ? pcMic : "");
  dm_mutex_unlock(&pstC->stMu);
  return DM_OK;
}

int bf_svc_audio_cap_start(dm_io bf_svc_audio_cap_t *pstC, dm_in uint64 u64Sid, dm_in bool_t bExt)
{
  if ((NULL == pstC) || (0u == u64Sid))
    return DM_INVALID;
  dm_mutex_lock(&pstC->stMu);
  if (DM_TRUE == pstC->bRec)
  {
    dm_mutex_unlock(&pstC->stMu);
    return DM_BUSY;
  }
  pstC->u64Sid = u64Sid;
  pstC->u64TotalCap = pstC->uRingCnt = pstC->uVadRem = 0u;
  pstC->u8Level = 0u;
  pstC->bWarnSent = DM_FALSE;
  bf_svc_audio_vad_reset(&pstC->stVad);
  if (DM_TRUE == bExt)
  {
    pstC->bRec = pstC->bExtPcm = DM_TRUE;
    bf_str_copy(pstC->stDevStatus.acEffectiveDevice, sizeof(pstC->stDevStatus.acEffectiveDevice),
                "remote_pcm");
    pstC->stDevStatus.acFallbackFrom[0] = '\0';
    dm_mutex_unlock(&pstC->stMu);
    return DM_OK;
  }
  dm_mutex_unlock(&pstC->stMu);
  return cap__cmd_sync(pstC, BF_CAP_CMD_START_HW, u64Sid);
}

int bf_svc_audio_cap_feed_external_pcm(dm_io bf_svc_audio_cap_t *pstC, dm_in uint64 u64Sid,
                                       dm_in const int16 *pi16Samples, dm_in size_t uCnt)
{
  int iRc = DM_INVALID;
  if ((NULL == pstC) || (NULL == pi16Samples) || (0u == uCnt))
    return DM_INVALID;
  dm_mutex_lock(&pstC->stMu);
  if ((DM_TRUE == pstC->bRec) && (DM_TRUE == pstC->bExtPcm) && (pstC->u64Sid == u64Sid))
  {
    cap__ingest_locked(pstC, pi16Samples, uCnt);
    iRc = DM_OK;
  }
  dm_mutex_unlock(&pstC->stMu);
  return iRc;
}

int bf_svc_audio_cap_stop_async(dm_io bf_svc_audio_cap_t *pstC, dm_in uint64 u64Sid,
                                dm_in bf_audio_done_cb pfDone, dm_io void *pvUser)
{
  if ((NULL == pstC) || (NULL == pfDone))
    return DM_INVALID;
  dm_mutex_lock(&pstC->stMu);
  pstC->pfStopDone = pfDone;
  pstC->pvStopUser = pvUser;
  dm_mutex_unlock(&pstC->stMu);
  return cap__cmd_sync(pstC, BF_CAP_CMD_STOP, u64Sid);
}

int bf_svc_audio_cap_cancel(dm_io bf_svc_audio_cap_t *pstC, dm_in uint64 u64Sid)
{
  return cap__cmd_sync(pstC, BF_CAP_CMD_CANCEL, u64Sid);
}
int bf_svc_audio_cap_close_standby(dm_io bf_svc_audio_cap_t *pstC)
{
  return cap__cmd_sync(pstC, BF_CAP_CMD_CLOSE_STANDBY, 0u);
}

int bf_svc_audio_cap_drain_opt(dm_io bf_svc_audio_cap_t *pstC,
                               dm_in const bf_audio_drain_opt_st *pstOpt,
                               dm_out bf_pcm_buf_st **ppstOut)
{
  bf_pcm_buf_st *pstBuf = NULL;
  if ((NULL == pstC) || (NULL == pstOpt) || (NULL == ppstOut))
    return DM_INVALID;
  *ppstOut = NULL;
  dm_mutex_lock(&pstC->stMu);
  if ((DM_FALSE == pstC->bRec) || (pstC->u64Sid != pstOpt->u64SessionID) ||
      (pstC->uRingCnt < pstOpt->uMinSamples) || (0u == pstC->uRingCnt))
  {
    dm_mutex_unlock(&pstC->stMu);
    return DM_NOT_FOUND;
  }
  size_t uTake = ((pstOpt->uMaxSamples > 0u) && (pstC->uRingCnt > pstOpt->uMaxSamples))
                     ? pstOpt->uMaxSamples
                     : pstC->uRingCnt;
  pstBuf = cap__alloc_pcm(pstOpt->u64SessionID, pstC->pi16Ring, uTake);
  if ((NULL != pstBuf) && (DM_FALSE == pstOpt->bPeekOnly))
  {
    size_t uKeep = (pstOpt->uKeepTailSamples < uTake) ? pstOpt->uKeepTailSamples : 0u;
    size_t uRem = pstC->uRingCnt - (uTake - uKeep);
    if ((uTake > uKeep) && (uRem > 0u))
      memmove(pstC->pi16Ring, pstC->pi16Ring + (uTake - uKeep), uRem * sizeof(int16));
    pstC->uRingCnt = uRem;
  }
  dm_mutex_unlock(&pstC->stMu);
  *ppstOut = pstBuf;
  return (NULL != pstBuf) ? DM_OK : DM_ALLOC;
}

int bf_svc_audio_cap_trim_leading_pcm(dm_io bf_svc_audio_cap_t *pstC, dm_in uint64 u64Sid,
                                      dm_in size_t uKeepTailSamples)
{
  if (NULL == pstC)
    return DM_INVALID;
  dm_mutex_lock(&pstC->stMu);
  if ((DM_TRUE == pstC->bRec) && (pstC->u64Sid == u64Sid) && (pstC->uRingCnt > uKeepTailSamples))
  {
    if (uKeepTailSamples > 0u)
      memmove(pstC->pi16Ring, pstC->pi16Ring + (pstC->uRingCnt - uKeepTailSamples),
              uKeepTailSamples * sizeof(int16));
    pstC->uRingCnt = uKeepTailSamples;
  }
  dm_mutex_unlock(&pstC->stMu);
  return DM_OK;
}

void bf_svc_audio_cap_snap_get(dm_in bf_svc_audio_cap_t *pstC,
                               dm_out bf_audio_vad_snap_st *pstVadOpt,
                               dm_out bf_audio_dev_status_st *pstDevOpt)
{
  if (NULL == pstC)
    return;
  dm_mutex_lock((dm_mutex_t *)&pstC->stMu);
  if (NULL != pstVadOpt)
  {
    *pstVadOpt = (bf_audio_vad_snap_st){pstC->u8Level, pstC->stVad.bSpeechActive,
                                        pstC->stVad.bUtterSpeechSeen, pstC->stVad.fNoiseFloorDb};
  }
  if (NULL != pstDevOpt)
    *pstDevOpt = pstC->stDevStatus;
  dm_mutex_unlock((dm_mutex_t *)&pstC->stMu);
}
