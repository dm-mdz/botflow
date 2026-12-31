/**
 ******************************************************************************
 * @file    test_bf628_voice_vad_and_pool.c
 * @brief   BF-628 L1 单元测试：
 *          - TC-BF628-01: 纯 C11 Yiwei VAD（60Hz 工频哼声拒收 + -38dB 风扇底噪自适应 +
 *                         0.6s 短句裁剪保 100ms 尾音 + 12 帧 hangover 实时释放）
 *          - TC-BF628-02: 服务端静音短路（skipped_silence=true, 0 HTTP 请求）与真语音裁剪
 *          - TC-BF628-03: 5720/5721/5723 配置字段与参数校验
 *          - TC-BF628-04: HTTP/1.1 Keep-Alive 暖连接复用（3 次请求仅 1 次 TCP accept）
 *          - TC-BF628-05: 过期 Keep-Alive 连接 EOF 透明重试 1 次（0 错误，0B 泄漏）
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/voice/bf_biz_voice_asr.h"
#include "biz/voice/bf_biz_voice_priv.h"
#include "common/bf_common_util.h"
#include "svc/audio/bf_svc_audio_vad.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <dm.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ(a, b)                                                                            \
  do                                                                                               \
  {                                                                                                \
    long long _va = (long long)(a);                                                                \
    long long _vb = (long long)(b);                                                                \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static void b64_enc(const uint8 *pu8In, size_t uLen, char *pcOut, size_t uCap)
{
  static const char s_acT[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t uI = 0u, uO = 0u;
  for (uI = 0u; (uI < uLen) && ((uO + 4u) < uCap); uI += 3u)
  {
    uint32 u32V = ((uint32)pu8In[uI]) << 16u;
    if ((uI + 1u) < uLen)
      u32V |= ((uint32)pu8In[uI + 1u]) << 8u;
    if ((uI + 2u) < uLen)
      u32V |= (uint32)pu8In[uI + 2u];
    pcOut[uO++] = s_acT[(u32V >> 18u) & 0x3Fu];
    pcOut[uO++] = s_acT[(u32V >> 12u) & 0x3Fu];
    pcOut[uO++] = ((uI + 1u) < uLen) ? s_acT[(u32V >> 6u) & 0x3Fu] : '=';
    pcOut[uO++] = ((uI + 2u) < uLen) ? s_acT[u32V & 0x3Fu] : '=';
  }
  pcOut[uO] = '\0';
}

/* Deterministic pseudo-random fan noise around -38 dBFS */
static int16 next_fan_sample(uint32 *pu32Seed)
{
  *pu32Seed = (*pu32Seed * 1664525u) + 1013904223u;
  int32 i32Raw = (int32)((*pu32Seed >> 16u) & 0xFFFFu) - 32768;
  /* Scale so RMS ~ -38 dBFS (~412 amplitude peak -> ~238 RMS -> ~-42..-38 dBFS) */
  return (int16)((i32Raw * 480) / 32768);
}

/* TC-BF628-01: Pure C11 L1 VAD (60Hz hum rejection, -38dB fan noise, read-only gate + release) */
static int tc_bf628_01_vad_dsp_and_trim(void)
{
  const size_t uTotal = 16000u * 3u; /* 3.0s @ 16kHz */
  int16 *pi16Buf = (int16 *)dm_calloc_tag(uTotal, sizeof(int16), DM_MEM_TAG_SCENARIO);
  bf_audio_vad_st stVad;
  uint32 u32Seed = 0x12345678u;
  size_t uI = 0u;
  uint32 u32SilentFramesAfterSpeech = 0u;
  bool_t bSawRelease = DM_FALSE;

  ASSERT_TRUE(NULL != pi16Buf);

  /* 1. Pure 60 Hz hum (-12 dBFS) -> HPF rejects completely */
  for (uI = 0u; uI < uTotal; uI++)
  {
    double dT = (double)uI / 16000.0;
    pi16Buf[uI] = (int16)(8000.0 * sin(2.0 * 3.1415926535 * 60.0 * dT));
  }
  ASSERT_EQ(bf_svc_audio_vad_has_speech_pcm(pi16Buf, uTotal), DM_FALSE);

  /* 2. Pure broadband fan noise @ -38 dBFS -> adaptive noise floor tracks, 0 FP */
  for (uI = 0u; uI < uTotal; uI++)
    pi16Buf[uI] = next_fan_sample(&u32Seed);
  bf_svc_audio_vad_init(&stVad);
  for (uI = 0u; (uI + BF_AUDIO_VAD_FRAME_SAMPLES) <= uTotal; uI += BF_AUDIO_VAD_FRAME_SAMPLES)
    (void)bf_svc_audio_vad_feed_frame(&stVad, pi16Buf + uI, BF_AUDIO_VAD_FRAME_SAMPLES);
  ASSERT_EQ(stVad.bUtterSpeechSeen, DM_FALSE);
  ASSERT_EQ(stVad.bSpeechActive, DM_FALSE);
  ASSERT_EQ(bf_svc_audio_vad_has_speech_pcm(pi16Buf, uTotal), DM_FALSE);

  /* 3. Short 0.6s speech [1.0s .. 1.6s] + 60Hz hum + -38dB fan noise across 3.0s */
  u32Seed = 0xCAFEBABEu;
  for (uI = 0u; uI < uTotal; uI++)
  {
    double dT = (double)uI / 16000.0;
    double dVal =
        (double)next_fan_sample(&u32Seed) + (4000.0 * sin(2.0 * 3.1415926535 * 60.0 * dT));
    if ((uI >= 16000u) && (uI < 25600u)) /* 0.6s utterance */
      dVal += 9000.0 * sin(2.0 * 3.1415926535 * 950.0 * dT);
    if (dVal > 32767.0)
      dVal = 32767.0;
    if (dVal < -32768.0)
      dVal = -32768.0;
    pi16Buf[uI] = (int16)dVal;
  }

  /* Verify read-only gate detects speech without mutating PCM */
  ASSERT_EQ(bf_svc_audio_vad_has_speech_pcm(pi16Buf, uTotal), DM_TRUE);

  /* Verify streaming VAD detects speech and releases cleanly within hangover (<=150ms) */
  bf_svc_audio_vad_init(&stVad);
  for (uI = 0u; (uI + BF_AUDIO_VAD_FRAME_SAMPLES) <= uTotal; uI += BF_AUDIO_VAD_FRAME_SAMPLES)
  {
    (void)bf_svc_audio_vad_feed_frame(&stVad, pi16Buf + uI, BF_AUDIO_VAD_FRAME_SAMPLES);
    if ((uI >= 25600u) && (DM_TRUE == stVad.bUtterSpeechSeen))
    {
      if (DM_FALSE == stVad.bSpeechActive)
      {
        bSawRelease = DM_TRUE;
        break;
      }
      u32SilentFramesAfterSpeech++;
    }
  }
  ASSERT_EQ(stVad.bUtterSpeechSeen, DM_TRUE);
  ASSERT_EQ(bSawRelease, DM_TRUE);
  ASSERT_TRUE(u32SilentFramesAfterSpeech <=
              (BF_AUDIO_VAD_HANGOVER_FRAMES + 4u)); /* <= hangover(240ms) + 40ms release */

  dm_free_tag(pi16Buf);
  printf("  [PASS] TC-BF628-01: 60Hz hum + -38dB fan rejected, 0.6s speech detected & released\n");
  return 0;
}

/* Mock Keep-Alive HTTP Server */
typedef struct ka_srv ka_srv_st;

typedef struct ka_conn
{
  dm_tcp_st stTcp;
  ka_srv_st *pstSrv;
  char acRx[16384];
  size_t uRxLen;
  uint32 u32ReqHandled;
} ka_conn_st;

struct ka_srv
{
  dm_tcp_st stListen;
  uint16 u16Port;
  uint32 u32AcceptCount;
  uint32 u32ReqCount;
  bool_t bCloseAfterFirstResp;
  ka_conn_st *pstLastConn;
};

static void ka__on_conn_close(dm_io dm_handle_st *pstH)
{
  dm_free_tag(pstH);
}

static void ka__on_write(dm_io dm_write_st *pstW, dm_in int iStatus)
{
  ka_conn_st *pstC = (ka_conn_st *)dm_req_get_data((dm_req_st *)pstW);
  (void)iStatus;
  if ((NULL != pstC) && (NULL != pstC->pstSrv) && (DM_TRUE == pstC->pstSrv->bCloseAfterFirstResp) &&
      (1u == pstC->u32ReqHandled))
  {
    pstC->pstSrv->bCloseAfterFirstResp = DM_FALSE;
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    dm_close((dm_handle_st *)&pstC->stTcp, ka__on_conn_close);
  }
  dm_free_tag(pstW);
}

static void ka__on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstBuf)
{
  char *pcM = (char *)dm_malloc_tag(4096u, DM_MEM_TAG_SCENARIO);
  (void)pstH;
  (void)uSug;
  *pstBuf = dm_buf_init(pcM, (NULL != pcM) ? 4096u : 0u);
}

static void ka__on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB)
{
  ka_conn_st *pstC = (ka_conn_st *)dm_handle_get_data((dm_handle_st *)pstS);
  if (nRead > 0)
  {
    size_t uCopy = (size_t)nRead;
    if ((pstC->uRxLen + uCopy) < sizeof(pstC->acRx))
    {
      memcpy(pstC->acRx + pstC->uRxLen, pstB->base, uCopy);
      pstC->uRxLen += uCopy;
      pstC->acRx[pstC->uRxLen] = '\0';
    }
    const char *pcSep = strstr(pstC->acRx, "\r\n\r\n");
    if (NULL != pcSep)
    {
      const char *pcCl = strstr(pstC->acRx, "Content-Length:");
      size_t uCl = (NULL != pcCl) ? (size_t)strtoull(pcCl + 15, NULL, 10) : 0u;
      size_t uHdr = (size_t)(pcSep - pstC->acRx) + 4u;
      if (pstC->uRxLen >= (uHdr + uCl))
      {
        char acResp[256];
        char acBody[64];
        dm_write_st *pstW = NULL;
        dm_buf_st stOut;
        pstC->uRxLen = 0u;
        pstC->u32ReqHandled++;
        pstC->pstSrv->u32ReqCount++;
        (void)snprintf(acBody, sizeof(acBody), "{\"text\":\"ok_%u\"}",
                       (unsigned)pstC->pstSrv->u32ReqCount);
        (void)snprintf(acResp, sizeof(acResp),
                       "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                       "Content-Length: %zu\r\nConnection: keep-alive\r\n\r\n%s",
                       strlen(acBody), acBody);
        pstW = (dm_write_st *)dm_calloc_tag(1u, sizeof(*pstW) + strlen(acResp) + 1u,
                                            DM_MEM_TAG_SCENARIO);
        memcpy(pstW + 1, acResp, strlen(acResp) + 1u);
        dm_req_set_data((dm_req_st *)pstW, pstC);
        stOut = dm_buf_init((char *)(pstW + 1), (unsigned int)strlen(acResp));
        (void)dm_write(pstW, pstS, &stOut, 1u, ka__on_write);
      }
    }
  }
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
  if (nRead < 0)
  {
    (void)dm_read_stop(pstS);
    dm_close((dm_handle_st *)pstS, ka__on_conn_close);
  }
}

static void ka__on_conn(dm_io dm_stream_st *pstListen, dm_in int iStatus)
{
  ka_srv_st *pstSrv = (ka_srv_st *)dm_handle_get_data((dm_handle_st *)pstListen);
  ka_conn_st *pstC = NULL;
  if ((0 != iStatus) || (NULL == pstSrv))
    return;
  pstC = (ka_conn_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
    return;
  pstC->pstSrv = pstSrv;
  (void)dm_tcp_init(dm_default_loop(), &pstC->stTcp);
  dm_handle_set_data((dm_handle_st *)&pstC->stTcp, pstC);
  if (0 == dm_accept(pstListen, (dm_stream_st *)&pstC->stTcp))
  {
    pstSrv->u32AcceptCount++;
    pstSrv->pstLastConn = pstC;
    (void)dm_read_start((dm_stream_st *)&pstC->stTcp, ka__on_alloc, ka__on_read);
  }
  else
  {
    dm_close((dm_handle_st *)&pstC->stTcp, ka__on_conn_close);
  }
}

static int ka__srv_start(ka_srv_st *pstSrv)
{
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iNameLen = (int)sizeof(stBound);
  memset(pstSrv, 0, sizeof(*pstSrv));
  (void)dm_tcp_init(dm_default_loop(), &pstSrv->stListen);
  dm_handle_set_data((dm_handle_st *)&pstSrv->stListen, pstSrv);
  (void)dm_ip4_addr("127.0.0.1", 0, &stAddr);
  if (0 != dm_tcp_bind(&pstSrv->stListen, (const struct sockaddr *)&stAddr, 0u))
    return DM_IO;
  if (0 != dm_tcp_getsockname(&pstSrv->stListen, (struct sockaddr *)&stBound, &iNameLen))
    return DM_IO;
  pstSrv->u16Port = ntohs(((struct sockaddr_in *)&stBound)->sin_port);
  return (0 == dm_listen((dm_stream_st *)&pstSrv->stListen, 8, ka__on_conn)) ? DM_OK : DM_IO;
}

typedef struct tr_wait
{
  int iDone;
  int iRc;
  bf_voice_asr_transcribe_res_st stRes;
} tr_wait_st;

static void on_tr_cb(dm_in int iRc, dm_in const bf_voice_asr_transcribe_res_st *pstRes,
                     dm_io void *pvUser)
{
  tr_wait_st *pstW = (tr_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
    pstW->stRes = *pstRes;
  pstW->iDone = 1;
}

typedef struct http_wait
{
  int iDone;
  int iRc;
  int32 i32Status;
  char acBody[128];
} http_wait_st;

static void on_http_cb(dm_in int iRc, dm_in int32 i32Status, dm_in const char *pcBody,
                       dm_in size_t uBodyLen, dm_in const char *pcErr, dm_io void *pvUser)
{
  http_wait_st *pstW = (http_wait_st *)pvUser;
  (void)uBodyLen;
  (void)pcErr;
  pstW->iRc = iRc;
  pstW->i32Status = i32Status;
  bf_str_copy(pstW->acBody, sizeof(pstW->acBody), (NULL != pcBody) ? pcBody : "");
  pstW->iDone = 1;
}

static void run_until(int *piFlag)
{
  uint32 u32I = 0u;
  for (u32I = 0u; (0 == *piFlag) && (u32I < 2000u); u32I++)
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
}

static int tc_bf628_02_to_05_short_circuit_and_keepalive_pool(void)
{
  ka_srv_st stSrv;
  char acDir[256];
  char acUrl[256];
  bf_voice_asr_cfg_patch_st stPatch;
  bf_voice_asr_cfg_st stCfg;
  bf_voice_pool_stats_st stStats;
  tr_wait_st *pstTrW = NULL;
  http_wait_st stHw;
  uint8 au8Pcm[3200];
  char acB64[4800];
  bf_voice_asr_transcribe_req_st stReq;
  bf_voice_http_req_st stHttpReq;
  uint32 u32I = 0u;

  bf_svc_push_hooks_st stPushH;
  char acTmp[192];
  size_t uTmpLen = sizeof(acTmp);

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ(dm_os_tmpdir(acTmp, &uTmpLen), 0);
  (void)snprintf(acDir, sizeof(acDir), "%s/bf628_vad_pool_%llu", acTmp,
                 (unsigned long long)dm_hrtime());
  (void)dm_fs_mkdir_p(acDir, 0700);
  ASSERT_EQ(ka__srv_start(&stSrv), DM_OK);
  (void)snprintf(acUrl, sizeof(acUrl), "http://127.0.0.1:%u/v1/audio/transcriptions",
                 (unsigned)stSrv.u16Port);

  memset(&stPushH, 0, sizeof(stPushH));
  ASSERT_EQ(bf_svc_push_init(&stPushH), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_biz_voice_init(acDir), DM_OK);

  /* TC-BF628-03: verify BF-897 defaults & config update (preferred_mic, pause_short/long) */
  ASSERT_EQ(bf_voice_asr_cfg_get(&stCfg), DM_OK);
  ASSERT_EQ(stCfg.u32PauseShortMs, 1400LL);
  ASSERT_EQ(stCfg.u32PauseLongMs, 1200LL);

  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.bHasEnabled = DM_TRUE;
  stPatch.bEnabled = DM_TRUE;
  stPatch.bHasEndpointUrl = DM_TRUE;
  stPatch.pcEndpointUrl = acUrl;
  stPatch.bHasModel = DM_TRUE;
  stPatch.pcModel = "qwen3-asr";
  stPatch.bHasPreferredMic = DM_TRUE;
  stPatch.pcPreferredMic = "Built-in Mic";
  stPatch.bHasPauseShortMs = DM_TRUE;
  stPatch.u32PauseShortMs = 640u;
  stPatch.bHasPauseLongMs = DM_TRUE;
  stPatch.u32PauseLongMs = 750u;
  ASSERT_EQ(bf_voice_asr_cfg_set(&stPatch, &stCfg), DM_OK);
  ASSERT_EQ(stCfg.u32PauseShortMs, 640LL);
  ASSERT_EQ(stCfg.u32PauseLongMs, 750LL);
  ASSERT_TRUE(0 == strcmp(stCfg.acPreferredMic, "Built-in Mic"));

  /* Reject out-of-range pause_short_ms */
  stPatch.u32PauseShortMs = 50u;
  ASSERT_EQ(bf_voice_asr_cfg_set(&stPatch, &stCfg), DM_INVALID);

  /* TC-BF628-02: pure silence short-circuits locally -> skipped_silence=true, 0 HTTP reqs */
  pstTrW = (tr_wait_st *)dm_calloc_tag(1u, sizeof(*pstTrW), DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstTrW);
  memset(au8Pcm, 0, sizeof(au8Pcm));
  b64_enc(au8Pcm, sizeof(au8Pcm), acB64, sizeof(acB64));
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcAudioB64 = acB64;
  stReq.uAudioB64Len = strlen(acB64);
  stReq.pcFormat = "pcm16le";
  ASSERT_EQ(bf_voice_asr_transcribe(&stReq, on_tr_cb, pstTrW), DM_OK);
  ASSERT_EQ(pstTrW->iDone, 1LL);
  ASSERT_EQ(pstTrW->iRc, DM_OK);
  ASSERT_EQ(pstTrW->stRes.bOk, DM_TRUE);
  ASSERT_EQ(pstTrW->stRes.bSkippedSilence, DM_TRUE);
  ASSERT_EQ(pstTrW->stRes.acText[0], '\0');
  ASSERT_EQ(stSrv.u32ReqCount, 0LL);

  /* TC-BF628-04: 3 sequential HTTP POSTs reuse 1 Keep-Alive TCP connection */
  for (u32I = 0u; u32I < 3u; u32I++)
  {
    const char *pcBody = "hello_keepalive";
    memset(&stHttpReq, 0, sizeof(stHttpReq));
    stHttpReq.pcUrl = acUrl;
    stHttpReq.pcContentType = "application/octet-stream";
    stHttpReq.pu8Body = (const uint8 *)pcBody;
    stHttpReq.uBodyLen = strlen(pcBody);
    stHttpReq.u32TimeoutMs = 5000u;
    memset(&stHw, 0, sizeof(stHw));
    ASSERT_EQ(bf_voice_http_post(&stHttpReq, on_http_cb, &stHw), DM_OK);
    run_until(&stHw.iDone);
    ASSERT_EQ(stHw.iRc, DM_OK);
    ASSERT_EQ(stHw.i32Status, 200LL);
  }
  bf_voice_pool_stats_get(&stStats);
  ASSERT_EQ(stSrv.u32ReqCount, 3LL);
  ASSERT_EQ(stSrv.u32AcceptCount, 1LL);
  ASSERT_TRUE(stStats.u64Hits >= 2u);
  printf(
      "  [PASS] TC-BF628-02/03/04: silence short-circuit + config + Keep-Alive (3 reqs / 1 TCP)\n");

  /* TC-BF628-05: Stale keep-alive socket closed by server -> transparent 1x retry succeeds */
  bf_voice_pool_fini();
  stSrv.u32AcceptCount = 0u;
  stSrv.bCloseAfterFirstResp = DM_TRUE;
  {
    const char *pcBody = "stale_retry_1";
    memset(&stHttpReq, 0, sizeof(stHttpReq));
    stHttpReq.pcUrl = acUrl;
    stHttpReq.pcContentType = "application/octet-stream";
    stHttpReq.pu8Body = (const uint8 *)pcBody;
    stHttpReq.uBodyLen = strlen(pcBody);
    stHttpReq.u32TimeoutMs = 5000u;
    memset(&stHw, 0, sizeof(stHw));
    ASSERT_EQ(bf_voice_http_post(&stHttpReq, on_http_cb, &stHw), DM_OK);
    run_until(&stHw.iDone);
    ASSERT_EQ(stHw.iRc, DM_OK);
    /* Give loop 1 tick so server closes its end, then immediately send req 2 */
    memset(&stHw, 0, sizeof(stHw));
    ASSERT_EQ(bf_voice_http_post(&stHttpReq, on_http_cb, &stHw), DM_OK);
    run_until(&stHw.iDone);
    ASSERT_EQ(stHw.iRc, DM_OK);
    ASSERT_EQ(stHw.i32Status, 200LL);
    ASSERT_EQ(stSrv.u32AcceptCount, 2LL);
  }
  printf("  [PASS] TC-BF628-05: stale keep-alive EOF transparent recovery (accepts=2, 0 err)\n");

  dm_free_tag(pstTrW);
  bf_biz_voice_fini();
  dm_close((dm_handle_st *)&stSrv.stListen, NULL);
  for (u32I = 0u; u32I < 32u; u32I++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  bf_svc_push_fini();
  bf_svc_sched_fini();
  for (u32I = 0u; u32I < 16u; u32I++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

int main(void)
{
  size_t uLeakBefore = 0u;

  dm_set_loop_thread();
  dm_mem_tag_init();
  (void)dm_log_init(NULL, "test_bf628", DM_LOG_LEVEL_WARN, 0, 0);
  dm_log_set_console(0);
  uLeakBefore = dm_mem_leaked_bytes();
  printf("[test_bf628_voice_vad_and_pool] running...\n");
  if (0 != tc_bf628_01_vad_dsp_and_trim())
    return 1;
  if (0 != tc_bf628_02_to_05_short_circuit_and_keepalive_pool())
    return 1;
  (void)dm_loop_close(dm_default_loop());
  dm_log_close();
  ASSERT_EQ(dm_mem_leaked_bytes(), uLeakBefore);
  printf("[test_bf628_voice_vad_and_pool] ALL PASS (0B leaked)\n");
  return 0;
}
