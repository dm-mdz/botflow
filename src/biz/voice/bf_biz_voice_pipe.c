/**
 ******************************************************************************
 * @file    bf_biz_voice_pipe.c
 * @brief   BF-867 L2 语音状态机与流式分段管线实现（对齐 Yiwei_C @ ac9c850 与
 *          BF-897 FE 停顿阈值：0 空闲定时器、33ms 按需节拍、代次栅栏、0.60s 预卷、
 *          22s 强制切段+0.35s 重叠、1.19s 仅说话期预览、120s 静音停麦、5s remote_pcm 断流）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.voice.pipe"

#include "biz/voice/bf_biz_voice_pipe.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/mem.h>
#include <string.h>

#define BF_VP_NOW_MS() (dm_hrtime() / 1000000ULL)
#define BF_VP_OPT(o, f, d) (((NULL != (o)) && ((o)->f > 0u)) ? (o)->f : (d))

extern int bf_voice__asr_transcribe_pcm_ex(dm_in const bf_voice_asr_pcm_req_st *pstReq,
                                           dm_in bool_t bBypassSilenceGate,
                                           dm_in bf_voice_asr_transcribe_cb pfDone,
                                           dm_io void *pvUser);

typedef struct bf_vp_def_asr
{
  uint64 u64Sid;
  bf_voice_pipe_asr_done_cb pfDone;
  void *pvUser;
} bf_vp_def_asr_st;

typedef struct bf_vp_tag
{
  bf_voice_pipe_t *pstPipe;
  uint8 u8Kind; /* 0=preview, 1=seg, 2=final */
} bf_vp_tag_st;

struct bf_voice_pipe
{
  bf_svc_audio_cap_t *pstCap;
  dm_timer_st *pstTickTimer;
  uint32 u32TickMs, u32SilenceStopMs, u32RemoteStallMs;
  uint32 u32PauseShortMsOpt, u32PauseLongMsOpt, u32MaxSegTicks, u32PreviewLim, u32SegLongTicks;
  bf_voice_pipe_asr_fn pfAsrExec;
  void *pvAsrCtx;
  bf_voice_ev_cb pfOnEv;
  void *pvEvUser;

  bf_voice_state_et eState;
  bf_voice_mode_et eMode;
  uint64 u64CurSid, u64StartMs, u64LastSpeechMs, u64LastRemoteRxMs;
  int64 i64ConvID;
  uint32 u32SegSeq, u32QuietTicks, u32SegTicks, u32PreviewTicks, u32QuietEmitStreak, u32LastSeq;
  uint8 u8LastLevel, u8LastListOrd;
  bool_t bHasRemoteSeq, bSpeechActive, bSegSpoken, bUtterSpoken;
  bool_t bPartialBusy, bPendPauseCut, bPendMaxCut, bCommittedAny, bInList;
  bf_audio_dev_status_st stDevStatus;
};

static void vp__on_timer_close(dm_io dm_handle_st *pstH)
{
  dm_free_tag(pstH);
}
static void vp__stop_tick(dm_io bf_voice_pipe_t *pstP)
{
  if ((NULL != pstP->pstTickTimer) && (!dm_is_closing((dm_handle_st *)pstP->pstTickTimer)))
    (void)dm_timer_stop(pstP->pstTickTimer);
  pstP->bPartialBusy = pstP->bPendPauseCut = pstP->bPendMaxCut = DM_FALSE;
}

static void vp__emit_raw(dm_io bf_voice_pipe_t *pstP, dm_io bf_voice_ev_st *pstEv)
{
  bool_t bPureTick =
      ((BF_VST_REC == pstEv->eState) && (0 == pstEv->i32WarnCode) && (0 == pstEv->i32ErrCode) &&
       (NULL == pstEv->pcPreviewText) && (NULL == pstEv->pcFinalText))
          ? DM_TRUE
          : DM_FALSE;
  if ((NULL == pstP) || (NULL == pstP->pfOnEv))
    return;
  if ((DM_TRUE == bPureTick) && (0u == pstP->u8LastLevel) && (DM_FALSE == pstP->bSpeechActive))
  {
    if (++pstP->u32QuietEmitStreak > 3u)
      return;
  }
  else
    pstP->u32QuietEmitStreak = 0u;

  pstEv->i64ConvID = pstP->i64ConvID;
  pstEv->u8Level0_100 = pstP->u8LastLevel;
  pstEv->bSpeechActive = pstP->bSpeechActive;
  pstEv->u32ElapsedMs = (pstP->u64StartMs > 0u) ? (uint32)(BF_VP_NOW_MS() - pstP->u64StartMs) : 0u;
  if ((NULL != pstEv->pcFinalText) && ('\0' != pstEv->pcFinalText[0]))
    pstEv->u32SegSeq = ++pstP->u32SegSeq;
  pstEv->pcEffectiveDevice = pstP->stDevStatus.acEffectiveDevice;
  pstEv->pcDeviceFallbackFrom =
      ('\0' != pstP->stDevStatus.acFallbackFrom[0]) ? pstP->stDevStatus.acFallbackFrom : NULL;
  pstP->pfOnEv(pstEv, pstP->pvEvUser);
}

static void vp__emit_state(dm_io bf_voice_pipe_t *pstP, dm_in uint64 u64Sid,
                           dm_in bf_voice_state_et eState, dm_in int32 i32Warn, dm_in int32 i32Err,
                           dm_in const char *pcErrMsg)
{
  bf_voice_ev_st stEv = {.u64SessionID = u64Sid,
                         .eState = eState,
                         .i32WarnCode = i32Warn,
                         .i32ErrCode = i32Err,
                         .pcErrMsg = pcErrMsg};
  vp__emit_raw(pstP, &stEv);
}

static void vp__emit_text(dm_io bf_voice_pipe_t *pstP, dm_in uint64 u64Sid,
                          dm_in bf_voice_state_et eState, dm_in const char *pcRaw,
                          dm_in bool_t bIsFinal, dm_in bool_t bAlsoPreview, dm_in bool_t bHasMeta,
                          dm_in bool_t bFailover, dm_in const char *pcExecDev)
{
  char *pcNorm = NULL;
  const char *pcEmit = pcRaw;
  if (DM_TRUE == bIsFinal)
  {
    bf_voice_asr_cfg_st stCfg;
    if (((DM_OK != bf_voice_asr_cfg_get(&stCfg)) || (DM_TRUE == stCfg.bFormatBullets)) &&
        (NULL != (pcNorm = (char *)dm_malloc_tag(BF_VOICE_TEXT_CAP, DM_MEM_TAG_SCENARIO))))
    {
      (void)bf_voice_format_list_newlines(pcRaw, &pstP->bInList, &pstP->u8LastListOrd, pcNorm,
                                          BF_VOICE_TEXT_CAP);
      pcEmit = pcNorm;
    }
    pstP->bCommittedAny = DM_TRUE;
  }
  bf_voice_ev_st stEv = {.u64SessionID = u64Sid,
                         .eState = eState,
                         .pcPreviewText =
                             ((DM_FALSE == bIsFinal) || (DM_TRUE == bAlsoPreview)) ? pcEmit : NULL,
                         .pcFinalText = (DM_TRUE == bIsFinal) ? pcEmit : NULL,
                         .bHasFailoverMeta = bHasMeta,
                         .bFailoverUsed = bFailover,
                         .pcExecutedOnDeviceID = pcExecDev};
  vp__emit_raw(pstP, &stEv);
  dm_free_tag(pcNorm);
}

static void vp__on_def_asr_cb(dm_in int iRc, dm_in const bf_voice_asr_transcribe_res_st *pstRes,
                              dm_io void *pvUser)
{
  bf_vp_def_asr_st *pstC = (bf_vp_def_asr_st *)pvUser;
  const char *pcTxt = ((DM_OK == iRc) && (NULL != pstRes) && (DM_TRUE == pstRes->bOk) &&
                       (DM_FALSE == pstRes->bSkippedSilence))
                          ? pstRes->acRawText
                          : NULL;
  if (NULL != pstC->pfDone)
    pstC->pfDone(pstC->u64Sid, iRc, pcTxt, DM_FALSE, DM_FALSE, NULL, pstC->pvUser);
  dm_free_tag(pstC);
}

static int vp__def_asr_exec_ex(dm_in uint64 u64Sid, dm_in const int16 *pi16Samples,
                               dm_in size_t uCnt, dm_in bool_t bBypassSilenceGate,
                               dm_in bf_voice_pipe_asr_done_cb pfDone, dm_io void *pvUser)
{
  bf_vp_def_asr_st *pstC =
      (bf_vp_def_asr_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
    return DM_ALLOC;
  *pstC = (bf_vp_def_asr_st){u64Sid, pfDone, pvUser};
  bf_voice_asr_pcm_req_st stReq = {pi16Samples, uCnt,    BF_AUDIO_SAMPLE_RATE, NULL, NULL, NULL,
                                   DM_TRUE,     DM_FALSE};
  int iRc = bf_voice__asr_transcribe_pcm_ex(&stReq, bBypassSilenceGate, vp__on_def_asr_cb, pstC);
  if (DM_OK != iRc)
    dm_free_tag(pstC);
  return iRc;
}

static int vp__def_asr_exec(dm_in uint64 u64Sid, dm_in const int16 *pi16Samples, dm_in size_t uCnt,
                            dm_in bool_t bPreview, dm_in bf_voice_pipe_asr_done_cb pfDone,
                            dm_io void *pvUser, dm_io void *pvExecCtx)
{
  (void)bPreview;
  (void)pvExecCtx;
  return vp__def_asr_exec_ex(u64Sid, pi16Samples, uCnt, DM_FALSE, pfDone, pvUser);
}

static void vp__commit_seg(dm_io bf_voice_pipe_t *pstP, dm_in bool_t bMaxCut);

static void vp__on_asr_done(dm_in uint64 u64Sid, dm_in int iRc, dm_in const char *pcText,
                            dm_in bool_t bHasMeta, dm_in bool_t bFailover,
                            dm_in const char *pcExecDev, dm_io void *pvUser)
{
  bf_vp_tag_st *pstTag = (bf_vp_tag_st *)pvUser;
  bf_voice_pipe_t *pstP = (NULL != pstTag) ? pstTag->pstPipe : NULL;
  uint8 u8Kind = (NULL != pstTag) ? pstTag->u8Kind : 0u;
  bool_t bHasTxt = ((DM_OK == iRc) && (NULL != pcText) && ('\0' != pcText[0])) ? DM_TRUE : DM_FALSE;
  dm_free_tag(pstTag);
  if ((NULL == pstP) || (u64Sid != pstP->u64CurSid))
    return;

  if (2u == u8Kind)
  {
    if (BF_VST_ASR != pstP->eState)
      return;
    pstP->eState = BF_VST_IDLE;
    if (DM_TRUE == bHasTxt)
    {
      vp__emit_text(pstP, u64Sid, BF_VST_IDLE, pcText, DM_TRUE, DM_TRUE, bHasMeta, bFailover,
                    pcExecDev);
      return;
    }
    int32 i32Err = (DM_TRUE == pstP->bCommittedAny)
                       ? 0
                       : ((DM_OK != iRc) ? (int32)iRc : (int32)BF_VOICE_PIPE_E_EMPTY);
    vp__emit_state(pstP, u64Sid, (0 != i32Err) ? BF_VST_ERROR : BF_VST_IDLE, 0, i32Err,
                   (0 != i32Err) ? "voice asr empty or failed" : NULL);
    return;
  }

  pstP->bPartialBusy = DM_FALSE;
  if (BF_VST_REC != pstP->eState)
    return;
  if (DM_TRUE == bHasTxt)
    vp__emit_text(pstP, u64Sid, BF_VST_REC, pcText, (1u == u8Kind) ? DM_TRUE : DM_FALSE, DM_FALSE,
                  bHasMeta, bFailover, pcExecDev);
  if ((BF_VST_REC == pstP->eState) && (u64Sid == pstP->u64CurSid) &&
      (DM_TRUE == pstP->bSegSpoken) &&
      ((DM_TRUE == pstP->bPendPauseCut) || (DM_TRUE == pstP->bPendMaxCut)))
  {
    bool_t bMax = pstP->bPendMaxCut;
    pstP->bPendPauseCut = pstP->bPendMaxCut = DM_FALSE;
    vp__commit_seg(pstP, bMax);
  }
}

static int vp__submit_asr(dm_io bf_voice_pipe_t *pstP, dm_io bf_pcm_buf_st *pstBuf,
                          dm_in uint8 u8Kind)
{
  bf_vp_tag_st *pstTag = (bf_vp_tag_st *)dm_calloc_tag(1u, sizeof(*pstTag), DM_MEM_TAG_SCENARIO);
  if (NULL == pstTag)
    return bf_pcm_buf_free(pstBuf), DM_ALLOC;
  *pstTag = (bf_vp_tag_st){pstP, u8Kind};
  if (2u != u8Kind)
    pstP->bPartialBusy = DM_TRUE;
  int iRc = DM_OK;
  if ((vp__def_asr_exec == pstP->pfAsrExec) && (2u == u8Kind))
    iRc = vp__def_asr_exec_ex(pstP->u64CurSid, pstBuf->pi16Samples, pstBuf->uSampleCount,
                              pstP->bUtterSpoken, vp__on_asr_done, pstTag);
  else
    iRc = pstP->pfAsrExec(pstP->u64CurSid, pstBuf->pi16Samples, pstBuf->uSampleCount,
                          (0u == u8Kind) ? DM_TRUE : DM_FALSE, vp__on_asr_done, pstTag,
                          pstP->pvAsrCtx);
  bf_pcm_buf_free(pstBuf);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstTag);
    if (2u != u8Kind)
      pstP->bPartialBusy = DM_FALSE;
  }
  return iRc;
}

static void vp__commit_seg(dm_io bf_voice_pipe_t *pstP, dm_in bool_t bMaxCut)
{
  bf_audio_drain_opt_st stOpt = {
      pstP->u64CurSid, BF_VOICE_PIPE_MIN_SEG_SAMPLES, BF_VOICE_PIPE_MAX_SEG_SAMPLES,
      bMaxCut ? BF_VOICE_PIPE_OVERLAP_SAMPLES : BF_VOICE_PIPE_TAIL_SAMPLES, DM_FALSE};
  bf_pcm_buf_st *pstSnap = NULL;
  if ((BF_VST_REC != pstP->eState) || (DM_FALSE == pstP->bSegSpoken) ||
      (DM_OK != bf_svc_audio_cap_drain_opt(pstP->pstCap, &stOpt, &pstSnap)))
    return;
  pstP->bSegSpoken = pstP->bPendPauseCut = pstP->bPendMaxCut = DM_FALSE;
  pstP->u32QuietTicks = pstP->u32SegTicks = pstP->u32PreviewTicks = 0u;
  (void)vp__submit_asr(pstP, pstSnap, 1u);
}

static uint32 vp__quiet_thresh_ticks(dm_in const bf_voice_pipe_t *pstP)
{
  uint32 u32S = pstP->u32PauseShortMsOpt, u32L = pstP->u32PauseLongMsOpt;
  bf_voice_asr_cfg_st stCfg;
  if (((0u == u32S) || (0u == u32L)) && (DM_OK == bf_voice_asr_cfg_get(&stCfg)))
  {
    u32S = (0u == u32S) ? stCfg.u32PauseShortMs : u32S;
    u32L = (0u == u32L) ? stCfg.u32PauseLongMs : u32L;
  }
  u32S = (u32S > 0u) ? u32S : BF_VOICE_PAUSE_SHORT_DEFAULT_MS;
  u32L = (u32L > 0u) ? u32L : BF_VOICE_PAUSE_LONG_DEFAULT_MS;
  uint32 u32Ms = (pstP->u32SegTicks >= pstP->u32SegLongTicks) ? u32L : u32S;
  uint32 u32Ticks = (u32Ms + (pstP->u32TickMs / 2u)) / pstP->u32TickMs;
  return (u32Ticks > 0u) ? u32Ticks : 1u;
}

static void vp__tick_segment(dm_io bf_voice_pipe_t *pstP, dm_in bool_t bSpeech)
{
  if (DM_TRUE == bSpeech)
  {
    pstP->bSegSpoken = pstP->bUtterSpoken = DM_TRUE;
    pstP->u32QuietTicks = 0u;
    pstP->bPendPauseCut = DM_FALSE;
  }
  else if (DM_TRUE == pstP->bSegSpoken)
    pstP->u32QuietTicks++;
  if (DM_FALSE == pstP->bSegSpoken)
  {
    pstP->u32SegTicks = pstP->u32QuietTicks = pstP->u32PreviewTicks = 0u;
    (void)bf_svc_audio_cap_trim_leading_pcm(pstP->pstCap, pstP->u64CurSid,
                                            BF_VOICE_PIPE_PREROLL_SAMPLES);
    return;
  }
  pstP->u32SegTicks++;
  bool_t bPause = (pstP->u32QuietTicks >= vp__quiet_thresh_ticks(pstP)) ? DM_TRUE : DM_FALSE;
  bool_t bMax = (pstP->u32SegTicks >= pstP->u32MaxSegTicks) ? DM_TRUE : DM_FALSE;
  if (DM_TRUE == pstP->bPartialBusy)
  {
    pstP->bPendPauseCut = (DM_TRUE == bPause) ? DM_TRUE : pstP->bPendPauseCut;
    pstP->bPendMaxCut = (DM_TRUE == bMax) ? DM_TRUE : pstP->bPendMaxCut;
    return;
  }
  if ((DM_TRUE == bPause) || (DM_TRUE == bMax) || (DM_TRUE == pstP->bPendPauseCut) ||
      (DM_TRUE == pstP->bPendMaxCut))
  {
    bool_t bDoMax = ((DM_TRUE == bMax) || (DM_TRUE == pstP->bPendMaxCut)) ? DM_TRUE : DM_FALSE;
    pstP->bPendPauseCut = pstP->bPendMaxCut = DM_FALSE;
    vp__commit_seg(pstP, bDoMax);
    return;
  }
  if ((0u == pstP->u32QuietTicks) && (++pstP->u32PreviewTicks >= pstP->u32PreviewLim))
  {
    bf_audio_drain_opt_st stPeek = {pstP->u64CurSid, BF_VOICE_PIPE_MIN_SEG_SAMPLES,
                                    BF_VOICE_PIPE_MAX_SEG_SAMPLES, 0u, DM_TRUE};
    bf_pcm_buf_st *pstSnap = NULL;
    pstP->u32PreviewTicks = 0u;
    if (DM_OK == bf_svc_audio_cap_drain_opt(pstP->pstCap, &stPeek, &pstSnap))
      (void)vp__submit_asr(pstP, pstSnap, 0u);
  }
}

static void vp__on_tick(dm_io dm_timer_st *pstT)
{
  bf_voice_pipe_t *pstP = (bf_voice_pipe_t *)pstT->data;
  bf_audio_vad_snap_st stVad = {0};
  uint64 u64Now = BF_VP_NOW_MS();
  if ((NULL == pstP) || (BF_VST_REC != pstP->eState))
  {
    if (NULL != pstP)
      vp__stop_tick(pstP);
    return;
  }
  bf_svc_audio_cap_snap_get(pstP->pstCap, &stVad, &pstP->stDevStatus);
  pstP->u8LastLevel = stVad.u8Level0_100;
  pstP->bSpeechActive = stVad.bSpeechActive;
  if (DM_TRUE == stVad.bSpeechActive)
  {
    pstP->u64LastSpeechMs = u64Now;
    pstP->bUtterSpoken = DM_TRUE;
  }
  vp__emit_state(pstP, pstP->u64CurSid, BF_VST_REC, 0, 0, NULL);
  if (((BF_VOICE_MODE_REMOTE_PCM == pstP->eMode) && (pstP->u32RemoteStallMs > 0u) &&
       ((u64Now - pstP->u64LastRemoteRxMs) >= (uint64)pstP->u32RemoteStallMs)) ||
      ((pstP->u32SilenceStopMs > 0u) &&
       ((u64Now - pstP->u64LastSpeechMs) >= pstP->u32SilenceStopMs)))
  {
    (void)bf_voice_pipe_stop(pstP, pstP->u64CurSid);
    return;
  }
  vp__tick_segment(pstP, stVad.bSpeechActive);
}

static void vp__on_cap_done(dm_in int iErr, dm_io bf_pcm_buf_st *pstBuf, dm_io void *pvUser)
{
  bf_voice_pipe_t *pstP = (bf_voice_pipe_t *)pvUser;
  if ((NULL == pstP) || ((NULL != pstBuf) && (pstBuf->u64SessionID != pstP->u64CurSid)) ||
      ((BF_VST_REC != pstP->eState) && (BF_VST_ASR != pstP->eState)))
  {
    bf_pcm_buf_free(pstBuf);
    return;
  }
  vp__stop_tick(pstP);
  if ((DM_OK != iErr) || (NULL == pstBuf) ||
      ((DM_FALSE == pstP->bCommittedAny) &&
       (pstBuf->uSampleCount < BF_VOICE_PIPE_MIN_UTTER_SAMPLES)))
  {
    int32 i32Code = (DM_OK != iErr) ? iErr : ((NULL == pstBuf) ? DM_IO : BF_VOICE_PIPE_E_EMPTY);
    bf_pcm_buf_free(pstBuf);
    pstP->eState = BF_VST_IDLE;
    vp__emit_state(pstP, pstP->u64CurSid, BF_VST_ERROR, 0, i32Code,
                   (BF_VOICE_PIPE_E_EMPTY == i32Code) ? "empty audio (<300ms)"
                                                      : "audio capture failed");
    return;
  }
  if ((0u == pstBuf->uSampleCount) && (DM_TRUE == pstP->bCommittedAny))
  {
    bf_pcm_buf_free(pstBuf);
    pstP->eState = BF_VST_IDLE;
    vp__emit_state(pstP, pstP->u64CurSid, BF_VST_IDLE, 0, 0, NULL);
    return;
  }
  pstP->eState = BF_VST_ASR;
  vp__emit_state(pstP, pstP->u64CurSid, BF_VST_ASR, 0, 0, NULL);
  if (DM_OK != (iErr = vp__submit_asr(pstP, pstBuf, 2u)))
  {
    pstP->eState = BF_VST_IDLE;
    vp__emit_state(pstP, pstP->u64CurSid, BF_VST_ERROR, 0, iErr, "asr submit failed");
  }
}
static void vp__on_cap_warn(dm_in uint64 u64Sid, dm_in int iWarnCode, dm_io void *pvUser)
{
  bf_voice_pipe_t *pstP = (bf_voice_pipe_t *)pvUser;
  if ((NULL != pstP) && (u64Sid == pstP->u64CurSid) && (BF_VST_REC == pstP->eState))
    vp__emit_state(pstP, u64Sid, BF_VST_REC, iWarnCode, 0, NULL);
}

int bf_voice_pipe_create(dm_in const bf_voice_pipe_opt_st *pstOpt, dm_out bf_voice_pipe_t **ppstOut)
{
  bf_audio_cap_opt_st stCapOpt = {0};
  if (NULL == ppstOut)
    return DM_INVALID;
  *ppstOut = NULL;
  bf_voice_pipe_t *pstP = (bf_voice_pipe_t *)dm_calloc_tag(1u, sizeof(*pstP), DM_MEM_TAG_SCENARIO);
  if (NULL == pstP)
    return DM_ALLOC;
  pstP->u32TickMs = BF_VP_OPT(pstOpt, u32TickMs, BF_VOICE_PIPE_TICK_MS);
  pstP->u32SilenceStopMs = BF_VP_OPT(pstOpt, u32SilenceStopMs, BF_VOICE_PIPE_SILENCE_STOP_MS);
  pstP->u32RemoteStallMs = BF_VP_OPT(pstOpt, u32RemoteStallMs, BF_VOICE_PIPE_REMOTE_STALL_MS);
  pstP->u32MaxSegTicks = BF_VP_OPT(pstOpt, u32MaxSegTicksOpt, BF_VOICE_PIPE_MAX_SEG_TICKS);
  pstP->u32PreviewLim = BF_VP_OPT(pstOpt, u32PreviewTicksOpt, BF_VOICE_PIPE_PREVIEW_TICKS);
  pstP->u32SegLongTicks = BF_VP_OPT(pstOpt, u32SegLongTicksOpt, BF_VOICE_PIPE_SEG_LONG_TICKS);
  pstP->pfAsrExec = (pstOpt && pstOpt->pfAsrExec) ? pstOpt->pfAsrExec : vp__def_asr_exec;
  if (NULL != pstOpt)
  {
    pstP->u32PauseShortMsOpt = pstOpt->u32PauseShortMsOpt;
    pstP->u32PauseLongMsOpt = pstOpt->u32PauseLongMsOpt;
    pstP->pvAsrCtx = pstOpt->pvAsrCtx;
    pstP->pfOnEv = pstOpt->pfOnEv;
    pstP->pvEvUser = pstOpt->pvEvUser;
    if (NULL != pstOpt->pstCapOpt)
      stCapOpt = *pstOpt->pstCapOpt;
  }
  stCapOpt.stEvents = (bf_audio_events_st){vp__on_cap_warn, vp__on_cap_done, pstP};
  int iRc = bf_svc_audio_cap_create(&stCapOpt, &pstP->pstCap);
  if (DM_OK != iRc)
    return dm_free_tag(pstP), iRc;
  pstP->pstTickTimer = (dm_timer_st *)dm_calloc_tag(1u, sizeof(dm_timer_st), DM_MEM_TAG_SCENARIO);
  iRc = pstP->pstTickTimer ? dm_timer_init(dm_default_loop(), pstP->pstTickTimer) : DM_ALLOC;
  if (DM_OK != iRc)
  {
    dm_free_tag(pstP->pstTickTimer);
    pstP->pstTickTimer = NULL;
    return bf_voice_pipe_destroy(pstP), iRc;
  }
  pstP->pstTickTimer->data = pstP;
  return (*ppstOut = pstP), DM_OK;
}
void bf_voice_pipe_destroy(dm_io bf_voice_pipe_t *pstP)
{
  if (NULL == pstP)
    return;
  pstP->u64CurSid++;
  vp__stop_tick(pstP);
  if ((NULL != pstP->pstTickTimer) && (!dm_is_closing((dm_handle_st *)pstP->pstTickTimer)))
  {
    pstP->pstTickTimer->data = NULL;
    dm_close((dm_handle_st *)pstP->pstTickTimer, vp__on_timer_close);
  }
  bf_svc_audio_cap_destroy(pstP->pstCap);
  dm_free_tag(pstP);
}

int bf_voice_pipe_start(dm_io bf_voice_pipe_t *pstP, dm_in const bf_voice_start_req_st *pstReq,
                        dm_out bf_voice_start_res_st *pstResOut)
{
  if ((NULL == pstP) || (NULL == pstReq) || (NULL == pstResOut))
    return DM_INVALID;
  memset(pstResOut, 0, sizeof(*pstResOut));
  if (BF_VST_IDLE != pstP->eState)
    return DM_BUSY;
  bf_voice_asr_cfg_st stCfg = {0};
  const char *pcMic =
      ((NULL != pstReq->pcPreferredMicOpt) && ('\0' != pstReq->pcPreferredMicOpt[0]))
          ? pstReq->pcPreferredMicOpt
          : ((DM_OK == bf_voice_asr_cfg_get(&stCfg)) ? stCfg.acPreferredMic : "");
  (void)bf_svc_audio_cap_set_preferred_mic(pstP->pstCap, pcMic);
  pstP->u64CurSid++;
  pstP->i64ConvID = pstReq->i64ConvID;
  pstP->eMode = pstReq->eMode;
  pstP->u32SegSeq = pstP->u32QuietTicks = pstP->u32SegTicks = pstP->u32PreviewTicks =
      pstP->u32QuietEmitStreak = pstP->u32LastSeq = 0u;
  pstP->u8LastLevel = pstP->u8LastListOrd = 0u;
  pstP->bHasRemoteSeq = pstP->bSpeechActive = pstP->bSegSpoken = pstP->bUtterSpoken =
      pstP->bPartialBusy = pstP->bPendPauseCut = pstP->bPendMaxCut = pstP->bCommittedAny =
          pstP->bInList = DM_FALSE;
  pstP->u64StartMs = pstP->u64LastSpeechMs = pstP->u64LastRemoteRxMs = BF_VP_NOW_MS();
  int iRc =
      bf_svc_audio_cap_start(pstP->pstCap, pstP->u64CurSid,
                             (BF_VOICE_MODE_REMOTE_PCM == pstReq->eMode) ? DM_TRUE : DM_FALSE);
  if (DM_OK != iRc)
    return iRc;
  bf_svc_audio_cap_snap_get(pstP->pstCap, NULL, &pstP->stDevStatus);
  pstP->eState = BF_VST_REC;
  pstResOut->u64SessionID = pstP->u64CurSid;
  bf_str_copy(pstResOut->acEffectiveDevice, sizeof(pstResOut->acEffectiveDevice),
              pstP->stDevStatus.acEffectiveDevice);
  bf_str_copy(pstResOut->acDeviceFallbackFrom, sizeof(pstResOut->acDeviceFallbackFrom),
              pstP->stDevStatus.acFallbackFrom);
  (void)dm_timer_start(pstP->pstTickTimer, vp__on_tick, pstP->u32TickMs, pstP->u32TickMs);
  vp__emit_state(pstP, pstP->u64CurSid, BF_VST_REC, 0, 0, NULL);
  return DM_OK;
}

int bf_voice_pipe_stop(dm_io bf_voice_pipe_t *pstP, dm_in uint64 u64Sid)
{
  bf_audio_vad_snap_st stVad = {0};
  if ((NULL == pstP) || ((0u != u64Sid) && (u64Sid != pstP->u64CurSid)))
    return DM_INVALID;
  if (BF_VST_REC != pstP->eState)
    return DM_LINK_ERR_STATE;
  bf_svc_audio_cap_snap_get(pstP->pstCap, &stVad, NULL);
  if ((DM_TRUE == stVad.bSpeechActive) || (DM_TRUE == stVad.bUtterSpeechSeen))
    pstP->bUtterSpoken = DM_TRUE;
  if ((DM_FALSE == pstP->bUtterSpoken) && (DM_FALSE == pstP->bCommittedAny))
  {
    uint64 u64Tgt = pstP->u64CurSid++;
    vp__stop_tick(pstP);
    (void)bf_svc_audio_cap_cancel(pstP->pstCap, u64Tgt);
    pstP->eState = BF_VST_IDLE;
    return vp__emit_state(pstP, u64Tgt, BF_VST_ERROR, 0, BF_VOICE_PIPE_E_EMPTY,
                          "no speech detected"),
           DM_OK;
  }
  vp__stop_tick(pstP);
  pstP->eState = BF_VST_ASR;
  int iRc = bf_svc_audio_cap_stop_async(pstP->pstCap, pstP->u64CurSid, vp__on_cap_done, pstP);
  if (DM_OK != iRc)
  {
    pstP->eState = BF_VST_IDLE;
    vp__emit_state(pstP, pstP->u64CurSid, BF_VST_ERROR, 0, iRc, "audio stop failed");
  }
  return iRc;
}
int bf_voice_pipe_cancel(dm_io bf_voice_pipe_t *pstP, dm_in uint64 u64Sid)
{
  if (NULL == pstP)
    return DM_INVALID;
  if ((0u != u64Sid) && (u64Sid != pstP->u64CurSid))
    return DM_OK;
  uint64 u64Tgt = pstP->u64CurSid++;
  vp__stop_tick(pstP);
  (void)bf_svc_audio_cap_cancel(pstP->pstCap, u64Tgt);
  pstP->eState = BF_VST_IDLE;
  return vp__emit_state(pstP, u64Tgt, BF_VST_IDLE, 0, 0, NULL), DM_OK;
}
int bf_voice_pipe_feed_pcm(dm_io bf_voice_pipe_t *pstP, dm_in uint64 u64Sid, dm_in uint32 u32Seq,
                           dm_in const int16 *pi16Samples, dm_in size_t uCnt)
{
  if ((NULL == pstP) || (NULL == pi16Samples) || (0u == uCnt) ||
      (uCnt > BF_VOICE_PIPE_REMOTE_MAX_SAMPLES) || (BF_VST_REC != pstP->eState) ||
      (BF_VOICE_MODE_REMOTE_PCM != pstP->eMode) || (u64Sid != pstP->u64CurSid))
    return DM_INVALID;
  if ((DM_TRUE == pstP->bHasRemoteSeq) && (u32Seq <= pstP->u32LastSeq))
    return DM_OK;
  pstP->bHasRemoteSeq = DM_TRUE;
  pstP->u32LastSeq = u32Seq;
  pstP->u64LastRemoteRxMs = BF_VP_NOW_MS();
  return bf_svc_audio_cap_feed_external_pcm(pstP->pstCap, u64Sid, pi16Samples, uCnt);
}
int bf_voice_pipe_set_preferred_mic(dm_io bf_voice_pipe_t *pstP, dm_in const char *pcMic)
{
  return (NULL == pstP) ? DM_INVALID : bf_svc_audio_cap_set_preferred_mic(pstP->pstCap, pcMic);
}
int bf_voice_pipe_close_standby(dm_io bf_voice_pipe_t *pstP)
{
  if (NULL == pstP)
    return DM_INVALID;
  if (BF_VST_IDLE != pstP->eState)
    (void)bf_voice_pipe_cancel(pstP, 0u);
  return bf_svc_audio_cap_close_standby(pstP->pstCap);
}
int bf_voice_pipe_list_devices(dm_out bf_audio_dev_info_st *pastOut, dm_in uint32 u32Cap,
                               dm_out uint32 *pu32CountOut)
{
  return bf_svc_audio_ma_list_devices(pastOut, u32Cap, pu32CountOut);
}
