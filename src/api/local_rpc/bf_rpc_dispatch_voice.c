/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_voice.c
 * @brief   L4 Local RPC 分发器：voice.asr.*(5720..5723) 与 catalog.hidden_models.set(7938)。
 *          - 5721 强制 DM_FRAME_F_SENSITIVE + dm_json_read_sensitive + dm_mem_zeroize；
 *          - 7938 持久化隐藏模型键并触发跨端同步与目录推送。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.voice"

#include "bf_rpc_priv.h"
#include "bf_rpc_proxy_voice.h"
#include "biz/voice/bf_biz_voice_asr.h"
#include "svc/catalog/bf_svc_catalog.h"

#include <dm/frame.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define BF_RPC_VOICE_KEY_STACK_CAP 512u
#define BF_RPC_VOICE_TRANSCRIBE_JSON_MAX (8u * 1024u * 1024u)

typedef int (*bf__voice_rpc_fn)(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);

typedef struct bf__voice_rpc_ent
{
  uint32 u32LinkID;
  bf__voice_rpc_fn pfFn;
} bf__voice_rpc_ent_st;

static bool_t g_bRpcVoiceInited = DM_FALSE;

static bool_t bf__rpc_top_key_is_array(dm_in const char *pcJson, dm_in size_t uLen,
                                       dm_in const char *pcKey);

static void bf__rpc_voice_ensure_init(void)
{
  if (DM_FALSE == g_bRpcVoiceInited)
  {
    (void)bf_biz_voice_init(('\0' != g_stLocalRpc.acDataDir[0]) ? g_stLocalRpc.acDataDir : NULL);
    g_bRpcVoiceInited = DM_TRUE;
  }
}

static void bf__rpc_voice_emit_cfg(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                   dm_in const bf_voice_asr_cfg_st *pstCfg, dm_in bool_t bIsPeerReq)
{
  bf_jbuf_st stB;

  bf__jbuf_init(&stB, 768u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "enabled", pstCfg->bEnabled);
  bf__jbuf_kv_str(&stB, DM_TRUE, "mode", pstCfg->acMode);
  bf__jbuf_kv_str(&stB, DM_TRUE, "endpoint_url", pstCfg->acEndpointUrl);
  bf__jbuf_kv_str(&stB, DM_TRUE, "model", pstCfg->acModel);
  bf__jbuf_kv_str(&stB, DM_TRUE, "language", pstCfg->acLanguage);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "has_api_key", pstCfg->bHasApiKey);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "timeout_ms", (uint64)pstCfg->u32TimeoutMs);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "format_bullets", pstCfg->bFormatBullets);
  bf__rpc_proxy_voice_append_cfg_meta(&stB, pstCfg, bIsPeerReq);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
}

/* 5720 voice.asr.config.get */
static int bf__rpc_h_voice_asr_config_get(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                          dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_voice_asr_cfg_st stCfg;
  bool_t bIsPeer = (0u != (u32Role & DM_ROLE_PEER)) ? DM_TRUE : DM_FALSE;
  int iRc = DM_OK;

  (void)u8Flags;
  (void)pcReqJson;
  (void)uReqLen;

  bf__rpc_voice_ensure_init();
  memset(&stCfg, 0, sizeof(stCfg));
  iRc = bf_voice_asr_cfg_get(&stCfg);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, "failed to load voice asr config");
    return iRc;
  }
  bf__rpc_voice_emit_cfg(pfDone, pvUser, &stCfg, bIsPeer);
  return DM_OK;
}

static int bf__rpc_voice_parse_fallbacks(dm_in const dm_json_val_t *pstRoot,
                                         dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                         dm_io bf_voice_asr_cfg_patch_st *pstPatch)
{
  uint32 u32I = 0u;

  if ((NULL == pcReqJson) || (0u == uReqLen) ||
      (DM_FALSE == bf__rpc_top_key_is_array(pcReqJson, uReqLen, "fallback_device_ids")))
  {
    return DM_OK;
  }
  pstPatch->bHasFallbackDeviceIDs = DM_TRUE;
  pstPatch->u32FallbackCount = 0u;
  for (u32I = 0u; u32I < BF_VOICE_FALLBACK_MAX; u32I++)
  {
    char acPtr[40];
    const char *pcVal = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/fallback_device_ids/%u", (unsigned)u32I);
    pcVal = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcVal)
    {
      if (DM_TRUE == bf__json_has_key(pstRoot, acPtr))
      {
        return DM_INVALID;
      }
      break;
    }
    pstPatch->apcFallbackDeviceIDs[pstPatch->u32FallbackCount++] = pcVal;
  }
  return DM_OK;
}

/* 5721 voice.asr.config.set (SENSITIVE: BF-ARCH-06 强制 0x04 + dm_json_read_sensitive) */
static int bf__rpc_h_voice_asr_config_set(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                          dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  int iRc = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  bf_voice_asr_cfg_patch_st stPatch;
  bf_voice_asr_cfg_st stOut;
  char acApiKey[BF_RPC_VOICE_KEY_STACK_CAP];
  const char *pcKeyRaw = NULL;
  bool_t bIsPeer = (0u != (u32Role & DM_ROLE_PEER)) ? DM_TRUE : DM_FALSE;

  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "sensitive flag required");
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  pstDoc =
      dm_json_read_sensitive(((NULL != pcReqJson) && (uReqLen > 0u)) ? pcReqJson : "{}",
                             ((NULL != pcReqJson) && (uReqLen > 0u)) ? uReqLen : 2u, 16384u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }

  bf__rpc_voice_ensure_init();
  pstRoot = dm_json_doc_root(pstDoc);
  memset(&stPatch, 0, sizeof(stPatch));
  memset(&stOut, 0, sizeof(stOut));
  memset(acApiKey, 0, sizeof(acApiKey));

  stPatch.u8FrameFlags = u8Flags;
  stPatch.bClearApiKey = dm_json_bool(pstRoot, "/clear_api_key", DM_FALSE);
  pcKeyRaw = dm_json_str(pstRoot, "/api_key", NULL);
  if ((NULL != pcKeyRaw) && ('\0' != pcKeyRaw[0]))
  {
    (void)snprintf(acApiKey, sizeof(acApiKey), "%s", pcKeyRaw);
    stPatch.pcApiKey = acApiKey;
  }

  /* BF-628 P1-2A 防环门禁：peer Vault 密文复制帧仅写本机 Vault 与 acVaultRefID，绝不再广播 */
  if ((DM_TRUE == bIsPeer) && (DM_TRUE == dm_json_bool(pstRoot, "/_bf_vault_replica", DM_FALSE)))
  {
    bf_jbuf_st stRep;
    iRc = bf_voice_asr_vault_replica_apply(u8Flags, stPatch.pcApiKey, stPatch.bClearApiKey, &stOut);
    dm_mem_zeroize(acApiKey, sizeof(acApiKey));
    dm_json_doc_free(pstDoc);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, "voice vault replica failed");
      return iRc;
    }
    bf__jbuf_init(&stRep, 96u);
    bf__jbuf_append(&stRep, "{\"ok\":true");
    bf__jbuf_kv_bool(&stRep, DM_TRUE, "has_api_key", stOut.bHasApiKey);
    bf__jbuf_append(&stRep, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stRep);
    return DM_OK;
  }

  if (DM_TRUE == bf__json_has_bool(pstRoot, "/enabled"))
  {
    stPatch.bHasEnabled = DM_TRUE;
    stPatch.bEnabled = dm_json_bool(pstRoot, "/enabled", DM_FALSE);
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/mode"))
  {
    stPatch.bHasMode = DM_TRUE;
    stPatch.pcMode = dm_json_str(pstRoot, "/mode", "local");
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/endpoint_url"))
  {
    stPatch.bHasEndpointUrl = DM_TRUE;
    stPatch.pcEndpointUrl = dm_json_str(pstRoot, "/endpoint_url", "");
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/model"))
  {
    stPatch.bHasModel = DM_TRUE;
    stPatch.pcModel = dm_json_str(pstRoot, "/model", "");
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/language"))
  {
    stPatch.bHasLanguage = DM_TRUE;
    stPatch.pcLanguage = dm_json_str(pstRoot, "/language", "");
  }
  if (DM_TRUE == bf__json_has_u64(pstRoot, "/timeout_ms"))
  {
    stPatch.bHasTimeoutMs = DM_TRUE;
    stPatch.u32TimeoutMs = (uint32)dm_json_u64(pstRoot, "/timeout_ms", BF_VOICE_TIMEOUT_DEFAULT_MS);
  }
  if (DM_TRUE == bf__json_has_bool(pstRoot, "/format_bullets"))
  {
    stPatch.bHasFormatBullets = DM_TRUE;
    stPatch.bFormatBullets = dm_json_bool(pstRoot, "/format_bullets", DM_TRUE);
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/proxy_device_id"))
  {
    stPatch.bHasProxyDeviceID = DM_TRUE;
    stPatch.pcProxyDeviceID = dm_json_str(pstRoot, "/proxy_device_id", "");
  }
  if (DM_TRUE == bf__json_has_str(pstRoot, "/proxy_policy"))
  {
    stPatch.bHasProxyPolicy = DM_TRUE;
    stPatch.pcProxyPolicy = dm_json_str(pstRoot, "/proxy_policy", BF_VOICE_POLICY_AUTO_FAILOVER);
  }
  iRc = bf__rpc_voice_parse_fallbacks(pstRoot, pcReqJson, uReqLen, &stPatch);
  if (DM_OK == iRc)
  {
    iRc = bf_voice_asr_cfg_set(&stPatch, &stOut);
  }
  if ((DM_OK == iRc) && ((DM_TRUE == stPatch.bClearApiKey) || ('\0' != acApiKey[0])))
  {
    bf__rpc_proxy_voice_replicate_vault(BF_RPC_VOICE_ASR_CONFIG_SET, u8Flags, acApiKey,
                                        stPatch.bClearApiKey);
  }
  dm_mem_zeroize(acApiKey, sizeof(acApiKey));
  dm_json_doc_free(pstDoc);

  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc,
                     (DM_PERM == iRc) ? "public ASR endpoint must use https://"
                                      : "invalid voice asr config");
    return iRc;
  }
  bf__rpc_proxy_voice_invalidate_cache();
  bf__rpc_voice_emit_cfg(pfDone, pvUser, &stOut, bIsPeer);
  return DM_OK;
}

static void bf__rpc_on_voice_test_done(dm_in int iRc, dm_in const bf_voice_asr_test_res_st *pstRes,
                                       dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bool_t bIsPeer = (0 != pstW->i64Aux1) ? DM_TRUE : DM_FALSE;
  int iOutRc = DM_OK;
  bf_jbuf_st stB;

  if (NULL == pstRes)
  {
    iOutRc = (DM_OK != iRc) ? iRc : DM_IO;
    if (DM_FALSE == bIsPeer)
    {
      bf__rpc_voice_dfx_note_fail(iOutRc, 0, 0, g_stLocalRpc.acLocalDeviceID, DM_FALSE);
    }
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iOutRc, "voice asr test failed");
    dm_free_tag(pstW);
    return;
  }
  iOutRc = (DM_TRUE == pstRes->bOk) ? DM_OK : ((DM_OK != iRc) ? iRc : DM_IO);
  if (DM_FALSE == bIsPeer)
  {
    if (DM_OK == iOutRc)
    {
      bf__rpc_voice_dfx_note_done(pstRes->i64LatencyMs, g_stLocalRpc.acLocalDeviceID, DM_FALSE, "");
    }
    else
    {
      bf__rpc_voice_dfx_note_fail(iOutRc, pstRes->i32HttpStatus, pstRes->i64LatencyMs,
                                  g_stLocalRpc.acLocalDeviceID, DM_FALSE);
    }
  }
  bf__jbuf_init(&stB, 320u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", pstRes->bOk);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "http_status", (int64)pstRes->i32HttpStatus);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "latency_ms", pstRes->i64LatencyMs);
  bf__jbuf_kv_str(&stB, DM_TRUE, "message", pstRes->acMessage);
  if (DM_FALSE == bIsPeer)
  {
    bf__jbuf_kv_str(&stB, DM_TRUE, "executed_on_device_id", g_stLocalRpc.acLocalDeviceID);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "failover_used", DM_FALSE);
    bf__jbuf_kv_str(&stB, DM_TRUE, "failover_from_device_id", "");
  }
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, iOutRc, &stB);
  dm_free_tag(pstW);
}

/* 5722 voice.asr.test */
static int bf__rpc_h_voice_asr_test(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                    dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  int iRc = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  bf_voice_asr_test_req_st stReq;
  bf__rpc_async_wrap_st *pstW = NULL;

  (void)u8Flags;
  pstDoc = bf__rpc_parse_json(pcReqJson, uReqLen, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iErr, "invalid json");
    return iErr;
  }
  bf__rpc_voice_ensure_init();
  pstRoot = dm_json_doc_root(pstDoc);
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcEndpointUrlOpt = dm_json_str(pstRoot, "/endpoint_url", NULL);
  stReq.pcModelOpt = dm_json_str(pstRoot, "/model", NULL);
  stReq.pcLanguageOpt = dm_json_str(pstRoot, "/language", NULL);
  stReq.u32TimeoutMsOpt = (uint32)dm_json_u64(pstRoot, "/timeout_ms", 0u);

  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  pstW->i64Aux1 = (0u != (u32Role & DM_ROLE_PEER)) ? 1 : 0;

  iRc = bf_voice_asr_test(&stReq, bf__rpc_on_voice_test_done, pstW);
  dm_json_doc_free(pstDoc);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc,
                     (DM_PERM == iRc) ? "public ASR endpoint must use https://"
                                      : "voice asr test submit failed");
    return iRc;
  }
  return DM_OK;
}

static void bf__rpc_voice_emit_tr_err(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                      dm_in int iErr, dm_in int32 i32HttpStatus,
                                      dm_in const char *pcMsg, dm_in bool_t bIsPeer)
{
  bf_jbuf_st stB;
  const char *pcName = dm_errno_str(iErr);

  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{\"ok\":false");
  bf__jbuf_kv_i64(&stB, DM_TRUE, "http_status", (int64)i32HttpStatus);
  if (DM_FALSE == bIsPeer)
  {
    bf__jbuf_kv_str(&stB, DM_TRUE, "executed_on_device_id", g_stLocalRpc.acLocalDeviceID);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "failover_used", DM_FALSE);
    bf__jbuf_kv_str(&stB, DM_TRUE, "failover_from_device_id", "");
  }
  bf__jbuf_append(&stB, ",\"error\":{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "code", (int64)iErr);
  bf__jbuf_kv_str(&stB, DM_TRUE, "name", (NULL != pcName) ? pcName : "ERROR");
  bf__jbuf_kv_str(&stB, DM_TRUE, "message",
                  (NULL != pcMsg) ? pcMsg : "voice asr transcribe failed");
  bf__jbuf_append(&stB, "}}");
  bf__rpc_emit_jbuf(pfDone, pvUser, iErr, &stB);
}

static void bf__rpc_on_voice_transcribe_done(dm_in int iRc,
                                             dm_in const bf_voice_asr_transcribe_res_st *pstRes,
                                             dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bool_t bIsPeer = (0 != pstW->i64Aux1) ? DM_TRUE : DM_FALSE;
  bf_jbuf_st stB;

  if ((DM_OK != iRc) || (NULL == pstRes) || (DM_FALSE == pstRes->bOk))
  {
    int iOutRc = (DM_OK != iRc) ? iRc : DM_IO;
    int32 i32Http = (NULL != pstRes) ? pstRes->i32HttpStatus : 0;
    int64 i64Ms = (NULL != pstRes) ? pstRes->i64LatencyMs : 0;
    const char *pcMsg = ((NULL != pstRes) && ('\0' != pstRes->acErrMsg[0]))
                            ? pstRes->acErrMsg
                            : "voice asr transcribe failed";
    if (DM_FALSE == bIsPeer)
    {
      bf__rpc_voice_dfx_note_fail(iOutRc, i32Http, i64Ms, g_stLocalRpc.acLocalDeviceID, DM_FALSE);
    }
    bf__rpc_voice_emit_tr_err(pstW->pfDone, pstW->pvUser, iOutRc, i32Http, pcMsg, bIsPeer);
    dm_free_tag(pstW);
    return;
  }
  if (DM_FALSE == bIsPeer)
  {
    bf__rpc_voice_dfx_note_done(pstRes->i64LatencyMs, g_stLocalRpc.acLocalDeviceID, DM_FALSE, "");
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "text", pstRes->acText);
  bf__jbuf_kv_str(&stB, DM_TRUE, "raw_text", pstRes->acRawText);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "latency_ms", pstRes->i64LatencyMs);
  bf__jbuf_kv_str(&stB, DM_TRUE, "model", pstRes->acModel);
  if (DM_FALSE == bIsPeer)
  {
    bf__jbuf_kv_str(&stB, DM_TRUE, "executed_on_device_id", g_stLocalRpc.acLocalDeviceID);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "failover_used", DM_FALSE);
    bf__jbuf_kv_str(&stB, DM_TRUE, "failover_from_device_id", "");
  }
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

/* 5723 voice.asr.transcribe */
static int bf__rpc_h_voice_asr_transcribe(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                          dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  int iRc = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  bf_voice_asr_transcribe_req_st stReq;
  bf__rpc_async_wrap_st *pstW = NULL;
  const char *pcB64 = NULL;

  (void)u8Flags;
  pstDoc = dm_json_read(((NULL != pcReqJson) && (uReqLen > 0u)) ? pcReqJson : "{}",
                        ((NULL != pcReqJson) && (uReqLen > 0u)) ? uReqLen : 2u,
                        BF_RPC_VOICE_TRANSCRIBE_JSON_MAX, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  bf__rpc_voice_ensure_init();
  pstRoot = dm_json_doc_root(pstDoc);
  pcB64 = dm_json_str(pstRoot, "/audio_b64", NULL);
  if ((NULL == pcB64) || ('\0' == pcB64[0]))
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "audio_b64 is required");
    return DM_INVALID;
  }

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcAudioB64 = pcB64;
  stReq.uAudioB64Len = strlen(pcB64);
  stReq.pcFormat = dm_json_str(pstRoot, "/format", "pcm16le");
  stReq.u32SampleRate = (uint32)dm_json_u64(pstRoot, "/sample_rate", BF_VOICE_SAMPLE_RATE);
  stReq.pcLanguageOpt = dm_json_str(pstRoot, "/language", NULL);
  stReq.pcPromptOpt = dm_json_str(pstRoot, "/prompt", NULL);
  stReq.pcEndpointUrlOpt = dm_json_str(pstRoot, "/endpoint_url", NULL);
  if (DM_TRUE == bf__json_has_bool(pstRoot, "/format_bullets"))
  {
    stReq.bHasFormatBullets = DM_TRUE;
    stReq.bFormatBullets = dm_json_bool(pstRoot, "/format_bullets", DM_TRUE);
  }

  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  pstW->i64Aux1 = (0u != (u32Role & DM_ROLE_PEER)) ? 1 : 0;

  iRc = bf_voice_asr_transcribe(&stReq, bf__rpc_on_voice_transcribe_done, pstW);
  dm_json_doc_free(pstDoc);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc,
                     (DM_OVERFLOW == iRc) ? "audio segment exceeds 120s / 3.84MB limit"
                                          : "voice asr transcribe rejected");
    return iRc;
  }
  return DM_OK;
}

int bf__rpc_voice_exec_local_raw(dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                 dm_in size_t uReqLen, dm_in bf_api_rpc_done_cb pfDone,
                                 dm_io void *pvUser)
{
  if (BF_RPC_VOICE_ASR_TEST == u32LinkID)
  {
    return bf__rpc_h_voice_asr_test(DM_ROLE_PEER, 0u, pcReqJson, uReqLen, pfDone, pvUser);
  }
  if (BF_RPC_VOICE_ASR_TRANSCRIBE == u32LinkID)
  {
    return bf__rpc_h_voice_asr_transcribe(DM_ROLE_PEER, 0u, pcReqJson, uReqLen, pfDone, pvUser);
  }
  bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, "voice local exec rpc not found");
  return DM_LINK_ERR_NOT_FOUND;
}

void bf__rpc_append_hidden_models_kv(dm_io bf_jbuf_st *pstB, dm_in const char *pcPrefix,
                                     dm_in const char *pcSuffix)
{
  char (*pacKeys)[BF_CAT_MODEL_KEY_CAP] = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  bf__jbuf_append(pstB, pcPrefix);
  bf__jbuf_append(pstB, "\"hidden_model_keys\":[");
  pacKeys = (char (*)[BF_CAT_MODEL_KEY_CAP])dm_calloc_tag(BF_CAT_HIDDEN_MODELS_MAX,
                                                          BF_CAT_MODEL_KEY_CAP, BF_RPC_MEM_TAG);
  if (NULL != pacKeys)
  {
    u32Cnt = catalog_hidden_models_get(pacKeys, BF_CAT_HIDDEN_MODELS_MAX);
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (u32I > 0u)
      {
        bf__jbuf_append_n(pstB, ",", 1u);
      }
      bf__jbuf_append_jstr(pstB, pacKeys[u32I]);
    }
    dm_free_tag(pacKeys);
  }
  bf__jbuf_append(pstB, "]");
  bf__jbuf_append(pstB, pcSuffix);
}

static void bf__rpc_on_hidden_models_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;

  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, "failed to persist hidden_model_keys");
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__rpc_append_hidden_models_kv(&stB, "{\"ok\":true,", "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static size_t bf__rpc_skip_ws(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  while ((uPos < uLen) &&
         ((' ' == pcS[uPos]) || ('\t' == pcS[uPos]) || ('\r' == pcS[uPos]) || ('\n' == pcS[uPos])))
  {
    uPos++;
  }
  return uPos;
}

static size_t bf__rpc_skip_jstr(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  if ((uPos >= uLen) || ('"' != pcS[uPos]))
  {
    return uPos;
  }
  uPos++;
  while (uPos < uLen)
  {
    if ('\\' == pcS[uPos])
    {
      uPos = ((uPos + 2u) <= uLen) ? (uPos + 2u) : uLen;
      continue;
    }
    if ('"' == pcS[uPos])
    {
      return uPos + 1u;
    }
    uPos++;
  }
  return uLen;
}

static size_t bf__rpc_skip_jval(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  int iDepth = 0;

  uPos = bf__rpc_skip_ws(pcS, uLen, uPos);
  if (uPos >= uLen)
  {
    return uLen;
  }
  if ('"' == pcS[uPos])
  {
    return bf__rpc_skip_jstr(pcS, uLen, uPos);
  }
  if (('{' != pcS[uPos]) && ('[' != pcS[uPos]))
  {
    while ((uPos < uLen) && (',' != pcS[uPos]) && ('}' != pcS[uPos]) && (']' != pcS[uPos]))
    {
      uPos++;
    }
    return uPos;
  }
  while (uPos < uLen)
  {
    char c = pcS[uPos];
    if ('"' == c)
    {
      uPos = bf__rpc_skip_jstr(pcS, uLen, uPos);
      continue;
    }
    if (('{' == c) || ('[' == c))
    {
      iDepth++;
    }
    else if (('}' == c) || (']' == c))
    {
      iDepth--;
      uPos++;
      if (iDepth <= 0)
      {
        return uPos;
      }
      continue;
    }
    uPos++;
  }
  return uLen;
}

static bool_t bf__rpc_top_key_is_array(dm_in const char *pcJson, dm_in size_t uLen,
                                       dm_in const char *pcKey)
{
  size_t uPos = 0u;
  size_t uKeyLen = (NULL != pcKey) ? strlen(pcKey) : 0u;

  if ((NULL == pcJson) || (0u == uLen) || (0u == uKeyLen))
  {
    return DM_FALSE;
  }
  uPos = bf__rpc_skip_ws(pcJson, uLen, 0u);
  if ((uPos >= uLen) || ('{' != pcJson[uPos]))
  {
    return DM_FALSE;
  }
  uPos++;
  while (uPos < uLen)
  {
    size_t uKS = 0u;
    size_t uKE = 0u;
    bool_t bMatch = DM_FALSE;

    uPos = bf__rpc_skip_ws(pcJson, uLen, uPos);
    if ((uPos >= uLen) || ('}' == pcJson[uPos]) || ('"' != pcJson[uPos]))
    {
      return DM_FALSE;
    }
    uKS = uPos + 1u;
    uPos = bf__rpc_skip_jstr(pcJson, uLen, uPos);
    uKE = (uPos > uKS) ? (uPos - 1u) : uKS;
    bMatch = (((uKE - uKS) == uKeyLen) && (0 == memcmp(pcJson + uKS, pcKey, uKeyLen))) ? DM_TRUE
                                                                                       : DM_FALSE;
    uPos = bf__rpc_skip_ws(pcJson, uLen, uPos);
    if ((uPos >= uLen) || (':' != pcJson[uPos]))
    {
      return DM_FALSE;
    }
    uPos = bf__rpc_skip_ws(pcJson, uLen, uPos + 1u);
    if (DM_TRUE == bMatch)
    {
      return ((uPos < uLen) && ('[' == pcJson[uPos])) ? DM_TRUE : DM_FALSE;
    }
    uPos = bf__rpc_skip_jval(pcJson, uLen, uPos);
    uPos = bf__rpc_skip_ws(pcJson, uLen, uPos);
    if ((uPos < uLen) && (',' == pcJson[uPos]))
    {
      uPos++;
    }
  }
  return DM_FALSE;
}

/* 7938 catalog.hidden_models.set */
static int bf__rpc_h_catalog_hidden_models_set(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  int iRc = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *apcKeys[BF_CAT_HIDDEN_MODELS_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bf__rpc_async_wrap_st *pstW = NULL;

  (void)u32Role;
  (void)u8Flags;
  pstDoc = bf__rpc_parse_json(pcReqJson, uReqLen, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iErr, "invalid json");
    return iErr;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  if ((NULL == pcReqJson) || (0u == uReqLen) ||
      (DM_FALSE == bf__rpc_top_key_is_array(pcReqJson, uReqLen, "keys")))
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "keys array is required");
    return DM_INVALID;
  }

  for (u32I = 0u; u32I < BF_CAT_HIDDEN_MODELS_MAX; u32I++)
  {
    char acPtr[32];
    const char *pcVal = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/keys/%u", (unsigned)u32I);
    pcVal = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcVal)
    {
      if (DM_TRUE == bf__json_has_key(pstRoot, acPtr))
      {
        dm_json_doc_free(pstDoc);
        bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "keys elements must be strings");
        return DM_INVALID;
      }
      break;
    }
    apcKeys[u32Cnt++] = pcVal;
  }
  if (u32Cnt == BF_CAT_HIDDEN_MODELS_MAX)
  {
    char acExtraPtr[32];
    (void)snprintf(acExtraPtr, sizeof(acExtraPtr), "/keys/%u", (unsigned)BF_CAT_HIDDEN_MODELS_MAX);
    if ((NULL != dm_json_str(pstRoot, acExtraPtr, NULL)) ||
        (DM_TRUE == bf__json_has_key(pstRoot, acExtraPtr)))
    {
      dm_json_doc_free(pstDoc);
      bf__rpc_emit_err(pfDone, pvUser, DM_RANGE, "too many hidden model keys");
      return DM_RANGE;
    }
  }

  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;

  iRc = catalog_hidden_models_set(apcKeys, u32Cnt, bf__rpc_on_hidden_models_done, pstW);
  dm_json_doc_free(pstDoc);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, "catalog_hidden_models_set failed");
    return iRc;
  }
  return DM_OK;
}

static const bf__voice_rpc_ent_st g_astVoiceRpcTable[] = {
    {BF_RPC_VOICE_ASR_CONFIG_GET, bf__rpc_h_voice_asr_config_get},
    {BF_RPC_VOICE_ASR_CONFIG_SET, bf__rpc_h_voice_asr_config_set},
    {BF_RPC_VOICE_ASR_TEST, bf__rpc_h_voice_asr_test},
    {BF_RPC_VOICE_ASR_TRANSCRIBE, bf__rpc_h_voice_asr_transcribe},
    {BF_RPC_CATALOG_HIDDEN_MODELS_SET, bf__rpc_h_catalog_hidden_models_set}};

int bf__rpc_dispatch_voice(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                           dm_in const char *pcReqJson, dm_in size_t uReqLen,
                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  uint32 u32I = 0u;
  int iProxyRc = DM_OK;
  if ((BF_RPC_CATALOG_HIDDEN_MODELS_SET != u32LinkID) &&
      (DM_TRUE == bf__rpc_try_proxy_voice_asr(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen,
                                              pfDone, pvUser, &iProxyRc)))
  {
    return iProxyRc;
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(g_astVoiceRpcTable); u32I++)
  {
    if (g_astVoiceRpcTable[u32I].u32LinkID == u32LinkID)
    {
      return g_astVoiceRpcTable[u32I].pfFn(u32Role, u8Flags, pcReqJson, uReqLen, pfDone, pvUser);
    }
  }
  bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, "voice/catalog rpc not found");
  return DM_LINK_ERR_NOT_FOUND;
}

void bf__rpc_voice_fini(void)
{
  bf_biz_voice_fini();
  g_bRpcVoiceInited = DM_FALSE;
}
