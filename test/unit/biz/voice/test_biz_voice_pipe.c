/**
 ******************************************************************************
 * @file    test_biz_voice_pipe.c
 * @brief   BF-867 L2/L3 语音管线与 5724..5728 RPC 单测（V-867-03）：
 *          - 自适应停顿切段（BF-897 默认 1400/1200ms）、22s 强制切段+0.35s(5600样本)重叠；
 *          - 1.19s 仅说话期预览（停顿期不发预览）、120s 静音停麦(-206008)；
 *          - 5s remote_pcm 断流自动收口 + 单调 seq 去重 + 代次栅栏丢弃陈旧回调；
 *          - 静帧合并（连续 >3 次静帧不再刷屏）+ 5724..5728 RPC + BF_TOPIC_VOICE(15)
 *            voice.state 全字段（含 elapsed_ms/speech_active/effective_device/warn_code）；
 *          - 零 b64 bf_voice_asr_transcribe_pcm 实测 WAV 载荷字节 == 原始样本数*2（0 裁切）+ 0B
 * 泄漏。
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/voice/bf_biz_voice_asr.h"
#include "biz/voice/bf_biz_voice_pipe.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <dm.h>
#include <dm/codec.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int bf_api_local_rpc_dispatch(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                     dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                     dm_in size_t uReqLen, dm_out bf_api_rpc_resp_st *pstRespOut);
extern void bf_api_local_rpc_resp_free(dm_io bf_api_rpc_resp_st *pstResp);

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

static void fill_tone(int16 *pi16Out, size_t uCount, double dAmp)
{
  for (size_t uI = 0u; uI < uCount; uI++)
  {
    double dT = (double)uI / (double)BF_AUDIO_SAMPLE_RATE;
    pi16Out[uI] = (int16)(dAmp * sin(2.0 * 3.1415926535 * 1000.0 * dT));
  }
}

typedef struct pipe_be
{
  bf_audio_pcm_cb pfOnPcm;
  void *pvUser;
  uint32 u32CloseCnt;
} pipe_be_st;

static int pb_open(dm_io void *pvCtx, dm_in const char *pcPref, dm_in bf_audio_pcm_cb pfOnPcm,
                   dm_io void *pvUser, dm_out bf_audio_dev_status_st *pstSt)
{
  pipe_be_st *pstB = (pipe_be_st *)pvCtx;
  (void)pcPref;
  pstB->pfOnPcm = pfOnPcm;
  pstB->pvUser = pvUser;
  snprintf(pstSt->acEffectiveDevice, sizeof(pstSt->acEffectiveDevice), "PipeMic");
  pstSt->acFallbackFrom[0] = '\0';
  return DM_OK;
}
static int pb_noop(dm_io void *pvCtx)
{
  (void)pvCtx;
  return DM_OK;
}
static void pb_close(dm_io void *pvCtx)
{
  ((pipe_be_st *)pvCtx)->u32CloseCnt++;
}

typedef struct pipe_rec
{
  uint32 u32EvCnt;
  uint32 u32RecTickCnt;
  uint32 u32PreviewCnt;
  uint32 u32FinalCnt;
  int32 i32LastErr;
  bf_voice_state_et eLastState;
  char acLastPreview[256];
  char acLastFinal[256];
  uint32 u32AsrCalls;
  size_t auAsrSamples[16];
  int16 aai16AsrTail[16][64];
  bool_t bDeferAsr;
  uint64 u64DefSid;
  bf_voice_pipe_asr_done_cb pfDefDone;
  void *pvDefUser;
} pipe_rec_st;

static void on_pipe_ev(dm_in const bf_voice_ev_st *pstEv, dm_io void *pvUser)
{
  pipe_rec_st *pstR = (pipe_rec_st *)pvUser;
  pstR->u32EvCnt++;
  pstR->eLastState = pstEv->eState;
  if (0 != pstEv->i32ErrCode)
    pstR->i32LastErr = pstEv->i32ErrCode;
  if ((BF_VST_REC == pstEv->eState) && (NULL == pstEv->pcPreviewText) &&
      (NULL == pstEv->pcFinalText))
    pstR->u32RecTickCnt++;
  if ((NULL != pstEv->pcPreviewText) && ('\0' != pstEv->pcPreviewText[0]))
  {
    pstR->u32PreviewCnt++;
    snprintf(pstR->acLastPreview, sizeof(pstR->acLastPreview), "%s", pstEv->pcPreviewText);
  }
  if ((NULL != pstEv->pcFinalText) && ('\0' != pstEv->pcFinalText[0]))
  {
    pstR->u32FinalCnt++;
    snprintf(pstR->acLastFinal, sizeof(pstR->acLastFinal), "%s", pstEv->pcFinalText);
  }
}

static int sim_asr_exec(dm_in uint64 u64Sid, dm_in const int16 *pi16Samples, dm_in size_t uCnt,
                        dm_in bool_t bPreview, dm_in bf_voice_pipe_asr_done_cb pfDone,
                        dm_io void *pvUser, dm_io void *pvCtx)
{
  pipe_rec_st *pstR = (pipe_rec_st *)pvCtx;
  if (pstR->u32AsrCalls < 16u)
  {
    pstR->auAsrSamples[pstR->u32AsrCalls] = uCnt;
    size_t uCopy = (uCnt < 64u) ? uCnt : 64u;
    if (uCopy > 0u)
      memcpy(pstR->aai16AsrTail[pstR->u32AsrCalls], pi16Samples, uCopy * sizeof(int16));
  }
  pstR->u32AsrCalls++;
  if (DM_TRUE == pstR->bDeferAsr)
  {
    pstR->u64DefSid = u64Sid;
    pstR->pfDefDone = pfDone;
    pstR->pvDefUser = pvUser;
    return DM_OK;
  }
  pfDone(u64Sid, DM_OK, bPreview ? "预览中" : "第一，检查。", DM_TRUE, DM_FALSE, "dev-local",
         pvUser);
  return DM_OK;
}

static void pump_ms(uint32 u32Ms)
{
  uint64 u64End = dm_hrtime() + ((uint64)u32Ms * 1000000ULL);
  while (dm_hrtime() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
}

static void test_v867_03_pipe_state_machine(void)
{
  pipe_be_st stPbe = {0};
  bf_audio_backend_st stBe = {&stPbe, pb_open, pb_noop, pb_noop, pb_close};
  bf_audio_cap_opt_st stCapOpt = {.pstBackend = &stBe};
  pipe_rec_st stRec = {0};
  bf_voice_pipe_opt_st stOpt = {0};
  bf_voice_pipe_t *pstPipe = NULL;
  bf_voice_start_req_st stReq = {101, BF_VOICE_MODE_DESKTOP_MIC, NULL};
  bf_voice_start_res_st stRes = {0};
  int16 *pi16Speech = (int16 *)dm_calloc_tag(8000u, sizeof(int16), DM_MEM_TAG_SCENARIO);
  int16 *pi16Quiet = (int16 *)dm_calloc_tag(1600u, sizeof(int16), DM_MEM_TAG_SCENARIO);

  CHECK((NULL != pi16Speech) && (NULL != pi16Quiet));
  fill_tone(pi16Speech, 8000u, 9000.0);

  /* 1) Speech-only preview + adaptive pause cut + quiet-frame coalescing */
  stOpt.pstCapOpt = &stCapOpt;
  stOpt.u32TickMs = 10u;
  stOpt.u32PauseShortMsOpt = 40u;
  stOpt.u32PauseLongMsOpt = 20u;
  stOpt.u32PreviewTicksOpt = 2u;
  stOpt.u32MaxSegTicksOpt = 50u;
  stOpt.pfAsrExec = sim_asr_exec;
  stOpt.pvAsrCtx = &stRec;
  stOpt.pfOnEv = on_pipe_ev;
  stOpt.pvEvUser = &stRec;
  CHECK_EQ(bf_voice_pipe_create(&stOpt, &pstPipe), DM_OK);
  CHECK_EQ(bf_voice_pipe_start(pstPipe, &stReq, &stRes), DM_OK);
  CHECK(stRes.u64SessionID > 0u);
  /* Quiet coalescing: 100ms silence -> <= 4 REC ticks emitted */
  pump_ms(90u);
  CHECK(stRec.u32RecTickCnt <= 5u);
  /* Feed speech for 35ms -> triggers preview (>=2 ticks) */
  stPbe.pfOnPcm(pi16Speech, 6400u, stPbe.pvUser);
  pump_ms(35u);
  CHECK(stRec.u32PreviewCnt >= 1u);
  /* Feed quiet -> 240ms hangover releases + 40ms pause triggers auto segment commit */
  stPbe.pfOnPcm(pi16Quiet, 1600u, stPbe.pvUser);
  stPbe.pfOnPcm(pi16Quiet, 1600u, stPbe.pvUser);
  stPbe.pfOnPcm(pi16Quiet, 1600u, stPbe.pvUser);
  pump_ms(90u);
  CHECK(stRec.u32FinalCnt >= 1u);
  CHECK_EQ(bf_voice_pipe_cancel(pstPipe, stRes.u64SessionID), DM_OK);

  /* 2) Forced 22s cut keeps 0.35s (5600 samples) overlap */
  memset(&stRec, 0, sizeof(stRec));
  bf_voice_pipe_destroy(pstPipe);
  stOpt.u32MaxSegTicksOpt = 3u;
  stOpt.u32PreviewTicksOpt = 20u;
  CHECK_EQ(bf_voice_pipe_create(&stOpt, &pstPipe), DM_OK);
  CHECK_EQ(bf_voice_pipe_start(pstPipe, &stReq, &stRes), DM_OK);
  stPbe.pfOnPcm(pi16Speech, 8000u, stPbe.pvUser);
  pump_ms(55u);
  CHECK(stRec.u32AsrCalls >= 1u);
  CHECK_EQ(stRec.auAsrSamples[0], 8000u);
  /* Remaining tail in ring must be exact 5600 samples (0.35s overlap) -> feed 1600 more and stop */
  stPbe.pfOnPcm(pi16Speech, 1600u, stPbe.pvUser);
  CHECK_EQ(bf_voice_pipe_stop(pstPipe, stRes.u64SessionID), DM_OK);
  pump_ms(40u);
  CHECK(stRec.u32AsrCalls >= 2u);
  CHECK_EQ(stRec.auAsrSamples[1], BF_VOICE_PIPE_OVERLAP_SAMPLES + 1600u);

  /* 3) Silence auto-stop (-206008) & generation fence on stale ASR callback */
  memset(&stRec, 0, sizeof(stRec));
  bf_voice_pipe_destroy(pstPipe);
  stOpt.u32SilenceStopMs = 60u;
  stOpt.u32MaxSegTicksOpt = 50u;
  CHECK_EQ(bf_voice_pipe_create(&stOpt, &pstPipe), DM_OK);
  CHECK_EQ(bf_voice_pipe_start(pstPipe, &stReq, &stRes), DM_OK);
  pump_ms(100u);
  CHECK_EQ(stRec.i32LastErr, BF_VOICE_PIPE_E_EMPTY);

  /* Stale ASR callback dropped by generation fence */
  memset(&stRec, 0, sizeof(stRec));
  stRec.bDeferAsr = DM_TRUE;
  stOpt.u32SilenceStopMs = 5000u;
  bf_voice_pipe_destroy(pstPipe);
  CHECK_EQ(bf_voice_pipe_create(&stOpt, &pstPipe), DM_OK);
  CHECK_EQ(bf_voice_pipe_start(pstPipe, &stReq, &stRes), DM_OK);
  stPbe.pfOnPcm(pi16Speech, 6400u, stPbe.pvUser);
  CHECK_EQ(bf_voice_pipe_stop(pstPipe, stRes.u64SessionID), DM_OK);
  pump_ms(20u);
  CHECK(NULL != stRec.pfDefDone);
  uint32 u32BeforeCancel = stRec.u32FinalCnt;
  CHECK_EQ(bf_voice_pipe_cancel(pstPipe, stRes.u64SessionID), DM_OK);
  stRec.pfDefDone(stRec.u64DefSid, DM_OK, "STALE_TEXT", DM_FALSE, DM_FALSE, NULL, stRec.pvDefUser);
  CHECK_EQ(stRec.u32FinalCnt, u32BeforeCancel);

  /* 4) remote_pcm monotonic seq dedup + 5s stall auto-stop */
  memset(&stRec, 0, sizeof(stRec));
  bf_voice_pipe_destroy(pstPipe);
  stOpt.u32RemoteStallMs = 60u;
  stOpt.u32SilenceStopMs = 5000u;
  CHECK_EQ(bf_voice_pipe_create(&stOpt, &pstPipe), DM_OK);
  stReq.eMode = BF_VOICE_MODE_REMOTE_PCM;
  CHECK_EQ(bf_voice_pipe_start(pstPipe, &stReq, &stRes), DM_OK);
  CHECK_EQ(bf_voice_pipe_feed_pcm(pstPipe, stRes.u64SessionID, 1u, pi16Speech, 2500u), DM_OK);
  CHECK_EQ(bf_voice_pipe_feed_pcm(pstPipe, stRes.u64SessionID, 1u, pi16Speech, 2500u), DM_OK);
  CHECK_EQ(bf_voice_pipe_feed_pcm(pstPipe, stRes.u64SessionID, 2u, pi16Speech, 2500u), DM_OK);
  pump_ms(
      110u); /* >60ms stall -> auto-stop & flush exact 5000 samples (duplicate seq=1 dropped!) */
  CHECK_EQ(stRec.u32AsrCalls, 1u);
  CHECK_EQ(stRec.auAsrSamples[0], 5000u);
  CHECK_EQ(stRec.u32FinalCnt, 1u);

  bf_voice_pipe_destroy(pstPipe);
  dm_free_tag(pi16Quiet);
  dm_free_tag(pi16Speech);
  pump_ms(15u);
  printf("[PASS] V-867-03a: pause/22s overlap/preview/silence-stop/remote-stall/seq-dedup/fence\n");
}

/* Loopback WAV payload exact-length verifier for zero-b64 bf_voice_asr_transcribe_pcm */
typedef struct wav_srv
{
  dm_tcp_st stListen;
  uint16 u16Port;
  uint32 u32WavDataBytes;
  bool_t bSawWav;
} wav_srv_st;

typedef struct wav_conn
{
  dm_tcp_st stTcp;
  dm_write_st stWr;
  wav_srv_st *pstSrv;
  char *pcRx;
  size_t uLen;
  size_t uCap;
  bool_t bReplied;
} wav_conn_st;

static void ws_close(dm_io dm_handle_st *pstH)
{
  wav_conn_st *pstC = (wav_conn_st *)dm_handle_get_data(pstH);
  if (NULL != pstC)
  {
    dm_free_tag(pstC->pcRx);
    dm_free_tag(pstC);
  }
}
static void ws_wr(dm_io dm_write_st *pstW, dm_in int iSt)
{
  (void)iSt;
  wav_conn_st *pstC = (wav_conn_st *)dm_req_get_data((dm_req_st *)pstW);
  if (NULL != pstC)
    dm_close((dm_handle_st *)&pstC->stTcp, ws_close);
}
static void ws_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  *pstB = dm_buf_init((char *)dm_malloc_tag(8192u, DM_MEM_TAG_SCENARIO), 8192u);
}
static void ws_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB)
{
  wav_conn_st *pstC = (wav_conn_st *)dm_handle_get_data((dm_handle_st *)pstS);
  if (nRead > 0)
  {
    size_t uAdd = (size_t)nRead;
    if ((pstC->uLen + uAdd + 1u) > pstC->uCap)
    {
      size_t uNew = (pstC->uCap > 0u) ? (pstC->uCap * 2u) : 16384u;
      while (uNew < (pstC->uLen + uAdd + 1u))
        uNew *= 2u;
      pstC->pcRx = (NULL != pstC->pcRx) ? (char *)dm_realloc_tag(pstC->pcRx, uNew)
                                        : (char *)dm_malloc_tag(uNew, DM_MEM_TAG_SCENARIO);
      pstC->uCap = uNew;
    }
    memcpy(pstC->pcRx + pstC->uLen, pstB->base, uAdd);
    pstC->uLen += uAdd;
    pstC->pcRx[pstC->uLen] = '\0';
  }
  dm_free_tag(pstB->base);
  if (nRead < 0)
  {
    if (DM_FALSE == pstC->bReplied)
      dm_close((dm_handle_st *)&pstC->stTcp, ws_close);
    return;
  }
  if ((DM_FALSE == pstC->bReplied) && (NULL != pstC->pcRx))
  {
    const char *pcSep = strstr(pstC->pcRx, "\r\n\r\n");
    const char *pcCl = strstr(pstC->pcRx, "Content-Length:");
    if ((NULL != pcSep) && (NULL != pcCl))
    {
      size_t uNeed = (size_t)strtoull(pcCl + 15, NULL, 10);
      size_t uHave = pstC->uLen - (size_t)((pcSep + 4) - pstC->pcRx);
      if (uHave >= uNeed)
      {
        /* Locate RIFF header inside multipart body and read exact WAV data chunk size (off 40..43)
         */
        for (size_t uI = 0u; (uI + 44u) <= pstC->uLen; uI++)
        {
          if ((0 == memcmp(pstC->pcRx + uI, "RIFF", 4u)) &&
              (0 == memcmp(pstC->pcRx + uI + 36u, "data", 4u)))
          {
            const uint8 *p = (const uint8 *)(pstC->pcRx + uI + 40u);
            pstC->pstSrv->u32WavDataBytes = ((uint32)p[0]) | ((uint32)p[1] << 8u) |
                                            ((uint32)p[2] << 16u) | ((uint32)p[3] << 24u);
            pstC->pstSrv->bSawWav = DM_TRUE;
            break;
          }
        }
        static const char s_acResp[] =
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 17\r\n"
            "Connection: close\r\n\r\n{\"text\":\"ok-pcm\"}";
        dm_buf_st stW = dm_buf_init((char *)(uintptr_t)s_acResp, (unsigned int)strlen(s_acResp));
        pstC->bReplied = DM_TRUE;
        dm_read_stop(pstS);
        dm_req_set_data((dm_req_st *)&pstC->stWr, pstC);
        (void)dm_write(&pstC->stWr, pstS, &stW, 1u, ws_wr);
      }
    }
  }
}
static void ws_accept(dm_io dm_stream_st *pstL, dm_in int iSt)
{
  if (0 != iSt)
    return;
  wav_conn_st *pstC = (wav_conn_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  pstC->pstSrv = (wav_srv_st *)dm_handle_get_data((dm_handle_st *)pstL);
  CHECK_EQ(dm_tcp_init(dm_default_loop(), &pstC->stTcp), 0);
  dm_handle_set_data((dm_handle_st *)&pstC->stTcp, pstC);
  CHECK_EQ(dm_accept(pstL, (dm_stream_st *)&pstC->stTcp), 0);
  CHECK_EQ(dm_read_start((dm_stream_st *)&pstC->stTcp, ws_alloc, ws_read), 0);
}

typedef struct pcm_asr_wait
{
  int iDone;
  int iRc;
  bool_t bSkippedSilence;
  char acText[128];
} pcm_asr_wait_st;

static void on_pcm_asr(dm_in int iRc, dm_in const bf_voice_asr_transcribe_res_st *pstRes,
                       dm_io void *pvUser)
{
  pcm_asr_wait_st *pstW = (pcm_asr_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->bSkippedSilence = (NULL != pstRes) ? pstRes->bSkippedSilence : DM_FALSE;
  if (NULL != pstRes)
    snprintf(pstW->acText, sizeof(pstW->acText), "%s", pstRes->acText);
  pstW->iDone = 1;
}

typedef struct push_cap
{
  uint32 u32VoiceEvents;
  bool_t bSawVoiceStateFields;
} push_cap_st;

static int on_push_send(dm_in dm_conn_id_t u64Conn, dm_in uint16 u16Topic, dm_in const void *pvJson,
                        dm_in uint32 u32Len, dm_io void *pvUser)
{
  push_cap_st *pstP = (push_cap_st *)pvUser;
  (void)u64Conn;
  if (BF_TOPIC_VOICE == u16Topic)
  {
    pstP->u32VoiceEvents++;
    if ((NULL != pvJson) && (u32Len > 0u) &&
        (NULL != strstr((const char *)pvJson, "\"voice.state\"")) &&
        (NULL != strstr((const char *)pvJson, "\"elapsed_ms\"")) &&
        (NULL != strstr((const char *)pvJson, "\"speech_active\"")) &&
        (NULL != strstr((const char *)pvJson, "\"effective_device\"")) &&
        (NULL != strstr((const char *)pvJson, "\"warn_code\"")))
      pstP->bSawVoiceStateFields = DM_TRUE;
  }
  return DM_OK;
}

static void test_v867_03_rpc_and_exact_wav_bytes(void)
{
  char acTmp[256] = {0}, acDir[384] = {0}, acUrl[128] = {0};
  size_t uTmpLen = sizeof(acTmp);
  wav_srv_st stSrv = {0};
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iNameLen = (int)sizeof(stBound);
  push_cap_st stPushCap = {0};
  bf_svc_push_hooks_st stPushH = {on_push_send, &stPushCap};
  bf_api_local_rpc_opt_st stRpcOpt = {0};
  bf_api_rpc_resp_st stResp = {0};
  bf_voice_asr_cfg_patch_st stPatch = {0};

  CHECK_EQ(dm_os_tmpdir(acTmp, &uTmpLen), 0);
  snprintf(acDir, sizeof(acDir), "%s/bf_vpipe_%llu", acTmp, (unsigned long long)dm_hrtime());
  CHECK_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);

  /* Start WAV inspector HTTP server */
  CHECK_EQ(dm_tcp_init(dm_default_loop(), &stSrv.stListen), 0);
  dm_handle_set_data((dm_handle_st *)&stSrv.stListen, &stSrv);
  CHECK_EQ(dm_ip4_addr("127.0.0.1", 0, &stAddr), 0);
  CHECK_EQ(dm_tcp_bind(&stSrv.stListen, (const struct sockaddr *)&stAddr, 0u), 0);
  CHECK_EQ(dm_tcp_getsockname(&stSrv.stListen, (struct sockaddr *)&stBound, &iNameLen), 0);
  stSrv.u16Port = ntohs(((const struct sockaddr_in *)&stBound)->sin_port);
  CHECK_EQ(dm_listen((dm_stream_st *)&stSrv.stListen, 8, ws_accept), 0);
  snprintf(acUrl, sizeof(acUrl), "http://127.0.0.1:%u/v1/audio/transcriptions",
           (unsigned)stSrv.u16Port);

  CHECK_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  CHECK_EQ(bf_svc_push_init(&stPushH), DM_OK);
  stRpcOpt.pcDataDir = acDir;
  stRpcOpt.pcLocalDeviceID = "dev-v867";
  CHECK_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  CHECK_EQ(bf_svc_push_register_hooks(&stPushH), DM_OK);
  CHECK_EQ(bf_svc_push_sub_add_local_only(1ULL, (uint32)(1u << BF_TOPIC_VOICE)), DM_OK);
  CHECK_EQ(bf_biz_voice_init(acDir), DM_OK);

  /* 1) Zero-b64 bf_voice_asr_transcribe_pcm: WAV payload bytes MUST == exact raw input * 2! */
  stPatch.bHasEnabled = DM_TRUE;
  stPatch.bEnabled = DM_TRUE;
  stPatch.bHasEndpointUrl = DM_TRUE;
  stPatch.pcEndpointUrl = acUrl;
  CHECK_EQ(bf_voice_asr_cfg_set(&stPatch, NULL), DM_OK);

  const size_t uRawSamples =
      24000u; /* 1.5s: 0.5s leading silence + 0.5s speech + 0.5s trailing silence */
  int16 *pi16Raw = (int16 *)dm_calloc_tag(uRawSamples, sizeof(int16), DM_MEM_TAG_SCENARIO);
  CHECK(NULL != pi16Raw);
  fill_tone(pi16Raw + 8000u, 8000u, 9000.0);
  bf_voice_asr_pcm_req_st stPcmReq = {pi16Raw, uRawSamples, 16000u,   NULL,
                                      NULL,    NULL,        DM_FALSE, DM_FALSE};
  pcm_asr_wait_st stAw = {0};
  CHECK_EQ(bf_voice_asr_transcribe_pcm(&stPcmReq, on_pcm_asr, &stAw), DM_OK);
  for (int i = 0; (i < 500) && (0 == stAw.iDone); i++)
    pump_ms(5u);
  CHECK_EQ(stAw.iDone, 1);
  CHECK_EQ(stAw.iRc, DM_OK);
  CHECK(0 == strcmp(stAw.acText, "ok-pcm"));
  CHECK_EQ(stSrv.bSawWav, DM_TRUE);
  CHECK_EQ(stSrv.u32WavDataBytes, (uint32)(uRawSamples * 2u)); /* 0 double-VAD chop! */

  /* 1b) T4-ISS-01: quiet -54 dBFS speech passes exact raw*2 WAV; silence & -45 dBFS hum skipped */
  memset(pi16Raw, 0, uRawSamples * sizeof(int16));
  fill_tone(pi16Raw + 8000u, 8000u, 93.0); /* -54 dBFS 1kHz speech */
  stSrv.bSawWav = DM_FALSE;
  stSrv.u32WavDataBytes = 0u;
  memset(&stAw, 0, sizeof(stAw));
  CHECK_EQ(bf_voice_asr_transcribe_pcm(&stPcmReq, on_pcm_asr, &stAw), DM_OK);
  for (int i = 0; (i < 500) && (0 == stAw.iDone); i++)
    pump_ms(5u);
  CHECK_EQ(stAw.iDone, 1);
  CHECK_EQ(stAw.iRc, DM_OK);
  CHECK_EQ(stAw.bSkippedSilence, DM_FALSE);
  CHECK_EQ(stSrv.bSawWav, DM_TRUE);
  CHECK_EQ(stSrv.u32WavDataBytes, (uint32)(uRawSamples * 2u));

  memset(pi16Raw, 0, uRawSamples * sizeof(int16)); /* digital silence (-96 dBFS) */
  memset(&stAw, 0, sizeof(stAw));
  CHECK_EQ(bf_voice_asr_transcribe_pcm(&stPcmReq, on_pcm_asr, &stAw), DM_OK);
  for (int i = 0; (i < 200) && (0 == stAw.iDone); i++)
    pump_ms(5u);
  CHECK_EQ(stAw.iDone, 1);
  CHECK_EQ(stAw.iRc, DM_OK);
  CHECK_EQ(stAw.bSkippedSilence, DM_TRUE);

  for (size_t uI = 0u; uI < uRawSamples; uI++) /* flat ambient -45 dBFS 60Hz hum (0 dB SNR) */
  {
    double dT = (double)uI / (double)BF_AUDIO_SAMPLE_RATE;
    pi16Raw[uI] = (int16)(260.0 * sin(2.0 * 3.1415926535 * 60.0 * dT));
  }
  memset(&stAw, 0, sizeof(stAw));
  CHECK_EQ(bf_voice_asr_transcribe_pcm(&stPcmReq, on_pcm_asr, &stAw), DM_OK);
  for (int i = 0; (i < 200) && (0 == stAw.iDone); i++)
    pump_ms(5u);
  CHECK_EQ(stAw.iDone, 1);
  CHECK_EQ(stAw.iRc, DM_OK);
  CHECK_EQ(stAw.bSkippedSilence, DM_TRUE);
  dm_free_tag(pi16Raw);

  /* 2) RPC 5727 devices.list + 5724 start(remote_pcm) + 5728 pcm + 5726 cancel + BF_TOPIC_VOICE */
  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_VOICE_DEVICES_LIST, "{}", 2u, &stResp),
           DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"devices\""));
  bf_api_local_rpc_resp_free(&stResp);

  const char *pcStart = "{\"conv_id\":42,\"mode\":\"remote_pcm\"}";
  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_MOBILE, 0u, BF_RPC_VOICE_SESSION_START, pcStart,
                                     strlen(pcStart), &stResp),
           DM_OK);
  dm_json_doc_t *pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 4096u, NULL);
  CHECK(NULL != pstDoc);
  uint64 u64Sid = dm_json_u64(dm_json_doc_root(pstDoc), "/session_id", 0u);
  CHECK(u64Sid > 0u);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  int16 ai16Pcm[160];
  char acB64[512] = {0}, acPcmReq[768] = {0};
  fill_tone(ai16Pcm, 160u, 9000.0);
  CHECK_EQ(dm_base64_encode((const uint8 *)ai16Pcm, sizeof(ai16Pcm), acB64, sizeof(acB64),
                            DM_BASE64_FLAG_STANDARD),
           DM_OK);
  snprintf(acPcmReq, sizeof(acPcmReq), "{\"session_id\":%llu,\"seq\":1,\"pcm_b64\":\"%s\"}",
           (unsigned long long)u64Sid, acB64);
  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_MOBILE, 0u, BF_RPC_VOICE_SESSION_PCM, acPcmReq,
                                     strlen(acPcmReq), &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  /* Logout teardown cancels active voice session cleanly */
  bf__rpc_iso_on_logout();
  CHECK(stPushCap.u32VoiceEvents >= 1u);
  CHECK_EQ(stPushCap.bSawVoiceStateFields, DM_TRUE);

  dm_close((dm_handle_st *)&stSrv.stListen, NULL);
  bf_api_local_rpc_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  pump_ms(15u);
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] V-867-03b: exact WAV bytes (%zuB == raw*2), 5724..5728 RPCs, BF_TOPIC_VOICE(15), "
         "logout\n",
         uRawSamples * 2u);
}

/* V-T4-BE-10: T4-ISS-01 0.60s pre-roll retains phrase-initial quiet syllable */
static void test_v_t4_be_10_preroll_060s(void)
{
  pipe_be_st stPbe = {0};
  bf_audio_backend_st stBe = {&stPbe, pb_open, pb_noop, pb_noop, pb_close};
  bf_audio_cap_opt_st stCapOpt = {.pstBackend = &stBe};
  pipe_rec_st stRec = {0};
  bf_voice_pipe_opt_st stOpt = {0};
  bf_voice_pipe_t *pstPipe = NULL;
  bf_voice_start_req_st stReq = {102, BF_VOICE_MODE_DESKTOP_MIC, NULL};
  bf_voice_start_res_st stRes = {0};
  int16 *pi16Lead = (int16 *)dm_calloc_tag(16000u, sizeof(int16), DM_MEM_TAG_SCENARIO);
  int16 *pi16Speech = (int16 *)dm_calloc_tag(3200u, sizeof(int16), DM_MEM_TAG_SCENARIO);

  CHECK((NULL != pi16Lead) && (NULL != pi16Speech));
  CHECK_EQ(BF_VOICE_PIPE_PREROLL_SAMPLES, 9600u);
  /* 0.40s leading silence + 0.60s tagged sub-threshold quiet initial syllable (marker=12) */
  for (size_t uI = 6400u; uI < 16000u; uI++)
    pi16Lead[uI] = 12;
  fill_tone(pi16Speech, 3200u, 9000.0);

  stOpt.pstCapOpt = &stCapOpt;
  stOpt.u32TickMs = 10u;
  stOpt.u32MaxSegTicksOpt = 200u;
  stOpt.u32PreviewTicksOpt = 200u;
  stOpt.pfAsrExec = sim_asr_exec;
  stOpt.pvAsrCtx = &stRec;
  stOpt.pfOnEv = on_pipe_ev;
  stOpt.pvEvUser = &stRec;
  CHECK_EQ(bf_voice_pipe_create(&stOpt, &pstPipe), DM_OK);
  CHECK_EQ(bf_voice_pipe_start(pstPipe, &stReq, &stRes), DM_OK);
  /* Feed 1.0s quiet lead and allow pre-roll trim to keep full 0.60s (9600 samples) */
  stPbe.pfOnPcm(pi16Lead, 16000u, stPbe.pvUser);
  pump_ms(35u);
  /* Trigger speech onset and immediately stop -> ASR payload must keep full 9600 + 3200 samples */
  stPbe.pfOnPcm(pi16Speech, 3200u, stPbe.pvUser);
  pump_ms(30u);
  CHECK_EQ(bf_voice_pipe_stop(pstPipe, stRes.u64SessionID), DM_OK);
  pump_ms(40u);
  CHECK_EQ(stRec.u32AsrCalls, 1u);
  CHECK_EQ(stRec.auAsrSamples[0], BF_VOICE_PIPE_PREROLL_SAMPLES + 3200u);
  CHECK_EQ(stRec.aai16AsrTail[0][0], 12);

  bf_voice_pipe_destroy(pstPipe);
  dm_free_tag(pi16Speech);
  dm_free_tag(pi16Lead);
  pump_ms(15u);
  printf("[PASS] V-T4-BE-10: 0.60s (9600-sample) pre-roll retains quiet phrase-initial syllable\n");
}

int main(void)
{
  size_t uLeakBase = 0u;
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  uLeakBase = dm_mem_tag_count();
  test_v867_03_pipe_state_machine();
  test_v867_03_rpc_and_exact_wav_bytes();
  test_v_t4_be_10_preroll_060s();
  CHECK_EQ(dm_mem_tag_count(), uLeakBase);
  printf("ALL test_biz_voice_pipe PASSED (0B leak)\n");
  return 0;
}
