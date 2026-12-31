/**
 ******************************************************************************
 * @file    bf_biz_voice_sync.c
 * @brief   BF-628 语音 ASR 非敏感配置 M3 跨设备同步实体（voice_asr_cfg / "default"）：
 *          - 严格仅同步非敏感字段（enabled/mode/endpoint_url/model/language/timeout_ms/
 *            format_bullets/proxy_device_id/proxy_policy/fallback_device_ids/updated_ms）；
 *          - 严禁将 api_key、vault_ref_id 或 has_api_key 写入 M3 oplog / SQLite；
 *          - 远端应用遵守 updated_ms LWW，落盘保留本机 vault_ref_id 并推送
 *            TOPIC_TOOL_STATE (voice.asr.config_updated)。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.voice.sync"

#include "bf_biz_voice_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/codec.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

#define BF_VOICE_SYNC_ENTITY_TYPE "voice_asr_cfg"
#define BF_VOICE_SYNC_SINGLETON_UID "default"
#define BF_VOICE_CFG_FILE_MAX (64u * 1024u)
#define BF_VOICE_CFG_FILE_MODE 0600

uint32 bf_voice__clamp_timeout(dm_in uint32 u32Ms)
{
  if (0u == u32Ms)
  {
    return BF_VOICE_TIMEOUT_DEFAULT_MS;
  }
  if (u32Ms < BF_VOICE_TIMEOUT_MIN_MS)
  {
    return BF_VOICE_TIMEOUT_MIN_MS;
  }
  if (u32Ms > BF_VOICE_TIMEOUT_MAX_MS)
  {
    return BF_VOICE_TIMEOUT_MAX_MS;
  }
  return u32Ms;
}

bool_t bf_voice__policy_is_valid(dm_in const char *pcPol)
{
  if ((NULL == pcPol) || ('\0' == pcPol[0]))
  {
    return DM_FALSE;
  }
  return ((0 == strcmp(pcPol, BF_VOICE_POLICY_AUTO_FAILOVER)) ||
          (0 == strcmp(pcPol, BF_VOICE_POLICY_PINNED)))
             ? DM_TRUE
             : DM_FALSE;
}

void bf_voice__cfg_defaults(dm_out bf_voice_asr_cfg_st *pstCfg)
{
  memset(pstCfg, 0, sizeof(*pstCfg));
  pstCfg->bEnabled = DM_FALSE;
  bf_str_copy(pstCfg->acMode, sizeof(pstCfg->acMode), "local");
  pstCfg->u32TimeoutMs = BF_VOICE_TIMEOUT_DEFAULT_MS;
  pstCfg->bFormatBullets = DM_TRUE;
  pstCfg->u32PauseShortMs = BF_VOICE_PAUSE_SHORT_DEFAULT_MS;
  pstCfg->u32PauseLongMs = BF_VOICE_PAUSE_LONG_DEFAULT_MS;
  pstCfg->fSnrOnDb = BF_VOICE_SNR_ON_DEFAULT_DB;
  pstCfg->fSnrOffDb = BF_VOICE_SNR_OFF_DEFAULT_DB;
  bf_str_copy(pstCfg->acProxyPolicy, sizeof(pstCfg->acProxyPolicy), BF_VOICE_POLICY_AUTO_FAILOVER);
}

void bf_voice__append_fallback_dedup(dm_io bf_voice_asr_cfg_st *pstCfg, dm_in const char *pcDevID)
{
  uint32 u32I = 0u;

  if ((NULL == pstCfg) || (NULL == pcDevID) || ('\0' == pcDevID[0]) ||
      (pstCfg->u32FallbackCount >= BF_VOICE_FALLBACK_MAX))
  {
    return;
  }
  for (u32I = 0u; u32I < pstCfg->u32FallbackCount; u32I++)
  {
    if (0 == strcmp(pstCfg->aacFallbackDeviceIDs[u32I], pcDevID))
    {
      return;
    }
  }
  bf_str_copy(pstCfg->aacFallbackDeviceIDs[pstCfg->u32FallbackCount],
              sizeof(pstCfg->aacFallbackDeviceIDs[0]), pcDevID);
  pstCfg->u32FallbackCount++;
}

static void voice_sync__parse_common_json(dm_in const dm_json_val_t *pstRoot,
                                          dm_io bf_voice_asr_cfg_st *pstOut)
{
  uint32 u32I = 0u;

  pstOut->bEnabled = dm_json_bool(pstRoot, "/enabled", DM_FALSE);
  bf_str_copy(pstOut->acMode, sizeof(pstOut->acMode), dm_json_str(pstRoot, "/mode", "local"));
  if ((0 != strcmp(pstOut->acMode, "local")) && (0 != strcmp(pstOut->acMode, "cloud")))
  {
    bf_str_copy(pstOut->acMode, sizeof(pstOut->acMode), "local");
  }
  bf_str_copy(pstOut->acEndpointUrl, sizeof(pstOut->acEndpointUrl),
              dm_json_str(pstRoot, "/endpoint_url", ""));
  bf_str_copy(pstOut->acModel, sizeof(pstOut->acModel), dm_json_str(pstRoot, "/model", ""));
  bf_str_copy(pstOut->acLanguage, sizeof(pstOut->acLanguage),
              dm_json_str(pstRoot, "/language", ""));
  pstOut->u32TimeoutMs = bf_voice__clamp_timeout(
      (uint32)dm_json_u64(pstRoot, "/timeout_ms", BF_VOICE_TIMEOUT_DEFAULT_MS));
  pstOut->bFormatBullets = dm_json_bool(pstRoot, "/format_bullets", DM_TRUE);
  pstOut->u32PauseShortMs =
      (uint32)dm_json_u64(pstRoot, "/pause_short_ms", BF_VOICE_PAUSE_SHORT_DEFAULT_MS);
  if ((pstOut->u32PauseShortMs < 200u) || (pstOut->u32PauseShortMs > 3000u))
    pstOut->u32PauseShortMs = BF_VOICE_PAUSE_SHORT_DEFAULT_MS;
  pstOut->u32PauseLongMs =
      (uint32)dm_json_u64(pstRoot, "/pause_long_ms", BF_VOICE_PAUSE_LONG_DEFAULT_MS);
  if ((pstOut->u32PauseLongMs < 300u) || (pstOut->u32PauseLongMs > 5000u))
    pstOut->u32PauseLongMs = BF_VOICE_PAUSE_LONG_DEFAULT_MS;
  pstOut->fSnrOnDb =
      (float)dm_json_double(pstRoot, "/snr_on_db", (double)BF_VOICE_SNR_ON_DEFAULT_DB);
  if ((pstOut->fSnrOnDb < 2.0f) || (pstOut->fSnrOnDb > 24.0f))
    pstOut->fSnrOnDb = BF_VOICE_SNR_ON_DEFAULT_DB;
  pstOut->fSnrOffDb =
      (float)dm_json_double(pstRoot, "/snr_off_db", (double)BF_VOICE_SNR_OFF_DEFAULT_DB);
  if ((pstOut->fSnrOffDb < 1.0f) || (pstOut->fSnrOffDb > 20.0f))
    pstOut->fSnrOffDb = BF_VOICE_SNR_OFF_DEFAULT_DB;
  bf_str_copy(pstOut->acProxyDeviceID, sizeof(pstOut->acProxyDeviceID),
              dm_json_str(pstRoot, "/proxy_device_id", ""));
  bf_str_copy(pstOut->acProxyPolicy, sizeof(pstOut->acProxyPolicy),
              dm_json_str(pstRoot, "/proxy_policy", BF_VOICE_POLICY_AUTO_FAILOVER));
  if (DM_FALSE == bf_voice__policy_is_valid(pstOut->acProxyPolicy))
  {
    bf_str_copy(pstOut->acProxyPolicy, sizeof(pstOut->acProxyPolicy),
                BF_VOICE_POLICY_AUTO_FAILOVER);
  }
  for (u32I = 0u; u32I < BF_VOICE_FALLBACK_MAX; u32I++)
  {
    char acPtr[40];
    const char *pcFb = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/fallback_device_ids/%u", (unsigned)u32I);
    pcFb = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcFb)
    {
      break;
    }
    bf_voice__append_fallback_dedup(pstOut, pcFb);
  }
  pstOut->i64UpdatedMs = dm_json_int(pstRoot, "/updated_ms", 0);
}

int bf_voice__cfg_load_file_raw(dm_in const char *pcPath, dm_out bf_voice_asr_cfg_st *pstOut)
{
  char *pcRaw = NULL;
  size_t uLen = 0u;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iRc = DM_OK;

  bf_voice__cfg_defaults(pstOut);
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_OK;
  }
  iRc = dm_fs_read_file(pcPath, BF_VOICE_CFG_FILE_MAX, &pcRaw, &uLen);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstDoc = dm_json_read(pcRaw, uLen, BF_VOICE_CFG_FILE_MAX, NULL);
  dm_free(pcRaw);
  if (NULL == pstDoc)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "VOICE_ASR_PARSE_FAIL", .i32Rc = DM_JSON_SYNTAX}),
                "action=fallback_defaults");
    return DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  voice_sync__parse_common_json(pstRoot, pstOut);
  bf_str_copy(pstOut->acPreferredMic, sizeof(pstOut->acPreferredMic),
              dm_json_str(pstRoot, "/preferred_mic", ""));
  bf_str_copy(pstOut->acVaultRefID, sizeof(pstOut->acVaultRefID),
              dm_json_str(pstRoot, "/vault_ref_id", ""));
  dm_json_doc_free(pstDoc);
  return DM_OK;
}

static void voice_sync__kv_str(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcK,
                               dm_in const char *pcV)
{
  if (DM_TRUE == bComma)
  {
    (void)bf_jbuf_append_c(pstB, ',');
  }
  (void)bf_jbuf_append_json_str(pstB, pcK);
  (void)bf_jbuf_append_c(pstB, ':');
  (void)bf_jbuf_append_json_str(pstB, (NULL != pcV) ? pcV : "");
}

static void voice_sync__kv_bool(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcK,
                                dm_in bool_t bV)
{
  if (DM_TRUE == bComma)
  {
    (void)bf_jbuf_append_c(pstB, ',');
  }
  (void)bf_jbuf_append_json_str(pstB, pcK);
  (void)bf_jbuf_append_s(pstB, (DM_TRUE == bV) ? ":true" : ":false");
}

static int voice_sync__build_cfg_json(dm_in const bf_voice_asr_cfg_st *pstCfg,
                                      dm_in bool_t bIncludeVaultRef, dm_out char **ppcJsonOut,
                                      dm_out size_t *puLenOut)
{
  bf_jbuf_st stB;
  uint32 u32I = 0u;

  (void)bf_jbuf_init(&stB, 512u, DM_MEM_TAG_SCENARIO);
  (void)bf_jbuf_append_c(&stB, '{');
  voice_sync__kv_bool(&stB, DM_FALSE, "enabled", pstCfg->bEnabled);
  voice_sync__kv_str(&stB, DM_TRUE, "mode", ('\0' != pstCfg->acMode[0]) ? pstCfg->acMode : "local");
  voice_sync__kv_str(&stB, DM_TRUE, "endpoint_url", pstCfg->acEndpointUrl);
  voice_sync__kv_str(&stB, DM_TRUE, "model", pstCfg->acModel);
  voice_sync__kv_str(&stB, DM_TRUE, "language", pstCfg->acLanguage);
  (void)bf_jbuf_append_s(&stB, ",\"timeout_ms\":");
  (void)bf_jbuf_append_u64(&stB, (uint64)pstCfg->u32TimeoutMs);
  voice_sync__kv_bool(&stB, DM_TRUE, "format_bullets", pstCfg->bFormatBullets);
  (void)bf_jbuf_append_s(&stB, ",\"pause_short_ms\":");
  (void)bf_jbuf_append_u64(&stB, (uint64)((pstCfg->u32PauseShortMs > 0u)
                                              ? pstCfg->u32PauseShortMs
                                              : BF_VOICE_PAUSE_SHORT_DEFAULT_MS));
  (void)bf_jbuf_append_s(&stB, ",\"pause_long_ms\":");
  (void)bf_jbuf_append_u64(&stB, (uint64)((pstCfg->u32PauseLongMs > 0u)
                                              ? pstCfg->u32PauseLongMs
                                              : BF_VOICE_PAUSE_LONG_DEFAULT_MS));
  {
    char acSnr[64];
    (void)snprintf(
        acSnr, sizeof(acSnr), ",\"snr_on_db\":%.2f,\"snr_off_db\":%.2f",
        (double)((pstCfg->fSnrOnDb > 0.5f) ? pstCfg->fSnrOnDb : BF_VOICE_SNR_ON_DEFAULT_DB),
        (double)((pstCfg->fSnrOffDb > 0.5f) ? pstCfg->fSnrOffDb : BF_VOICE_SNR_OFF_DEFAULT_DB));
    (void)bf_jbuf_append_s(&stB, acSnr);
  }
  if (DM_TRUE == bIncludeVaultRef)
  {
    voice_sync__kv_str(&stB, DM_TRUE, "preferred_mic", pstCfg->acPreferredMic);
    voice_sync__kv_str(&stB, DM_TRUE, "vault_ref_id", pstCfg->acVaultRefID);
  }
  voice_sync__kv_str(&stB, DM_TRUE, "proxy_device_id", pstCfg->acProxyDeviceID);
  voice_sync__kv_str(&stB, DM_TRUE, "proxy_policy",
                     ('\0' != pstCfg->acProxyPolicy[0]) ? pstCfg->acProxyPolicy
                                                        : BF_VOICE_POLICY_AUTO_FAILOVER);
  (void)bf_jbuf_append_s(&stB, ",\"fallback_device_ids\":[");
  for (u32I = 0u; (u32I < pstCfg->u32FallbackCount) && (u32I < BF_VOICE_FALLBACK_MAX); u32I++)
  {
    if (u32I > 0u)
    {
      (void)bf_jbuf_append_c(&stB, ',');
    }
    (void)bf_jbuf_append_json_str(&stB, pstCfg->aacFallbackDeviceIDs[u32I]);
  }
  (void)bf_jbuf_append_s(&stB, "],\"updated_ms\":");
  (void)bf_jbuf_append_i64(&stB, pstCfg->i64UpdatedMs);
  (void)bf_jbuf_append_c(&stB, '}');

  if ((DM_TRUE == stB.bOom) || (NULL == stB.pcBuf))
  {
    bf_jbuf_fini(&stB);
    return DM_ALLOC;
  }
  *ppcJsonOut = stB.pcBuf;
  if (NULL != puLenOut)
  {
    *puLenOut = stB.uLen;
  }
  return DM_OK;
}

int bf_voice__cfg_save_file_raw(dm_in const char *pcPath, dm_in const bf_voice_asr_cfg_st *pstCfg)
{
  char *pcJson = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_OK;
  }
  iRc = voice_sync__build_cfg_json(pstCfg, DM_TRUE, &pcJson, &uLen);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_fs_write_atomic(pcPath, pcJson, uLen, BF_VOICE_CFG_FILE_MODE);
  dm_free_tag(pcJson);
  return iRc;
}

static void voice_sync__sha256_hex(dm_in const void *pvData, dm_in size_t uLen,
                                   dm_out char acHexOut[65])
{
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  dm_sha256_ctx_t stCtx;

  memset(au8Dig, 0, sizeof(au8Dig));
  dm_sha256_init(&stCtx);
  if ((NULL != pvData) && (uLen > 0u))
  {
    dm_sha256_update(&stCtx, (const uint8 *)pvData, uLen);
  }
  dm_sha256_final(&stCtx, au8Dig);
  (void)dm_hex_encode(au8Dig, sizeof(au8Dig), acHexOut, 65u, DM_HEX_FLAG_LOWER);
}

static bool_t voice_sync__host_is_loopback(dm_in const char *pcHost, dm_in size_t uLen)
{
  if (0u == uLen)
  {
    return DM_FALSE;
  }
  if ((9u == uLen) && (0 == memcmp(pcHost, "127.0.0.1", 9u)))
  {
    return DM_TRUE;
  }
  if ((7u == uLen) && (0 == memcmp(pcHost, "0.0.0.0", 7u)))
  {
    return DM_TRUE;
  }
  if ((5u == uLen) && (0 == memcmp(pcHost, "[::1]", 5u)))
  {
    return DM_TRUE;
  }
  if ((3u == uLen) && (0 == memcmp(pcHost, "::1", 3u)))
  {
    return DM_TRUE;
  }
  if (9u == uLen)
  {
    static const char s_acLoc[] = "localhost";
    size_t uI = 0u;
    for (uI = 0u; uI < 9u; uI++)
    {
      char c = pcHost[uI];
      if ((c >= 'A') && (c <= 'Z'))
      {
        c = (char)(c + ('a' - 'A'));
      }
      if (c != s_acLoc[uI])
      {
        return DM_FALSE;
      }
    }
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t voice_sync__url_is_loopback(dm_in const char *pcUrl)
{
  const char *pcHost = NULL;
  const char *pcEnd = NULL;

  if ((NULL == pcUrl) || ('\0' == pcUrl[0]))
  {
    return DM_FALSE;
  }
  if (0 == strncmp(pcUrl, "http://", 7u))
  {
    pcHost = pcUrl + 7u;
  }
  else if (0 == strncmp(pcUrl, "https://", 8u))
  {
    pcHost = pcUrl + 8u;
  }
  else
  {
    return DM_FALSE;
  }
  if ('[' == pcHost[0])
  {
    pcEnd = strchr(pcHost, ']');
    if (NULL == pcEnd)
    {
      return DM_FALSE;
    }
    return voice_sync__host_is_loopback(pcHost, (size_t)(pcEnd - pcHost) + 1u);
  }
  pcEnd = pcHost;
  while (('\0' != *pcEnd) && (':' != *pcEnd) && ('/' != *pcEnd) && ('?' != *pcEnd) &&
         ('#' != *pcEnd))
  {
    pcEnd++;
  }
  return voice_sync__host_is_loopback(pcHost, (size_t)(pcEnd - pcHost));
}

/* 严格非敏感序列化（绝不包含 api_key / vault_ref_id / has_api_key），返回 dm_malloc_tag 内存 */
static int voice_sync__serialize_cfg(dm_in const bf_voice_asr_cfg_st *pstCfg,
                                     dm_out char **ppcJsonOut)
{
  bf_voice_asr_cfg_st stWire;

  if ((NULL == pstCfg) || (NULL == ppcJsonOut))
  {
    return DM_INVALID;
  }
  *ppcJsonOut = NULL;
  stWire = *pstCfg;
  if (DM_TRUE == voice_sync__url_is_loopback(stWire.acEndpointUrl))
  {
    if ('\0' == stWire.acProxyDeviceID[0])
    {
      bf_cluster_status_st stCl;
      memset(&stCl, 0, sizeof(stCl));
      if ((DM_OK == bf_cluster_status_get(&stCl)) && ('\0' != stCl.acLocalDeviceID[0]))
      {
        bf_str_copy(stWire.acProxyDeviceID, sizeof(stWire.acProxyDeviceID), stCl.acLocalDeviceID);
      }
    }
    stWire.acEndpointUrl[0] = '\0';
  }
  return voice_sync__build_cfg_json(&stWire, DM_FALSE, ppcJsonOut, NULL);
}

static int voice_sync__ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                              dm_out char **ppcJsonOut, dm_io void *pvCtx)
{
  bf_voice_asr_cfg_st stCfg;
  int iRc = DM_OK;

  (void)pstDb;
  (void)pvCtx;
  if ((NULL == pcUid) || (0 != strcmp(pcUid, BF_VOICE_SYNC_SINGLETON_UID)))
  {
    return DM_NOT_FOUND;
  }
  memset(&stCfg, 0, sizeof(stCfg));
  iRc = bf_voice__cfg_snapshot_for_sync(&stCfg);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (stCfg.i64UpdatedMs <= 0)
  {
    return DM_NOT_FOUND;
  }
  return voice_sync__serialize_cfg(&stCfg, ppcJsonOut);
}

static int voice_sync__apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                dm_in const char *pcJson, dm_io void *pvCtx)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  bf_voice_asr_cfg_st stRemote;
  bool_t bApplied = DM_FALSE;
  int iRc = DM_OK;

  (void)pstDb;
  (void)pvCtx;
  if ((NULL == pcUid) || (0 != strcmp(pcUid, BF_VOICE_SYNC_SINGLETON_UID)) || (NULL == pcJson) ||
      ('\0' == pcJson[0]))
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read(pcJson, strlen(pcJson), 16384u, NULL);
  if (NULL == pstDoc)
  {
    return DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  bf_voice__cfg_defaults(&stRemote);
  voice_sync__parse_common_json(pstRoot, &stRemote);
  dm_json_doc_free(pstDoc);

  if (DM_TRUE == voice_sync__url_is_loopback(stRemote.acEndpointUrl))
  {
    stRemote.acEndpointUrl[0] = '\0';
  }
  if (('\0' != stRemote.acEndpointUrl[0]) ||
      ((DM_TRUE == stRemote.bEnabled) && ('\0' == stRemote.acProxyDeviceID[0])))
  {
    if (DM_OK != bf_voice_check_asr_url(stRemote.acEndpointUrl))
    {
      return DM_INVALID;
    }
  }
  iRc = bf_voice__cfg_apply_remote_sync(&stRemote, &bApplied);
  (void)bApplied;
  return iRc;
}

static int voice_sync__dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                              dm_io void *pvCtx)
{
  bf_voice_asr_cfg_st stCfg;
  char *pcJson = NULL;
  const char *pcUids = "[]";
  size_t uUidLen = 0u;

  (void)pstDb;
  (void)pvCtx;
  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), BF_VOICE_SYNC_ENTITY_TYPE);

  memset(&stCfg, 0, sizeof(stCfg));
  if ((DM_OK == bf_voice__cfg_snapshot_for_sync(&stCfg)) && (stCfg.i64UpdatedMs > 0) &&
      (DM_OK == voice_sync__serialize_cfg(&stCfg, &pcJson)) && (NULL != pcJson))
  {
    voice_sync__sha256_hex(pcJson, strlen(pcJson), pstOut->acSha256Hex);
    dm_free_tag(pcJson);
    pstOut->u32LiveCount = 1u;
    pcUids = "[\"default\"]";
  }
  else
  {
    voice_sync__sha256_hex("", 0u, pstOut->acSha256Hex);
    pstOut->u32LiveCount = 0u;
    pcUids = "[]";
  }

  uUidLen = strlen(pcUids);
  pstOut->pcLiveUidsJson = (char *)dm_malloc_tag(uUidLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pstOut->pcLiveUidsJson)
  {
    return DM_ALLOC;
  }
  memcpy(pstOut->pcLiveUidsJson, pcUids, uUidLen + 1u);
  return DM_OK;
}

static void voice_sync__after_commit(dm_in uint32 u32AppliedCount, dm_io void *pvCtx)
{
  bf_voice_asr_cfg_st stCfg;

  (void)pvCtx;
  if (0u == u32AppliedCount)
  {
    return;
  }
  memset(&stCfg, 0, sizeof(stCfg));
  if (DM_OK == bf_voice_asr_cfg_get(&stCfg))
  {
    bf_voice__sync_emit_cfg_updated(&stCfg);
  }
}

void bf_voice__sync_notify_changed(dm_in const bf_voice_asr_cfg_st *pstCfg)
{
  char *pcJson = NULL;

  if ((NULL == pstCfg) || (pstCfg->i64UpdatedMs <= 0))
  {
    return;
  }
  if ((DM_OK == voice_sync__serialize_cfg(pstCfg, &pcJson)) && (NULL != pcJson))
  {
    (void)sync_notify_change(BF_VOICE_SYNC_ENTITY_TYPE, BF_VOICE_SYNC_SINGLETON_UID, pcJson);
    dm_free_tag(pcJson);
  }
}

void bf_voice__sync_emit_cfg_updated(dm_in const bf_voice_asr_cfg_st *pstCfg)
{
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstObj = NULL;
  char *pcJson = NULL;
  size_t uLen = 0u;

  if (NULL == pstCfg)
  {
    return;
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  pstObj = (NULL != pstDoc) ? dm_json_mut_obj(pstDoc) : NULL;
  if ((NULL == pstDoc) || (NULL == pstObj))
  {
    if (NULL != pstDoc)
    {
      dm_json_mut_free(pstDoc);
    }
    return;
  }
  dm_json_mut_set_root(pstDoc, pstObj);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "event", "voice.asr.config_updated");
  (void)dm_json_mut_obj_add_bool(pstDoc, pstObj, "enabled", pstCfg->bEnabled);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "mode",
                                ('\0' != pstCfg->acMode[0]) ? pstCfg->acMode : "local");
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "proxy_device_id", pstCfg->acProxyDeviceID);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "proxy_policy",
                                ('\0' != pstCfg->acProxyPolicy[0]) ? pstCfg->acProxyPolicy
                                                                   : BF_VOICE_POLICY_AUTO_FAILOVER);
  (void)dm_json_mut_obj_add_bool(pstDoc, pstObj, "has_api_key", pstCfg->bHasApiKey);
  (void)dm_json_mut_obj_add_int(pstDoc, pstObj, "updated_ms", pstCfg->i64UpdatedMs);
  pcJson = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL != pcJson)
  {
    (void)push_emit(BF_VOICE_TOPIC_TOOL_STATE, "voice.asr.config_updated", pcJson, (uint32)uLen);
    dm_json_free(pcJson);
  }
}

int bf_biz_voice_sync_register(void)
{
  bf_sync_entity_reg_st stReg;

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = BF_VOICE_SYNC_ENTITY_TYPE;
  stReg.u32SchemaVer = 1u;
  stReg.bPrimaryAuthoritative = DM_FALSE;
  stReg.pfSerialize = voice_sync__ser_db;
  stReg.pfApply = voice_sync__apply_db;
  stReg.pfDelete = NULL;
  stReg.pfDigest = voice_sync__dig_db;
  stReg.pfAfterCommit = voice_sync__after_commit;
  stReg.bProjectScoped = DM_FALSE;
  return sync_register_entity(&stReg);
}

void bf_voice__sync_fini(void)
{
  /* M3 实体注册随 bf_svc_sync_fini 统一清理，此处保留幂等收尾钩子 */
}
