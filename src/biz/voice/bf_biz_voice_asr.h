/**
 ******************************************************************************
 * @file    bf_biz_voice_asr.h
 * @brief   BF-500 语音转写代理公开契约（OpenAI 兼容 ASR 转发、44B WAV + multipart、
 *          M4 Vault 存密与确定性口语分点换行规整；0 音频驱动依赖、0 OS 宏）。
 ******************************************************************************
 */
#ifndef BF_BIZ_VOICE_ASR_H
#define BF_BIZ_VOICE_ASR_H

#include <dm/errno.h>
#include <dm/type.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_VOICE_URL_CAP 512u
#define BF_VOICE_MODEL_CAP 128u
#define BF_VOICE_LANG_CAP 32u
#define BF_VOICE_MODE_CAP 16u
#define BF_VOICE_REF_CAP 65u
#define BF_VOICE_WAV_HDR_LEN 44u
#define BF_VOICE_SAMPLE_RATE 16000u
#define BF_VOICE_MAX_SECONDS 120u
#define BF_VOICE_MAX_PCM_BYTES (BF_VOICE_SAMPLE_RATE * 2u * BF_VOICE_MAX_SECONDS)
#define BF_VOICE_MIN_PCM_BYTES (BF_VOICE_SAMPLE_RATE * 2u / 10u)
#define BF_VOICE_MAX_AUDIO_BYTES (BF_VOICE_MAX_PCM_BYTES + 160000u)
#define BF_VOICE_MAX_B64_LEN (5600u * 1024u)
#define BF_VOICE_TIMEOUT_DEFAULT_MS 15000u
#define BF_VOICE_TIMEOUT_MIN_MS 1000u
#define BF_VOICE_TIMEOUT_MAX_MS 60000u
#define BF_VOICE_TEXT_CAP (64u * 1024u)
#define BF_VOICE_VAULT_REF_DEFAULT "vault_voice_asr_default"
#define BF_VOICE_DEV_ID_CAP 64u
#define BF_VOICE_POLICY_CAP 24u
#define BF_VOICE_FALLBACK_MAX 8u
#define BF_VOICE_POLICY_AUTO_FAILOVER "auto_failover"
#define BF_VOICE_POLICY_PINNED "pinned"
#define BF_VOICE_MIC_CAP 128u
#define BF_VOICE_PAUSE_SHORT_DEFAULT_MS 1400u
#define BF_VOICE_PAUSE_LONG_DEFAULT_MS 1200u
#define BF_VOICE_SNR_ON_DEFAULT_DB 8.5f
#define BF_VOICE_SNR_OFF_DEFAULT_DB 4.5f

typedef struct bf_voice_asr_cfg
{
  bool_t bEnabled;
  char acMode[BF_VOICE_MODE_CAP];
  char acEndpointUrl[BF_VOICE_URL_CAP];
  char acModel[BF_VOICE_MODEL_CAP];
  char acLanguage[BF_VOICE_LANG_CAP];
  char acVaultRefID[BF_VOICE_REF_CAP];
  bool_t bHasApiKey;
  uint32 u32TimeoutMs;
  bool_t bFormatBullets;
  char acPreferredMic[BF_VOICE_MIC_CAP];
  uint32 u32PauseShortMs;
  uint32 u32PauseLongMs;
  float fSnrOnDb;
  float fSnrOffDb;
  char acProxyDeviceID[BF_VOICE_DEV_ID_CAP];
  char acProxyPolicy[BF_VOICE_POLICY_CAP];
  char aacFallbackDeviceIDs[BF_VOICE_FALLBACK_MAX][BF_VOICE_DEV_ID_CAP];
  uint32 u32FallbackCount;
  int64 i64UpdatedMs;
} bf_voice_asr_cfg_st;

typedef struct bf_voice_asr_cfg_patch
{
  bool_t bHasEnabled;
  bool_t bEnabled;
  bool_t bHasMode;
  const char *pcMode;
  bool_t bHasEndpointUrl;
  const char *pcEndpointUrl;
  bool_t bHasModel;
  const char *pcModel;
  bool_t bHasLanguage;
  const char *pcLanguage;
  bool_t bHasTimeoutMs;
  uint32 u32TimeoutMs;
  bool_t bHasFormatBullets;
  bool_t bFormatBullets;
  bool_t bHasPreferredMic;
  const char *pcPreferredMic;
  bool_t bHasPauseShortMs;
  uint32 u32PauseShortMs;
  bool_t bHasPauseLongMs;
  uint32 u32PauseLongMs;
  bool_t bHasSnrOnDb;
  float fSnrOnDb;
  bool_t bHasSnrOffDb;
  float fSnrOffDb;
  bool_t bHasProxyDeviceID;
  const char *pcProxyDeviceID;
  bool_t bHasProxyPolicy;
  const char *pcProxyPolicy;
  bool_t bHasFallbackDeviceIDs;
  const char *apcFallbackDeviceIDs[BF_VOICE_FALLBACK_MAX];
  uint32 u32FallbackCount;
  bool_t bClearApiKey;
  const char *pcApiKey;
  uint8 u8FrameFlags;
} bf_voice_asr_cfg_patch_st;

typedef struct bf_voice_asr_test_req
{
  const char *pcEndpointUrlOpt;
  const char *pcModelOpt;
  const char *pcLanguageOpt;
  uint32 u32TimeoutMsOpt;
} bf_voice_asr_test_req_st;

typedef struct bf_voice_asr_test_res
{
  bool_t bOk;
  int32 i32HttpStatus;
  int64 i64LatencyMs;
  char acMessage[256];
} bf_voice_asr_test_res_st;

typedef struct bf_voice_asr_transcribe_req
{
  const char *pcAudioB64;
  size_t uAudioB64Len;
  const char *pcFormat;
  uint32 u32SampleRate;
  const char *pcLanguageOpt;
  const char *pcPromptOpt;
  const char *pcEndpointUrlOpt;
  bool_t bHasFormatBullets;
  bool_t bFormatBullets;
} bf_voice_asr_transcribe_req_st;

typedef struct bf_voice_asr_transcribe_res
{
  bool_t bOk;
  bool_t bSkippedSilence;
  int32 i32HttpStatus;
  int64 i64LatencyMs;
  char acModel[BF_VOICE_MODEL_CAP];
  char acRawText[BF_VOICE_TEXT_CAP];
  char acText[BF_VOICE_TEXT_CAP];
  char acErrMsg[256];
} bf_voice_asr_transcribe_res_st;

typedef struct bf_voice_mp_in
{
  const uint8 *pu8Audio;
  size_t uAudioLen;
  const char *pcFilename;
  const char *pcMimeType;
  const char *pcModel;
  const char *pcLanguage;
  const char *pcPrompt;
  const char *pcBoundary;
} bf_voice_mp_in_st;

typedef void (*bf_voice_asr_test_cb)(dm_in int iRc, dm_in const bf_voice_asr_test_res_st *pstRes,
                                     dm_io void *pvUser);
typedef void (*bf_voice_asr_transcribe_cb)(dm_in int iRc,
                                           dm_in const bf_voice_asr_transcribe_res_st *pstRes,
                                           dm_io void *pvUser);

int bf_biz_voice_init(dm_in const char *pcDataDir);
void bf_biz_voice_fini(void);
int bf_biz_voice_sync_register(void);

int bf_voice_asr_cfg_get(dm_out bf_voice_asr_cfg_st *pstOut);
int bf_voice_asr_cfg_set(dm_in const bf_voice_asr_cfg_patch_st *pstPatch,
                         dm_out bf_voice_asr_cfg_st *pstOut);
int bf_voice_asr_vault_replica_apply(dm_in uint8 u8FrameFlags, dm_in const char *pcApiKeyOpt,
                                     dm_in bool_t bClearApiKey,
                                     dm_out bf_voice_asr_cfg_st *pstOutOpt);
int bf_voice_asr_http_status_to_rc(dm_in int32 i32HttpStatus);
void bf_voice_asr_local_ready_get(dm_out bool_t *pbReadyOut, dm_out int64 *pi64CheckedMsOut);

typedef struct bf_voice_asr_pcm_req
{
  const int16 *pi16Samples;
  size_t uSampleCount;
  uint32 u32SampleRate;
  const char *pcLanguageOpt;
  const char *pcPromptOpt;
  const char *pcEndpointUrlOpt;
  bool_t bHasFormatBullets;
  bool_t bFormatBullets;
} bf_voice_asr_pcm_req_st;

int bf_voice_asr_test(dm_in const bf_voice_asr_test_req_st *pstReq,
                      dm_in bf_voice_asr_test_cb pfDone, dm_io void *pvUser);
int bf_voice_asr_transcribe(dm_in const bf_voice_asr_transcribe_req_st *pstReq,
                            dm_in bf_voice_asr_transcribe_cb pfDone, dm_io void *pvUser);
int bf_voice_asr_transcribe_pcm(dm_in const bf_voice_asr_pcm_req_st *pstReq,
                                dm_in bf_voice_asr_transcribe_cb pfDone, dm_io void *pvUser);

/* 纯确定性编解码/校验/规整原语（生产路径直用，单测可直测） */
int bf_voice_check_asr_url(dm_in const char *pcUrl);
int bf_voice_encode_wav_hdr(dm_in size_t uPcmBytes, dm_in uint32 u32SampleRate,
                            dm_out uint8 au8Hdr[BF_VOICE_WAV_HDR_LEN]);
int bf_voice_b64_decode(dm_in const char *pcB64, dm_in size_t uB64Len, dm_out uint8 *pu8Out,
                        dm_in size_t uOutCap, dm_out size_t *puOutLen);
int bf_voice_build_multipart(dm_in const bf_voice_mp_in_st *pstIn, dm_out uint8 **ppu8BodyOut,
                             dm_out size_t *puBodyLenOut);
int bf_voice_parse_response(dm_in const char *pcResp, dm_in size_t uRespLen, dm_out char *pcTextOut,
                            dm_in size_t uTextCap);
int bf_voice_format_list_newlines(dm_in const char *pcIn, dm_io bool_t *pbInList,
                                  dm_io uint8 *pu8LastOrd, dm_out char *pcOut, dm_in size_t uCap);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_VOICE_ASR_H */
