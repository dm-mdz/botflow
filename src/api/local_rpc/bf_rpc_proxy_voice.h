/**
 ******************************************************************************
 * @file    bf_rpc_proxy_voice.h
 * @brief   BF-628 跨机语音 ASR 代理路由器（5720..5723）、候选主机探活缓存、
 *          M4 Vault 0x04 密文复制与 BF-658 DFX 限频锚点内部声明。
 ******************************************************************************
 */
#ifndef BF_RPC_PROXY_VOICE_H
#define BF_RPC_PROXY_VOICE_H

#include "bf_rpc_priv.h"
#include "biz/voice/bf_biz_voice_asr.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_VOICE_PROXY_MAX_FRAME_REQ (960u * 1024u)

bool_t bf__rpc_proxy_voice_try(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                               dm_out int *piRcOut);

void bf__rpc_proxy_voice_append_cfg_meta(dm_io bf_jbuf_st *pstB,
                                         dm_in const bf_voice_asr_cfg_st *pstCfg,
                                         dm_in bool_t bIsPeerReq);

void bf__rpc_proxy_voice_replicate_vault(dm_in uint32 u32LinkID, dm_in uint8 u8Flags,
                                         dm_in const char *pcApiKeyOpt, dm_in bool_t bClearApiKey);

void bf__rpc_proxy_voice_invalidate_cache(void);
void bf__rpc_proxy_voice_on_peer_lost(dm_in const char *pcPeerID);
void bf__rpc_proxy_voice_fini(void);

/* BF-658 DFX 结构化语音锚点（仅非热路径/限频输出，严禁打印音频/转写文本/密钥） */
void bf__rpc_voice_dfx_note_fail(dm_in int iRc, dm_in int32 i32HttpStatus, dm_in int64 i64Ms,
                                 dm_in const char *pcDevID, dm_in bool_t bFailoverUsed);
void bf__rpc_voice_dfx_note_done(dm_in int64 i64Ms, dm_in const char *pcDevID,
                                 dm_in bool_t bFailoverUsed, dm_in const char *pcFromDev);

/* 供 bf_rpc_proxy_voice.c 在本机回退尝试时直调本机 5722/5723 分发器 */
int bf__rpc_voice_exec_local_raw(dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                 dm_in size_t uReqLen, dm_in bf_api_rpc_done_cb pfDone,
                                 dm_io void *pvUser);

#ifdef __cplusplus
}
#endif

#endif /* BF_RPC_PROXY_VOICE_H */
