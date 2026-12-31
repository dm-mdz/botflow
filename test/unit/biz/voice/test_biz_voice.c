/**
 ******************************************************************************
 * @file    test_biz_voice.c
 * @brief   BF-500 语音转写代理单元测试：
 *          1) 44B 16kHz WAV 头封装与 Base64 解码；
 *          2) RFC 7578 multipart 拼装与防 CRLF 头注入；
 *          3) URL 安全红线（回环/RFC1918/.local 放行 http，CGNAT/.ts.net/公网明文强拦）；
 *          4) 一苇确定性分点换行规整（含「第一名」「第二天」「1.8」负例）；
 *          5) JSON/纯文本响应解析；
 *          6) 配置 0600 落盘 + M4 Vault 敏感存密（缺 0x04 拒收、0 明文回显/落盘）；
 *          7) 单段 <=120s (3.84MB PCM) 放行，>120s (>3.84MB PCM / >5.6MiB Base64) 硬拒
 * DM_OVERFLOW； 8) 本机回环 Mock HTTP 端点全闭环（探活、转写+分点规整、长音频、chunked、302 拒收、
 *             HTTP 400/401 JSON detail / error.message / plain 错误详情透传）。
 ******************************************************************************
 */

#include "biz/cluster/bf_biz_cluster.h"
#include "biz/voice/bf_biz_voice_asr.h"
#include "../../common/bf_test_vault_helper.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(expr)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(expr))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #expr);          \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ_INT(a, b)                                                                        \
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

static void b64_encode_test(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcOut,
                            dm_in size_t uCap)
{
  static const char s_acTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t uI = 0u;
  size_t uO = 0u;

  for (uI = 0u; uI < uLen; uI += 3u)
  {
    uint32 u32A = pu8In[uI];
    uint32 u32B = ((uI + 1u) < uLen) ? pu8In[uI + 1u] : 0u;
    uint32 u32C = ((uI + 2u) < uLen) ? pu8In[uI + 2u] : 0u;
    uint32 u32Tri = (u32A << 16u) | (u32B << 8u) | u32C;

    ASSERT_TRUE((uO + 5u) <= uCap);
    pcOut[uO++] = s_acTbl[(u32Tri >> 18u) & 0x3Fu];
    pcOut[uO++] = s_acTbl[(u32Tri >> 12u) & 0x3Fu];
    pcOut[uO++] = ((uI + 1u) < uLen) ? s_acTbl[(u32Tri >> 6u) & 0x3Fu] : '=';
    pcOut[uO++] = ((uI + 2u) < uLen) ? s_acTbl[u32Tri & 0x3Fu] : '=';
  }
  pcOut[uO] = '\0';
}

static void make_tmp_dir(dm_out char *pcDir, dm_in size_t uCap, dm_in const char *pcTag)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  (void)snprintf(pcDir, uCap, "%s/bf_voice_%s_%llu", acTmp, pcTag, (unsigned long long)dm_hrtime());
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcDir, 0700), DM_OK);
}

static bool_t tvoice__mem_contains(dm_in const uint8 *pu8Hay, dm_in size_t uHayLen,
                                   dm_in const char *pcNeedle)
{
  size_t uNLen = (NULL != pcNeedle) ? strlen(pcNeedle) : 0u;
  size_t uI = 0u;
  if ((NULL == pu8Hay) || (0u == uNLen) || (uHayLen < uNLen))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI <= (uHayLen - uNLen); uI++)
  {
    if (0 == memcmp(pu8Hay + uI, pcNeedle, uNLen))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void test_wav_b64_multipart_parse(void)
{
  uint8 au8Hdr[BF_VOICE_WAV_HDR_LEN];
  uint8 au8Dec[64];
  size_t uDecLen = 0u;
  const uint8 au8Pcm[8] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u};
  bf_voice_mp_in_st stMp;
  uint8 *pu8Body = NULL;
  size_t uBodyLen = 0u;
  char acText[256];

  /* 44B WAV header */
  ASSERT_EQ_INT(bf_voice_encode_wav_hdr(32000u, 16000u, au8Hdr), DM_OK);
  ASSERT_EQ_INT(memcmp(au8Hdr, "RIFF", 4u), 0);
  ASSERT_EQ_INT(memcmp(au8Hdr + 8u, "WAVE", 4u), 0);
  ASSERT_EQ_INT(memcmp(au8Hdr + 12u, "fmt ", 4u), 0);
  ASSERT_EQ_INT(memcmp(au8Hdr + 36u, "data", 4u), 0);
  /* chunk size = 36 + 32000 = 32036 = 0x7D24 */
  ASSERT_EQ_INT(au8Hdr[4], 0x24u);
  ASSERT_EQ_INT(au8Hdr[5], 0x7Du);
  /* sample rate = 16000 = 0x3E80 */
  ASSERT_EQ_INT(au8Hdr[24], 0x80u);
  ASSERT_EQ_INT(au8Hdr[25], 0x3Eu);
  /* odd PCM bytes rejected */
  ASSERT_EQ_INT(bf_voice_encode_wav_hdr(3u, 16000u, au8Hdr), DM_INVALID);

  /* Base64 decode */
  ASSERT_EQ_INT(bf_voice_b64_decode("SGVsbG8gV29ybGQ=", 16u, au8Dec, sizeof(au8Dec), &uDecLen),
                DM_OK);
  ASSERT_EQ_INT(uDecLen, 11u);
  ASSERT_EQ_INT(memcmp(au8Dec, "Hello World", 11u), 0);
  ASSERT_EQ_INT(bf_voice_b64_decode("!!!invalid!!!", 13u, au8Dec, sizeof(au8Dec), &uDecLen),
                DM_INVALID);
  ASSERT_EQ_INT(bf_voice_b64_decode("SGVsbG8=", 8u, au8Dec, 2u, &uDecLen), DM_OVERFLOW);

  /* Multipart build */
  memset(&stMp, 0, sizeof(stMp));
  stMp.pu8Audio = au8Pcm;
  stMp.uAudioLen = sizeof(au8Pcm);
  stMp.pcFilename = "audio.wav";
  stMp.pcMimeType = "audio/wav";
  stMp.pcModel = "sensevoice-v2\r\nX-Evil: 1";
  stMp.pcLanguage = "zh";
  stMp.pcPrompt = "技术词汇";
  stMp.pcBoundary = "----TestBound123";
  ASSERT_EQ_INT(bf_voice_build_multipart(&stMp, &pu8Body, &uBodyLen), DM_OK);
  ASSERT_TRUE((NULL != pu8Body) && (uBodyLen > 64u));
  ASSERT_TRUE(DM_TRUE == tvoice__mem_contains(pu8Body, uBodyLen, "filename=\"audio.wav\""));
  ASSERT_TRUE(DM_TRUE == tvoice__mem_contains(pu8Body, uBodyLen, "name=\"model\""));
  ASSERT_TRUE(DM_FALSE == tvoice__mem_contains(pu8Body, uBodyLen, "\r\nX-Evil:"));
  ASSERT_TRUE(DM_TRUE == tvoice__mem_contains(pu8Body, uBodyLen, "------TestBound123--\r\n"));
  dm_free_tag(pu8Body);

  /* Multipart build with empty model & language="auto" MUST omit both fields */
  memset(&stMp, 0, sizeof(stMp));
  stMp.pu8Audio = au8Pcm;
  stMp.uAudioLen = sizeof(au8Pcm);
  stMp.pcFilename = "audio.wav";
  stMp.pcMimeType = "audio/wav";
  stMp.pcModel = "";
  stMp.pcLanguage = "auto";
  stMp.pcBoundary = "----EmptyModelBound";
  ASSERT_EQ_INT(bf_voice_build_multipart(&stMp, &pu8Body, &uBodyLen), DM_OK);
  ASSERT_TRUE((NULL != pu8Body) && (uBodyLen > 32u));
  ASSERT_TRUE(DM_TRUE == tvoice__mem_contains(pu8Body, uBodyLen, "filename=\"audio.wav\""));
  ASSERT_TRUE(DM_FALSE == tvoice__mem_contains(pu8Body, uBodyLen, "name=\"model\""));
  ASSERT_TRUE(DM_FALSE == tvoice__mem_contains(pu8Body, uBodyLen, "name=\"language\""));
  dm_free_tag(pu8Body);

  /* Response parse: JSON, empty text, plain text fallback, error JSON */
  ASSERT_EQ_INT(bf_voice_parse_response("{\"text\":\"你好世界\"}", 23u, acText, sizeof(acText)),
                DM_OK);
  ASSERT_EQ_INT(strcmp(acText, "你好世界"), 0);
  ASSERT_EQ_INT(bf_voice_parse_response("{\"text\":\"\"}", 11u, acText, sizeof(acText)), DM_OK);
  ASSERT_EQ_INT(acText[0], '\0');
  ASSERT_EQ_INT(bf_voice_parse_response("  hello plain \r\n", 16u, acText, sizeof(acText)), DM_OK);
  ASSERT_EQ_INT(strcmp(acText, "hello plain"), 0);
  ASSERT_EQ_INT(bf_voice_parse_response("{\"error\":\"bad\"}", 15u, acText, sizeof(acText)), DM_IO);
  printf("[PASS] test_wav_b64_multipart_parse\n");
}

static void test_url_security_policy(void)
{
  /* Allowed http:// (loopback / RFC1918 / .local only; BF-579 drops CGNAT & .ts.net) */
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://127.0.0.1:8765/v1/audio/transcriptions"), DM_OK);
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://localhost:8765/v1/audio/transcriptions"), DM_OK);
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://[::1]:8765/v1/audio/transcriptions"), DM_OK);
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://192.168.1.10:8765/v1/audio/transcriptions"), DM_OK);
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://10.0.0.5:8765/v1/audio/transcriptions"), DM_OK);
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://172.16.1.2:8765/v1/audio/transcriptions"), DM_OK);
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://asr-box.local:8765/v1/audio/transcriptions"), DM_OK);
  /* Allowed https:// */
  ASSERT_EQ_INT(bf_voice_check_asr_url("https://api.openai.com/v1/audio/transcriptions"), DM_OK);

  /* Rejected cross-net CGNAT/.ts.net plaintext http:// (BF-579), public http:// & malformed */
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://100.64.0.10:8765/v1/audio/transcriptions"), DM_PERM);
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://100.127.255.1:8765/v1/audio/transcriptions"),
                DM_PERM);
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://gpu.tail123.ts.net:8765/v1/audio/transcriptions"),
                DM_PERM);
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://api.openai.com/v1/audio/transcriptions"), DM_PERM);
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://8.8.8.8:8765/v1/audio/transcriptions"), DM_PERM);
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://100.128.0.1:8765/v1/audio/transcriptions"), DM_PERM);
  ASSERT_EQ_INT(bf_voice_check_asr_url("ftp://127.0.0.1/v1"), DM_PERM);
  ASSERT_EQ_INT(bf_voice_check_asr_url("http://user:pass@127.0.0.1:8765/v1"), DM_INVALID);
  ASSERT_EQ_INT(bf_voice_check_asr_url("https://api.openai.com/v1\r\nX-Inject: 1"), DM_INVALID);
  ASSERT_EQ_INT(bf_voice_check_asr_url(""), DM_INVALID);
  printf("[PASS] test_url_security_policy\n");
}

static void test_format_list_newlines(void)
{
  char acOut[512];

  ASSERT_EQ_INT(bf_voice_format_list_newlines("第一，检查配置。第二，启动服务。第三，验证接口。",
                                              NULL, NULL, acOut, sizeof(acOut)),
                DM_OK);
  ASSERT_EQ_INT(strcmp(acOut, "第一，检查配置。\n第二，启动服务。\n第三，验证接口。"), 0);

  ASSERT_EQ_INT(bf_voice_format_list_newlines("首先，拉取代码；其次，运行单测；最后，提交审核。",
                                              NULL, NULL, acOut, sizeof(acOut)),
                DM_OK);
  ASSERT_EQ_INT(strcmp(acOut, "首先，拉取代码；\n其次，运行单测；\n最后，提交审核。"), 0);

  ASSERT_EQ_INT(bf_voice_format_list_newlines("1. 安装依赖 2. 编译测试 3. 打包发布", NULL, NULL,
                                              acOut, sizeof(acOut)),
                DM_OK);
  ASSERT_EQ_INT(strcmp(acOut, "1. 安装依赖\n2. 编译测试\n3. 打包发布"), 0);

  /* Negative cases: MUST NOT break 第一名 / 第二天 / 1.8 */
  ASSERT_EQ_INT(bf_voice_format_list_newlines("我获得了第一名，第二天去领奖，成绩提升1.8分。", NULL,
                                              NULL, acOut, sizeof(acOut)),
                DM_OK);
  ASSERT_EQ_INT(strcmp(acOut, "我获得了第一名，第二天去领奖，成绩提升1.8分。"), 0);
  printf("[PASS] test_format_list_newlines\n");
}

static void test_config_vault_and_limits(void)
{
  char acDir[256];
  char acDbPath[320];
  char acCfgPath[320];
  bf_svc_sec_hooks_st stSecHooks;
  bf_voice_asr_cfg_patch_st stPatch;
  bf_voice_asr_cfg_st stCfg;
  char *pcRaw = NULL;
  size_t uRawLen = 0u;
  bf_voice_asr_transcribe_req_st stTr;

  make_tmp_dir(acDir, sizeof(acDir), "cfg");
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow.db", acDir);
  (void)snprintf(acCfgPath, sizeof(acCfgPath), "%s/voice_asr.json", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ_INT(bf_test_vault_unlock(acDir), DM_OK);
  ASSERT_EQ_INT(bf_biz_voice_init(acDir), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Default config has empty acModel so local server selects its loaded model */
  ASSERT_EQ_INT(bf_voice_asr_cfg_get(&stCfg), DM_OK);
  ASSERT_EQ_INT(stCfg.acModel[0], '\0');
  ASSERT_EQ_INT(BF_VOICE_MAX_SECONDS, 120u);
  ASSERT_EQ_INT(BF_VOICE_MAX_PCM_BYTES, 3840000u);
  ASSERT_EQ_INT(BF_VOICE_MAX_AUDIO_BYTES, 4000000u);

  /* Reject public http:// in config.set */
  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.bHasEnabled = DM_TRUE;
  stPatch.bEnabled = DM_TRUE;
  stPatch.bHasEndpointUrl = DM_TRUE;
  stPatch.pcEndpointUrl = "http://api.openai.com/v1/audio/transcriptions";
  ASSERT_EQ_INT(bf_voice_asr_cfg_set(&stPatch, &stCfg), DM_PERM);

  /* Reject api_key without DM_FRAME_F_SENSITIVE */
  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.bHasEndpointUrl = DM_TRUE;
  stPatch.pcEndpointUrl = "http://127.0.0.1:8765/v1/audio/transcriptions";
  stPatch.pcApiKey = "sk-test-secret-123456";
  stPatch.u8FrameFlags = 0u;
  ASSERT_EQ_INT(bf_voice_asr_cfg_set(&stPatch, &stCfg), BF_SEC_E_SENSITIVE_REQUIRED);

  /* Accept with DM_FRAME_F_SENSITIVE, persist 0600, verify 0 plaintext in voice_asr.json */
  stPatch.bHasEnabled = DM_TRUE;
  stPatch.bEnabled = DM_TRUE;
  stPatch.bHasMode = DM_TRUE;
  stPatch.pcMode = "local";
  stPatch.bHasModel = DM_TRUE;
  stPatch.pcModel = "sensevoice-v2";
  stPatch.bHasLanguage = DM_TRUE;
  stPatch.pcLanguage = "zh";
  stPatch.bHasTimeoutMs = DM_TRUE;
  stPatch.u32TimeoutMs = 12000u;
  stPatch.u8FrameFlags = DM_FRAME_F_SENSITIVE;
  ASSERT_EQ_INT(bf_voice_asr_cfg_set(&stPatch, &stCfg), DM_OK);
  ASSERT_EQ_INT(stCfg.bEnabled, DM_TRUE);
  ASSERT_EQ_INT(stCfg.bHasApiKey, DM_TRUE);
  ASSERT_EQ_INT(strcmp(stCfg.acModel, "sensevoice-v2"), 0);

  ASSERT_EQ_INT(dm_fs_read_file(acCfgPath, 65536u, &pcRaw, &uRawLen), DM_OK);
  ASSERT_TRUE(NULL == strstr(pcRaw, "sk-test-secret-123456"));
  ASSERT_TRUE(NULL != strstr(pcRaw, "vault_voice_asr_default"));
  dm_free(pcRaw);

  /* Reload after fini + init */
  bf_biz_voice_fini();
  ASSERT_EQ_INT(bf_biz_voice_init(acDir), DM_OK);
  ASSERT_EQ_INT(bf_voice_asr_cfg_get(&stCfg), DM_OK);
  ASSERT_EQ_INT(stCfg.bEnabled, DM_TRUE);
  ASSERT_EQ_INT(stCfg.bHasApiKey, DM_TRUE);
  ASSERT_EQ_INT(stCfg.u32TimeoutMs, 12000u);

  /* >120s segment (>3.84MB PCM / >5.6MiB b64) rejected with DM_OVERFLOW */
  {
    size_t uOverB64 = BF_VOICE_MAX_B64_LEN + 64u;
    char *pcBigB64 = (char *)dm_malloc_tag(uOverB64 + 1u, DM_MEM_TAG_SCENARIO);
    ASSERT_TRUE(NULL != pcBigB64);
    memset(pcBigB64, 'A', uOverB64);
    pcBigB64[uOverB64] = '\0';
    memset(&stTr, 0, sizeof(stTr));
    stTr.pcAudioB64 = pcBigB64;
    stTr.uAudioB64Len = uOverB64;
    stTr.pcFormat = "pcm16le";
    ASSERT_EQ_INT(bf_voice_asr_transcribe(&stTr, (bf_voice_asr_transcribe_cb)(uintptr_t)1, NULL),
                  DM_OVERFLOW);
    dm_free_tag(pcBigB64);
  }
  {
    /* Exactly 120.1s PCM (3843200 bytes -> ~5.12MB b64 <= 5.6MiB, still > 3.84MB PCM) ->
     * DM_OVERFLOW */
    size_t uPcmLen = BF_VOICE_MAX_PCM_BYTES + 3200u;
    uint8 *pu8Pcm = (uint8 *)dm_calloc_tag(1u, uPcmLen, DM_MEM_TAG_SCENARIO);
    size_t uB64Cap = ((uPcmLen + 2u) / 3u) * 4u + 8u;
    char *pcB64 = (char *)dm_malloc_tag(uB64Cap, DM_MEM_TAG_SCENARIO);
    ASSERT_TRUE((NULL != pu8Pcm) && (NULL != pcB64));
    b64_encode_test(pu8Pcm, uPcmLen, pcB64, uB64Cap);
    memset(&stTr, 0, sizeof(stTr));
    stTr.pcAudioB64 = pcB64;
    stTr.uAudioB64Len = strlen(pcB64);
    stTr.pcFormat = "pcm16le";
    ASSERT_EQ_INT(bf_voice_asr_transcribe(&stTr, (bf_voice_asr_transcribe_cb)(uintptr_t)1, NULL),
                  DM_OVERFLOW);
    dm_free_tag(pcB64);
    dm_free_tag(pu8Pcm);
  }

  /* Clear API key */
  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.bClearApiKey = DM_TRUE;
  ASSERT_EQ_INT(bf_voice_asr_cfg_set(&stPatch, &stCfg), DM_OK);
  ASSERT_EQ_INT(stCfg.bHasApiKey, DM_FALSE);

  bf_biz_voice_fini();
  bf_svc_sec_fini();
  bf_test_vault_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] test_config_vault_and_limits\n");
}

/* ======================== 本机回环 Mock HTTP 端点全闭环测试 ======================== */

typedef struct mock_http_srv
{
  dm_tcp_st stListen;
  uint16 u16Port;
  const char *pcRespRaw;
  bool_t bSawAuthHeader;
  bool_t bSawWavFile;
  uint32 u32LastWavDataBytes;
  uint32 u32ReqCount;
} mock_http_srv_st;

typedef struct mock_http_conn
{
  dm_tcp_st stTcp;
  dm_write_st stWr;
  mock_http_srv_st *pstSrv;
  char *pcRx;
  size_t uRxLen;
  size_t uRxCap;
  bool_t bReplied;
} mock_http_conn_st;

static void mock__on_conn_close(dm_io dm_handle_st *pstH)
{
  mock_http_conn_st *pstC = (mock_http_conn_st *)dm_handle_get_data(pstH);
  if (NULL != pstC)
  {
    if (NULL != pstC->pcRx)
    {
      dm_free_tag(pstC->pcRx);
    }
    dm_free_tag(pstC);
  }
}

static void mock__on_write(dm_io dm_write_st *pstReq, dm_in int iStatus)
{
  mock_http_conn_st *pstC = (mock_http_conn_st *)dm_req_get_data((dm_req_st *)pstReq);
  (void)iStatus;
  if (NULL != pstC)
  {
    dm_close((dm_handle_st *)&pstC->stTcp, mock__on_conn_close);
  }
}

static void mock__on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstBuf)
{
  size_t uSz = (uSug > 16384u) ? 16384u : 4096u;
  (void)pstH;
  *pstBuf = dm_buf_init((char *)dm_malloc_tag(uSz, DM_MEM_TAG_SCENARIO), (unsigned int)uSz);
}

static void mock__on_read(dm_io dm_stream_st *pstSt, dm_in ssize_t nRead,
                          dm_in const dm_buf_st *pstBuf)
{
  mock_http_conn_st *pstC = (mock_http_conn_st *)dm_handle_get_data((dm_handle_st *)pstSt);
  if (nRead > 0)
  {
    size_t uAdd = (size_t)nRead;
    if ((pstC->uRxLen + uAdd + 1u) > pstC->uRxCap)
    {
      size_t uNewCap = (pstC->uRxCap > 0u) ? (pstC->uRxCap * 2u) : 8192u;
      while (uNewCap < (pstC->uRxLen + uAdd + 1u))
      {
        uNewCap *= 2u;
      }
      pstC->pcRx = (NULL != pstC->pcRx) ? (char *)dm_realloc_tag(pstC->pcRx, uNewCap)
                                        : (char *)dm_malloc_tag(uNewCap, DM_MEM_TAG_SCENARIO);
      pstC->uRxCap = uNewCap;
    }
    memcpy(pstC->pcRx + pstC->uRxLen, pstBuf->base, uAdd);
    pstC->uRxLen += uAdd;
    pstC->pcRx[pstC->uRxLen] = '\0';
  }
  if (NULL != pstBuf->base)
  {
    dm_free_tag(pstBuf->base);
  }
  if (nRead < 0)
  {
    if (DM_FALSE == pstC->bReplied)
    {
      dm_close((dm_handle_st *)&pstC->stTcp, mock__on_conn_close);
    }
    return;
  }
  if ((DM_FALSE == pstC->bReplied) && (NULL != pstC->pcRx))
  {
    const char *pcSep = strstr(pstC->pcRx, "\r\n\r\n");
    if (NULL != pcSep)
    {
      const char *pcCl = strstr(pstC->pcRx, "Content-Length:");
      size_t uNeed = (NULL != pcCl) ? (size_t)strtoull(pcCl + 15, NULL, 10) : 0u;
      size_t uHave = pstC->uRxLen - (size_t)((pcSep + 4) - pstC->pcRx);
      if (uHave >= uNeed)
      {
        dm_buf_st stW;
        pstC->bReplied = DM_TRUE;
        pstC->pstSrv->u32ReqCount++;
        if (NULL != strstr(pstC->pcRx, "Authorization: Bearer sk-loopback-99"))
        {
          pstC->pstSrv->bSawAuthHeader = DM_TRUE;
        }
        if ((NULL != strstr(pstC->pcRx, "audio/wav")) && (NULL != strstr(pstC->pcRx, "RIFF")))
        {
          pstC->pstSrv->bSawWavFile = DM_TRUE;
          for (size_t uI = 0u; (uI + 44u) <= pstC->uRxLen; uI++)
          {
            if ((0 == memcmp(pstC->pcRx + uI, "RIFF", 4u)) &&
                (0 == memcmp(pstC->pcRx + uI + 36u, "data", 4u)))
            {
              const uint8 *p = (const uint8 *)(pstC->pcRx + uI + 40u);
              pstC->pstSrv->u32LastWavDataBytes = ((uint32)p[0]) | ((uint32)p[1] << 8u) |
                                                  ((uint32)p[2] << 16u) | ((uint32)p[3] << 24u);
              break;
            }
          }
        }
        dm_read_stop(pstSt);
        dm_req_set_data((dm_req_st *)&pstC->stWr, pstC);
        stW = dm_buf_init((char *)(uintptr_t)pstC->pstSrv->pcRespRaw,
                          (unsigned int)strlen(pstC->pstSrv->pcRespRaw));
        (void)dm_write(&pstC->stWr, pstSt, &stW, 1u, mock__on_write);
      }
    }
  }
}

static void mock__on_accept(dm_io dm_stream_st *pstListen, dm_in int iStatus)
{
  mock_http_srv_st *pstSrv = (mock_http_srv_st *)dm_handle_get_data((dm_handle_st *)pstListen);
  mock_http_conn_st *pstC = NULL;

  if (0 != iStatus)
  {
    return;
  }
  pstC = (mock_http_conn_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstC);
  pstC->pstSrv = pstSrv;
  ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &pstC->stTcp), 0);
  dm_handle_set_data((dm_handle_st *)&pstC->stTcp, pstC);
  ASSERT_EQ_INT(dm_accept(pstListen, (dm_stream_st *)&pstC->stTcp), 0);
  ASSERT_EQ_INT(dm_read_start((dm_stream_st *)&pstC->stTcp, mock__on_alloc, mock__on_read), 0);
}

typedef struct test_wait_state
{
  int iDone;
  int iRc;
  bf_voice_asr_test_res_st stTestRes;
  bf_voice_asr_transcribe_res_st stTrRes;
} test_wait_state_st;

static void on_voice_test_cb(dm_in int iRc, dm_in const bf_voice_asr_test_res_st *pstRes,
                             dm_io void *pvUser)
{
  test_wait_state_st *pstW = (test_wait_state_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stTestRes = *pstRes;
  }
  pstW->iDone = 1;
}

static void on_voice_tr_cb(dm_in int iRc, dm_in const bf_voice_asr_transcribe_res_st *pstRes,
                           dm_io void *pvUser)
{
  test_wait_state_st *pstW = (test_wait_state_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stTrRes = *pstRes;
  }
  pstW->iDone = 1;
}

static void run_loop_until(dm_in const int *piDone)
{
  uint64 u64Deadline = dm_hrtime() + (5ULL * 1000ULL * 1000ULL * 1000ULL);
  while ((0 == *piDone) && (dm_hrtime() < u64Deadline))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  ASSERT_EQ_INT(*piDone, 1);
}

static void test_mock_http_loopback_e2e(void)
{
  char acDir[256];
  char acDbPath[320];
  char acUrl[128];
  bf_svc_sec_hooks_st stSecHooks;
  mock_http_srv_st stSrv;
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iNameLen = (int)sizeof(stBound);
  bf_voice_asr_cfg_patch_st stPatch;
  test_wait_state_st *pstW =
      (test_wait_state_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);

  ASSERT_TRUE(NULL != pstW);
  make_tmp_dir(acDir, sizeof(acDir), "e2e");
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ_INT(bf_test_vault_unlock(acDir), DM_OK);
  ASSERT_EQ_INT(bf_biz_voice_init(acDir), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Start ephemeral loopback mock HTTP server */
  memset(&stSrv, 0, sizeof(stSrv));
  ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &stSrv.stListen), 0);
  dm_handle_set_data((dm_handle_st *)&stSrv.stListen, &stSrv);
  ASSERT_EQ_INT(dm_ip4_addr("127.0.0.1", 0, &stAddr), 0);
  ASSERT_EQ_INT(dm_tcp_bind(&stSrv.stListen, (const struct sockaddr *)&stAddr, 0u), 0);
  ASSERT_EQ_INT(dm_tcp_getsockname(&stSrv.stListen, (struct sockaddr *)&stBound, &iNameLen), 0);
  stSrv.u16Port = ntohs(((const struct sockaddr_in *)&stBound)->sin_port);
  ASSERT_EQ_INT(dm_listen((dm_stream_st *)&stSrv.stListen, 8, mock__on_accept), 0);
  (void)snprintf(acUrl, sizeof(acUrl), "http://127.0.0.1:%u/v1/audio/transcriptions",
                 (unsigned)stSrv.u16Port);

  /* Configure ASR + API Key */
  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.bHasEnabled = DM_TRUE;
  stPatch.bEnabled = DM_TRUE;
  stPatch.bHasEndpointUrl = DM_TRUE;
  stPatch.pcEndpointUrl = acUrl;
  stPatch.bHasModel = DM_TRUE;
  stPatch.pcModel = "sensevoice-v2";
  stPatch.bHasFormatBullets = DM_TRUE;
  stPatch.bFormatBullets = DM_TRUE;
  stPatch.pcApiKey = "sk-loopback-99";
  stPatch.u8FrameFlags = DM_FRAME_F_SENSITIVE;
  ASSERT_EQ_INT(bf_voice_asr_cfg_set(&stPatch, NULL), DM_OK);

  /* 1) voice.asr.test */
  stSrv.pcRespRaw = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                    "Content-Length: 11\r\nConnection: close\r\n\r\n{\"text\":\"\"}";
  memset(pstW, 0, sizeof(*pstW));
  ASSERT_EQ_INT(bf_voice_asr_test(NULL, on_voice_test_cb, pstW), DM_OK);
  run_loop_until(&pstW->iDone);
  ASSERT_EQ_INT(pstW->iRc, DM_OK);
  ASSERT_EQ_INT(pstW->stTestRes.bOk, DM_TRUE);
  ASSERT_EQ_INT(pstW->stTestRes.i32HttpStatus, 200);
  ASSERT_TRUE(DM_TRUE == stSrv.bSawAuthHeader);
  ASSERT_TRUE(DM_TRUE == stSrv.bSawWavFile);

  /* 2) voice.asr.transcribe with pcm16le + bullet formatting + chunked response */
  {
    uint8 au8Pcm[3200]; /* 0.1s at 16kHz 16-bit mono (1kHz tone for BF-628 adaptive VAD) */
    char acB64[4400];
    bf_voice_asr_transcribe_req_st stTr;

    for (size_t uS = 0u; uS < (sizeof(au8Pcm) / 2u); uS++)
    {
      int16 i16V = ((uS % 16u) < 8u) ? 6000 : -6000;
      au8Pcm[uS * 2u] = (uint8)(i16V & 0xFF);
      au8Pcm[(uS * 2u) + 1u] = (uint8)((i16V >> 8) & 0xFF);
    }
    b64_encode_test(au8Pcm, sizeof(au8Pcm), acB64, sizeof(acB64));
    stSrv.pcRespRaw = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                      "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                      "3b\r\n{\"text\":\"第一，打开开关。第二，检查日志。\"}\r\n0\r\n\r\n";
    memset(&stTr, 0, sizeof(stTr));
    stTr.pcAudioB64 = acB64;
    stTr.uAudioB64Len = strlen(acB64);
    stTr.pcFormat = "pcm16le";
    memset(pstW, 0, sizeof(*pstW));
    ASSERT_EQ_INT(bf_voice_asr_transcribe(&stTr, on_voice_tr_cb, pstW), DM_OK);
    run_loop_until(&pstW->iDone);
    ASSERT_EQ_INT(pstW->iRc, DM_OK);
    ASSERT_EQ_INT(pstW->stTrRes.bOk, DM_TRUE);
    ASSERT_EQ_INT(strcmp(pstW->stTrRes.acRawText, "第一，打开开关。第二，检查日志。"), 0);
    ASSERT_EQ_INT(strcmp(pstW->stTrRes.acText, "第一，打开开关。\n第二，检查日志。"), 0);
    ASSERT_EQ_INT(strcmp(pstW->stTrRes.acModel, "sensevoice-v2"), 0);
    ASSERT_EQ_INT(stSrv.u32LastWavDataBytes, (uint32)sizeof(au8Pcm));
  }

  /* 3) HTTP 302 redirect refused (DM_PERM) */
  stSrv.pcRespRaw = "HTTP/1.1 302 Found\r\nLocation: https://evil.example/\r\n"
                    "Content-Length: 0\r\nConnection: close\r\n\r\n";
  memset(pstW, 0, sizeof(*pstW));
  ASSERT_EQ_INT(bf_voice_asr_test(NULL, on_voice_test_cb, pstW), DM_OK);
  run_loop_until(&pstW->iDone);
  ASSERT_EQ_INT(pstW->stTestRes.bOk, DM_FALSE);
  ASSERT_EQ_INT(pstW->stTestRes.i32HttpStatus, 302);

  /* 4) HTTP 401 returns HTTP status + parsed JSON error string */
  stSrv.pcRespRaw = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 15\r\n"
                    "Connection: close\r\n\r\n{\"error\":\"key\"}";
  memset(pstW, 0, sizeof(*pstW));
  ASSERT_EQ_INT(bf_voice_asr_test(NULL, on_voice_test_cb, pstW), DM_OK);
  run_loop_until(&pstW->iDone);
  ASSERT_EQ_INT(pstW->stTestRes.bOk, DM_FALSE);
  ASSERT_EQ_INT(pstW->stTestRes.i32HttpStatus, 401);
  ASSERT_EQ_INT(strcmp(pstW->stTestRes.acMessage, "HTTP 401: key"), 0);

  /* 5) HTTP 400 JSON /detail extraction in voice.asr.test */
  stSrv.pcRespRaw = "HTTP/1.1 400 Bad Request\r\nContent-Type: application/json\r\n"
                    "Content-Length: 40\r\nConnection: close\r\n\r\n"
                    "{\"detail\":\"model sensevoice not loaded\"}";
  memset(pstW, 0, sizeof(*pstW));
  ASSERT_EQ_INT(bf_voice_asr_test(NULL, on_voice_test_cb, pstW), DM_OK);
  run_loop_until(&pstW->iDone);
  ASSERT_EQ_INT(pstW->stTestRes.bOk, DM_FALSE);
  ASSERT_EQ_INT(pstW->stTestRes.i32HttpStatus, 400);
  ASSERT_EQ_INT(strcmp(pstW->stTestRes.acMessage, "HTTP 400: model sensevoice not loaded"), 0);

  /* 6) >20s (25s = 800KB PCM) single-shot transcribe succeeds AND HTTP 400 /error/message surfaces
   */
  {
    size_t uLongPcmLen = 16000u * 2u * 25u; /* 25s = 800,000 bytes (> old 640KB cap) */
    uint8 *pu8LongPcm = (uint8 *)dm_calloc_tag(1u, uLongPcmLen, DM_MEM_TAG_SCENARIO);
    size_t uB64Cap = ((uLongPcmLen + 2u) / 3u) * 4u + 8u;
    char *pcLongB64 = (char *)dm_malloc_tag(uB64Cap, DM_MEM_TAG_SCENARIO);
    bf_voice_asr_transcribe_req_st stTr;

    ASSERT_TRUE((NULL != pu8LongPcm) && (NULL != pcLongB64));
    for (size_t uS = 0u; uS < 8000u; uS++)
    {
      int16 i16V = ((uS % 16u) < 8u) ? 6000 : -6000;
      pu8LongPcm[uS * 2u] = (uint8)(i16V & 0xFF);
      pu8LongPcm[(uS * 2u) + 1u] = (uint8)((i16V >> 8) & 0xFF);
    }
    b64_encode_test(pu8LongPcm, uLongPcmLen, pcLongB64, uB64Cap);

    stSrv.pcRespRaw = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                      "Content-Length: 19\r\nConnection: close\r\n\r\n{\"text\":\"long ok!\"}";
    memset(&stTr, 0, sizeof(stTr));
    stTr.pcAudioB64 = pcLongB64;
    stTr.uAudioB64Len = strlen(pcLongB64);
    stTr.pcFormat = "pcm16le";
    memset(pstW, 0, sizeof(*pstW));
    ASSERT_EQ_INT(bf_voice_asr_transcribe(&stTr, on_voice_tr_cb, pstW), DM_OK);
    run_loop_until(&pstW->iDone);
    ASSERT_EQ_INT(pstW->iRc, DM_OK);
    ASSERT_EQ_INT(pstW->stTrRes.bOk, DM_TRUE);
    ASSERT_EQ_INT(strcmp(pstW->stTrRes.acText, "long ok!"), 0);

    stSrv.pcRespRaw = "HTTP/1.1 400 Bad Request\r\nContent-Type: application/json\r\n"
                      "Content-Length: 45\r\nConnection: close\r\n\r\n"
                      "{\"error\":{\"message\":\"unsupported audio fmt\"}}";
    memset(pstW, 0, sizeof(*pstW));
    ASSERT_EQ_INT(bf_voice_asr_transcribe(&stTr, on_voice_tr_cb, pstW), DM_OK);
    run_loop_until(&pstW->iDone);
    ASSERT_EQ_INT(pstW->iRc, DM_INVALID);
    ASSERT_EQ_INT(pstW->stTrRes.bOk, DM_FALSE);
    ASSERT_EQ_INT(pstW->stTrRes.i32HttpStatus, 400);
    ASSERT_EQ_INT(strcmp(pstW->stTrRes.acErrMsg, "HTTP 400: unsupported audio fmt"), 0);

    dm_free_tag(pcLongB64);
    dm_free_tag(pu8LongPcm);
  }

  dm_close((dm_handle_st *)&stSrv.stListen, NULL);
  dm_free_tag(pstW);
  bf_biz_voice_fini();
  bf_svc_sec_fini();
  bf_test_vault_fini();
  dm_db_close();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
    dm_sleep(1u);
  }
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] test_mock_http_loopback_e2e\n");
}

static void start_mock_http_srv(dm_out mock_http_srv_st *pstSrv)
{
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iNameLen = (int)sizeof(stBound);

  memset(pstSrv, 0, sizeof(*pstSrv));
  ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &pstSrv->stListen), 0);
  dm_handle_set_data((dm_handle_st *)&pstSrv->stListen, pstSrv);
  ASSERT_EQ_INT(dm_ip4_addr("127.0.0.1", 0, &stAddr), 0);
  ASSERT_EQ_INT(dm_tcp_bind(&pstSrv->stListen, (const struct sockaddr *)&stAddr, 0u), 0);
  ASSERT_EQ_INT(dm_tcp_getsockname(&pstSrv->stListen, (struct sockaddr *)&stBound, &iNameLen), 0);
  pstSrv->u16Port = ntohs(((const struct sockaddr_in *)&stBound)->sin_port);
  ASSERT_EQ_INT(dm_listen((dm_stream_st *)&pstSrv->stListen, 8, mock__on_accept), 0);
}

static void test_bf535_hot_reload(void)
{
  char acDir[512];
  char acCfgPath[600];
  char acJson[512];
  bf_voice_asr_cfg_patch_st stPatch;
  bf_voice_asr_cfg_st stCfg;
  mock_http_srv_st stSrv1;
  mock_http_srv_st stSrv2;
  test_wait_state_st *pstW = NULL;
  uint8 au8Pcm[3200];
  char acB64[8192];
  bf_voice_asr_transcribe_req_st stTr;

  make_tmp_dir(acDir, sizeof(acDir), "bf535");
  (void)snprintf(acCfgPath, sizeof(acCfgPath), "%s/voice_asr.json", acDir);

  start_mock_http_srv(&stSrv1);
  start_mock_http_srv(&stSrv2);
  stSrv1.pcRespRaw = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: 16\r\nConnection: close\r\n\r\n{\"text\":\"srv_1\"}";
  stSrv2.pcRespRaw = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: 16\r\nConnection: close\r\n\r\n{\"text\":\"srv_2\"}";

  ASSERT_EQ_INT(bf_biz_voice_init(acDir), DM_OK);
  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.bHasEnabled = DM_TRUE;
  stPatch.bEnabled = DM_TRUE;
  stPatch.bHasEndpointUrl = DM_TRUE;
  (void)snprintf(acJson, sizeof(acJson), "http://127.0.0.1:%u/v1/audio/transcriptions",
                 (unsigned)stSrv1.u16Port);
  stPatch.pcEndpointUrl = acJson;
  stPatch.bHasLanguage = DM_TRUE;
  stPatch.pcLanguage = "zh";
  ASSERT_EQ_INT(bf_voice_asr_cfg_set(&stPatch, &stCfg), DM_OK);
  ASSERT_EQ_INT(strcmp(stCfg.acLanguage, "zh"), 0);

  /* TC-L1-32 part 1: unchanged file serves cached config cleanly */
  for (int i = 0; i < 3; i++)
  {
    ASSERT_EQ_INT(bf_voice_asr_cfg_get(&stCfg), DM_OK);
    ASSERT_EQ_INT(strcmp(stCfg.acLanguage, "zh"), 0);
  }

  /* TC-L1-31: overwrite voice_asr.json externally -> cfg_get/test/transcribe all hot-reload */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"enabled\":true,\"mode\":\"local\","
                 "\"endpoint_url\":\"http://127.0.0.1:%u/v1/audio/transcriptions\","
                 "\"model\":\"sensevoice-reloaded\",\"language\":\"en\","
                 "\"timeout_ms\":15000,\"format_bullets\":false,\"vault_ref_id\":\"\"}",
                 (unsigned)stSrv2.u16Port);
  ASSERT_EQ_INT(dm_fs_write_atomic(acCfgPath, acJson, strlen(acJson), 0600), DM_OK);

  ASSERT_EQ_INT(bf_voice_asr_cfg_get(&stCfg), DM_OK);
  ASSERT_EQ_INT(strcmp(stCfg.acLanguage, "en"), 0);
  ASSERT_EQ_INT(strcmp(stCfg.acModel, "sensevoice-reloaded"), 0);
  ASSERT_TRUE(NULL != strstr(stCfg.acEndpointUrl, "/v1/audio/transcriptions"));

  pstW = (test_wait_state_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstW);
  ASSERT_EQ_INT(bf_voice_asr_test(NULL, on_voice_test_cb, pstW), DM_OK);
  run_loop_until(&pstW->iDone);
  ASSERT_EQ_INT(pstW->stTestRes.bOk, DM_TRUE);

  for (size_t uS = 0u; uS < (sizeof(au8Pcm) / 2u); uS++)
  {
    int16 i16V = ((uS % 16u) < 8u) ? 6000 : -6000;
    au8Pcm[uS * 2u] = (uint8)(i16V & 0xFF);
    au8Pcm[(uS * 2u) + 1u] = (uint8)((i16V >> 8) & 0xFF);
  }
  b64_encode_test(au8Pcm, sizeof(au8Pcm), acB64, sizeof(acB64));
  memset(&stTr, 0, sizeof(stTr));
  stTr.pcAudioB64 = acB64;
  stTr.uAudioB64Len = strlen(acB64);
  stTr.pcFormat = "pcm16le";
  memset(pstW, 0, sizeof(*pstW));
  ASSERT_EQ_INT(bf_voice_asr_transcribe(&stTr, on_voice_tr_cb, pstW), DM_OK);
  run_loop_until(&pstW->iDone);
  ASSERT_EQ_INT(pstW->iRc, DM_OK);
  ASSERT_EQ_INT(pstW->stTrRes.bOk, DM_TRUE);
  ASSERT_EQ_INT(strcmp(pstW->stTrRes.acText, "srv_2"), 0);

  /* TC-L1-32 part 2: corrupted JSON falls back to previous valid config without crashing */
  ASSERT_EQ_INT(dm_fs_write_atomic(acCfgPath, "{broken_json", 12u, 0600), DM_OK);
  ASSERT_EQ_INT(bf_voice_asr_cfg_get(&stCfg), DM_OK);
  ASSERT_EQ_INT(strcmp(stCfg.acLanguage, "en"), 0);
  ASSERT_EQ_INT(strcmp(stCfg.acModel, "sensevoice-reloaded"), 0);

  dm_close((dm_handle_st *)&stSrv1.stListen, NULL);
  dm_close((dm_handle_st *)&stSrv2.stListen, NULL);
  dm_free_tag(pstW);
  bf_biz_voice_fini();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
    dm_sleep(1u);
  }
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] test_bf535_hot_reload\n");
}

static void test_bf880_loopback_proxy_sync_and_preservation(void)
{
  char acBase[512];
  char acGpuDir[576];
  char acPeerDir[576];
  char acDb[576];
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_voice_asr_cfg_patch_st stPatch;
  bf_voice_asr_cfg_st stCfg;
  bf__sync_entity_st *pstEnt = NULL;
  char *pcWireJson = NULL;
  bf_sync_digest_st stGpuDig;
  bf_sync_digest_st stPeerDig;

  make_tmp_dir(acBase, sizeof(acBase), "bf880");
  snprintf(acGpuDir, sizeof(acGpuDir), "%s/gpu", acBase);
  snprintf(acPeerDir, sizeof(acPeerDir), "%s/peer", acBase);
  snprintf(acDb, sizeof(acDb), "%s/sync.db", acBase);
  ASSERT_EQ_INT(DM_OK, dm_fs_mkdir_p(acGpuDir, 0700));
  ASSERT_EQ_INT(DM_OK, dm_fs_mkdir_p(acPeerDir, 0700));

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_powerpc_gpu";
  stSyncOpt.u32DebounceMs = 50u;
  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_powerpc_gpu";
  stClOpt.pcLocalName = "POWERPC";
  stClOpt.pcLocalOs = "windows";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_WORKSTATION;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(DM_OK, dm_db_open(acDb));
  ASSERT_EQ_INT(DM_OK, bf_svc_sync_init(&stSyncOpt));
  ASSERT_EQ_INT(DM_OK, bf_biz_cluster_init(&stClOpt));
  ASSERT_EQ_INT(DM_OK, bf_biz_voice_init(acGpuDir));
  dm_set_init_phase(DM_FALSE);

  memset(&stPatch, 0, sizeof(stPatch));
  stPatch.bHasEnabled = DM_TRUE;
  stPatch.bEnabled = DM_TRUE;
  stPatch.bHasMode = DM_TRUE;
  stPatch.pcMode = "local";
  stPatch.bHasEndpointUrl = DM_TRUE;
  stPatch.pcEndpointUrl = "http://127.0.0.1:8765/v1/audio/transcriptions";
  stPatch.bHasModel = DM_TRUE;
  stPatch.pcModel = "qwen3-asr-1.7b-yiwei";
  ASSERT_EQ_INT(DM_OK, bf_voice_asr_cfg_set(&stPatch, &stCfg));
  ASSERT_TRUE(0 == strcmp(stCfg.acEndpointUrl, "http://127.0.0.1:8765/v1/audio/transcriptions"));

  pstEnt = sync__find_entity("voice_asr_cfg");
  ASSERT_TRUE((NULL != pstEnt) && (NULL != pstEnt->stReg.pfSerialize) &&
              (NULL != pstEnt->stReg.pfApply) && (NULL != pstEnt->stReg.pfDigest));
  ASSERT_EQ_INT(DM_OK,
                pstEnt->stReg.pfSerialize(NULL, "default", &pcWireJson, pstEnt->stReg.pvCtx));
  ASSERT_TRUE(NULL != pcWireJson);
  ASSERT_TRUE(NULL == strstr(pcWireJson, "127.0.0.1"));
  ASSERT_TRUE(NULL != strstr(pcWireJson, "\"proxy_device_id\":\"dev_powerpc_gpu\""));
  memset(&stGpuDig, 0, sizeof(stGpuDig));
  ASSERT_EQ_INT(DM_OK, pstEnt->stReg.pfDigest(NULL, &stGpuDig, pstEnt->stReg.pvCtx));

  /* Remote peer (Mac Mini) applies wire JSON -> 0 loopback URL, proxy_device_id=dev_powerpc_gpu */
  bf_biz_voice_fini();
  ASSERT_EQ_INT(DM_OK, bf_biz_voice_init(acPeerDir));
  pstEnt = sync__find_entity("voice_asr_cfg");
  ASSERT_TRUE(NULL != pstEnt);
  ASSERT_EQ_INT(DM_OK, pstEnt->stReg.pfApply(NULL, "default", pcWireJson, pstEnt->stReg.pvCtx));
  memset(&stCfg, 0, sizeof(stCfg));
  ASSERT_EQ_INT(DM_OK, bf_voice_asr_cfg_get(&stCfg));
  ASSERT_TRUE(DM_TRUE == stCfg.bEnabled);
  ASSERT_TRUE('\0' == stCfg.acEndpointUrl[0]);
  ASSERT_TRUE(0 == strcmp(stCfg.acProxyDeviceID, "dev_powerpc_gpu"));

  /* Digests between GPU host & remote peer must converge identically (0 reconcile drift) */
  memset(&stPeerDig, 0, sizeof(stPeerDig));
  ASSERT_EQ_INT(DM_OK, pstEnt->stReg.pfDigest(NULL, &stPeerDig, pstEnt->stReg.pvCtx));
  ASSERT_EQ_INT(1, (int)stPeerDig.u32LiveCount);
  ASSERT_TRUE(0 == strcmp(stGpuDig.acSha256Hex, stPeerDig.acSha256Hex));
  if (NULL != stGpuDig.pcLiveUidsJson)
    dm_free_tag(stGpuDig.pcLiveUidsJson);
  if (NULL != stPeerDig.pcLiveUidsJson)
    dm_free_tag(stPeerDig.pcLiveUidsJson);

  /* Bare foreign 127.0.0.1 without proxy_device_id must be rejected */
  ASSERT_EQ_INT(
      DM_INVALID,
      pstEnt->stReg.pfApply(
          NULL, "default",
          "{\"enabled\":true,\"mode\":\"local\",\"endpoint_url\":\"http://127.0.0.1:8765/v1\","
          "\"proxy_device_id\":\"\",\"updated_ms\":9999999999999}",
          pstEnt->stReg.pvCtx));

  /* Round-trip wire JSON back onto GPU host preserves GPU host's local 127.0.0.1 endpoint */
  bf_biz_voice_fini();
  ASSERT_EQ_INT(DM_OK, bf_biz_voice_init(acGpuDir));
  pstEnt = sync__find_entity("voice_asr_cfg");
  ASSERT_EQ_INT(
      DM_OK,
      pstEnt->stReg.pfApply(
          NULL, "default",
          "{\"enabled\":true,\"mode\":\"local\",\"endpoint_url\":\"\",\"model\":\"qwen3-v2\","
          "\"proxy_device_id\":\"dev_powerpc_gpu\",\"proxy_policy\":\"auto_failover\","
          "\"updated_ms\":9999999999999}",
          pstEnt->stReg.pvCtx));
  memset(&stCfg, 0, sizeof(stCfg));
  ASSERT_EQ_INT(DM_OK, bf_voice_asr_cfg_get(&stCfg));
  ASSERT_TRUE(0 == strcmp(stCfg.acEndpointUrl, "http://127.0.0.1:8765/v1/audio/transcriptions"));
  ASSERT_TRUE(0 == strcmp(stCfg.acModel, "qwen3-v2"));

  dm_free_tag(pcWireJson);
  bf_biz_voice_fini();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  {
    uint32 u32D = 0u;
    for (u32D = 0u; u32D < 64u; u32D++)
    {
      if (0 == dm_run(dm_default_loop(), DM_RUN_NOWAIT))
      {
        break;
      }
      dm_sleep(2u);
    }
  }
  dm_db_close();
  (void)dm_fs_rm_rf(acBase);
  printf("[OK] test_bf880_loopback_proxy_sync_and_preservation\n");
}

int main(void)
{
  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  test_wav_b64_multipart_parse();
  test_url_security_policy();
  test_format_list_newlines();
  test_config_vault_and_limits();
  test_mock_http_loopback_e2e();
  test_bf535_hot_reload();
  test_bf880_loopback_proxy_sync_and_preservation();

  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("[OK] test_biz_voice all passed (leaked_bytes=0)\n");
  return 0;
}
