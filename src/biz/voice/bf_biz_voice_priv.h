/**
 ******************************************************************************
 * @file    bf_biz_voice_priv.h
 * @brief   BF-500 语音 ASR 代理内部共享声明（纯 DM 异步出站 HTTP/HTTPS 客户端接口）。
 ******************************************************************************
 */
#ifndef BF_BIZ_VOICE_PRIV_H
#define BF_BIZ_VOICE_PRIV_H

#include "bf_biz_voice_asr.h"
#include "svc/audio/bf_svc_audio_vad.h"

#include <dm.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_VOICE_HTTP_MAX_INFLIGHT 4u
#define BF_VOICE_HTTP_RESP_MAX (256u * 1024u)
#define BF_VOICE_TOPIC_TOOL_STATE 11u

typedef struct bf_voice_pool_stats
{
  uint32 u32IdleCount;
  uint64 u64Hits;
  uint64 u64Misses;
  uint64 u64StaleRetries;
  uint64 u64Evictions;
} bf_voice_pool_stats_st;

dm_tcp_st *bf_voice_pool_take(dm_in const char *pcHost, dm_in uint16 u16Port);
void bf_voice_pool_put(dm_in const char *pcHost, dm_in uint16 u16Port, dm_io dm_tcp_st *pstTcp);
void bf_voice_pool_note_stale_retry(void);
void bf_voice_pool_stats_get(dm_out bf_voice_pool_stats_st *pstOut);
void bf_voice_pool_fini(void);
bool_t bf_voice_http_rx_frame_ready(dm_in const char *pcBuf, dm_in size_t uLen,
                                    dm_out bool_t *pbCanKeepAlive);

typedef struct bf_voice_http_req
{
  const char *pcUrl;
  const char *pcBearerOpt;
  const char *pcContentType;
  const uint8 *pu8Body;
  size_t uBodyLen;
  uint32 u32TimeoutMs;
} bf_voice_http_req_st;

typedef void (*bf_voice_http_done_cb)(dm_in int iRc, dm_in int32 i32HttpStatus,
                                      dm_in const char *pcBody, dm_in size_t uBodyLen,
                                      dm_in const char *pcErrMsg, dm_io void *pvUser);

int bf_voice_http_post(dm_in const bf_voice_http_req_st *pstReq, dm_in bf_voice_http_done_cb pfDone,
                       dm_io void *pvUser);
void bf_voice_http_fini(void);

/* BF-628: M3 voice_asr_cfg 非敏感配置同步与配置持久化共享原语 */
uint32 bf_voice__clamp_timeout(dm_in uint32 u32Ms);
bool_t bf_voice__policy_is_valid(dm_in const char *pcPol);
void bf_voice__cfg_defaults(dm_out bf_voice_asr_cfg_st *pstCfg);
void bf_voice__append_fallback_dedup(dm_io bf_voice_asr_cfg_st *pstCfg, dm_in const char *pcDevID);
int bf_voice__cfg_load_file_raw(dm_in const char *pcPath, dm_out bf_voice_asr_cfg_st *pstOut);
int bf_voice__cfg_save_file_raw(dm_in const char *pcPath, dm_in const bf_voice_asr_cfg_st *pstCfg);
int bf_voice__cfg_snapshot_for_sync(dm_out bf_voice_asr_cfg_st *pstOut);
int bf_voice__cfg_apply_remote_sync(dm_in const bf_voice_asr_cfg_st *pstRemote,
                                    dm_out bool_t *pbAppliedOut);
void bf_voice__sync_notify_changed(dm_in const bf_voice_asr_cfg_st *pstCfg);
void bf_voice__sync_emit_cfg_updated(dm_in const bf_voice_asr_cfg_st *pstCfg);
void bf_voice__sync_fini(void);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_VOICE_PRIV_H */
