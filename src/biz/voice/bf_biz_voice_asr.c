/**
 ******************************************************************************
 * @file    bf_biz_voice_asr.c
 * @brief   BF-500 一苇 OpenAI 兼容 ASR 转发核心实现：
 *          - 本机配置 <data_dir>/voice_asr.json（0600 原子写、0 新增 SQLite 表）；
 *          - 密钥经 M4 Vault（gate_vault_upsert_frame / gate_vault_fetch_for_fill）存密，
 *            栈缓冲用后立即 dm_mem_zeroize()，永不回显明文；
 *          - 连通性探活（0.5s 静音 WAV）与单段 <= 120s 代理转写。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.voice.asr"

#include "bf_biz_voice_priv.h"
#include "common/bf_common_util.h"
#include "bf_mem_tags.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <dm.h>
#include <dm/codec.h>
#include <dm/crypto.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>
#include <dm/utf8.h>

#include <stdio.h>
#include <string.h>

#define BF_VOICE_BOUNDARY_CAP 64u
#define BF_VOICE_KEY_PLAIN_CAP 512u
#define BF_VOICE_TEST_SILENCE_SAMPLES (BF_VOICE_SAMPLE_RATE / 2u) /* 0.5s = 8000 samples */

typedef struct bf_voice_mgr
{
  bool_t bInited;
  bool_t bMuInit;
  dm_mutex_t stMu;
  char acDataDir[512];
  char acCfgPath[576];
  int64 i64CfgMtimeSec;
  int64 i64CfgMtimeNsec;
  int64 i64CfgSize;
  bool_t bCfgStatValid;
  bool_t bLocalAsrReady;
  int64 i64LocalAsrCheckedMs;
  bf_voice_asr_cfg_st stCfg;
} bf_voice_mgr_st;

static bf_voice_mgr_st g_stVoiceMgr;

static void voice__lock(void)
{
  if (DM_TRUE == g_stVoiceMgr.bMuInit)
  {
    dm_mutex_lock(&g_stVoiceMgr.stMu);
  }
}

static void voice__unlock(void)
{
  if (DM_TRUE == g_stVoiceMgr.bMuInit)
  {
    dm_mutex_unlock(&g_stVoiceMgr.stMu);
  }
}

static const char *voice__effective_vault_ref(dm_in const bf_voice_asr_cfg_st *pstCfg)
{
  if ((NULL != pstCfg) && ('\0' != pstCfg->acVaultRefID[0]))
  {
    return pstCfg->acVaultRefID;
  }
  return BF_VOICE_VAULT_REF_DEFAULT;
}

static bool_t voice__vault_has_key(dm_in const char *pcRefID)
{
  char acProbe[BF_VOICE_KEY_PLAIN_CAP];
  size_t uLen = 0u;
  int iRc = DM_NOT_FOUND;

  if ((NULL == pcRefID) || ('\0' == pcRefID[0]))
  {
    return DM_FALSE;
  }
  memset(acProbe, 0, sizeof(acProbe));
  iRc = gate_vault_fetch_for_fill(pcRefID, acProbe, sizeof(acProbe), &uLen);
  dm_mem_zeroize(acProbe, sizeof(acProbe));
  return ((DM_OK == iRc) && (uLen > 0u)) ? DM_TRUE : DM_FALSE;
}

static int voice__cfg_load_file(dm_in const char *pcPath, dm_out bf_voice_asr_cfg_st *pstOut)
{
  int iRc = bf_voice__cfg_load_file_raw(pcPath, pstOut);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstOut->bHasApiKey = voice__vault_has_key(voice__effective_vault_ref(pstOut));
  if ((DM_TRUE == pstOut->bHasApiKey) && ('\0' == pstOut->acVaultRefID[0]))
  {
    bf_str_copy(pstOut->acVaultRefID, sizeof(pstOut->acVaultRefID), BF_VOICE_VAULT_REF_DEFAULT);
  }
  return DM_OK;
}

static int voice__cfg_save_file(dm_in const char *pcPath, dm_in const bf_voice_asr_cfg_st *pstCfg)
{
  return bf_voice__cfg_save_file_raw(pcPath, pstCfg);
}

static int voice__store_api_key_vault(dm_in uint8 u8Flags, dm_in const char *pcApiKey,
                                      dm_io char *pcRefID, dm_in size_t uRefCap)
{
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstObj = NULL;
  char *pcVJson = NULL;
  size_t uVLen = 0u;
  char acTargetRef[BF_VOICE_REF_CAP];
  int iRc = DM_OK;

  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  bf_str_copy(acTargetRef, sizeof(acTargetRef),
              ('\0' != pcRefID[0]) ? pcRefID : BF_VOICE_VAULT_REF_DEFAULT);

  pstDoc = dm_json_mut_new(DM_TRUE);
  pstObj = (NULL != pstDoc) ? dm_json_mut_obj(pstDoc) : NULL;
  if ((NULL == pstDoc) || (NULL == pstObj))
  {
    if (NULL != pstDoc)
    {
      dm_json_mut_free(pstDoc);
    }
    return DM_ALLOC;
  }
  dm_json_mut_set_root(pstDoc, pstObj);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "ref_id", acTargetRef);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "scope", "voice.asr");
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "note", "voice asr api key");
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "secret", pcApiKey);

  pcVJson = dm_json_write_sensitive(pstDoc, &uVLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcVJson)
  {
    return DM_ALLOC;
  }
  iRc = gate_vault_upsert_frame(u8Flags, (uint8 *)pcVJson, uVLen, pcRefID, uRefCap);
  dm_json_free_sensitive(pcVJson);
  return iRc;
}

static bool_t voice__cfg_stat_read(dm_in const char *pcPath, dm_out int64 *pi64Sec,
                                   dm_out int64 *pi64Nsec, dm_out int64 *pi64Size)
{
  dm_fs_st stFs;
  int iRc = 0;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stFs, 0, sizeof(stFs));
  iRc = dm_fs_stat(NULL, &stFs, pcPath, NULL);
  if (0 != iRc)
  {
    dm_fs_req_cleanup(&stFs);
    return DM_FALSE;
  }
  {
    const dm_stat_st *pstSb = dm_fs_get_statbuf(&stFs);
    *pi64Sec = (int64)pstSb->st_mtim.tv_sec;
    *pi64Nsec = (int64)pstSb->st_mtim.tv_nsec;
    *pi64Size = (int64)pstSb->st_size;
  }
  dm_fs_req_cleanup(&stFs);
  return DM_TRUE;
}

static void voice__cfg_record_stat(void)
{
  int64 i64Sec = 0;
  int64 i64Nsec = 0;
  int64 i64Size = 0;

  if (DM_TRUE == voice__cfg_stat_read(g_stVoiceMgr.acCfgPath, &i64Sec, &i64Nsec, &i64Size))
  {
    g_stVoiceMgr.i64CfgMtimeSec = i64Sec;
    g_stVoiceMgr.i64CfgMtimeNsec = i64Nsec;
    g_stVoiceMgr.i64CfgSize = i64Size;
    g_stVoiceMgr.bCfgStatValid = DM_TRUE;
  }
}

static void voice__cfg_maybe_reload(void)
{
  int64 i64Sec = 0;
  int64 i64Nsec = 0;
  int64 i64Size = 0;
  bf_voice_asr_cfg_st stLoaded;
  int iLoadRc = DM_OK;

  if ((DM_FALSE == g_stVoiceMgr.bInited) || ('\0' == g_stVoiceMgr.acCfgPath[0]))
  {
    return;
  }
  if (DM_FALSE == voice__cfg_stat_read(g_stVoiceMgr.acCfgPath, &i64Sec, &i64Nsec, &i64Size))
  {
    return;
  }
  if ((DM_TRUE == g_stVoiceMgr.bCfgStatValid) && (i64Sec == g_stVoiceMgr.i64CfgMtimeSec) &&
      (i64Nsec == g_stVoiceMgr.i64CfgMtimeNsec) && (i64Size == g_stVoiceMgr.i64CfgSize))
  {
    return;
  }
  iLoadRc = voice__cfg_load_file(g_stVoiceMgr.acCfgPath, &stLoaded);
  g_stVoiceMgr.i64CfgMtimeSec = i64Sec;
  g_stVoiceMgr.i64CfgMtimeNsec = i64Nsec;
  g_stVoiceMgr.i64CfgSize = i64Size;
  g_stVoiceMgr.bCfgStatValid = DM_TRUE;
  if (DM_OK == iLoadRc)
  {
    g_stVoiceMgr.stCfg = stLoaded;
  }
  else
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "VOICE_ASR_RELOAD_FAIL", .i32Rc = iLoadRc}),
                "action=keep_prev");
  }
}

int bf_biz_voice_init(dm_in const char *pcDataDir)
{
  const char *pcEffDir = (NULL != pcDataDir) ? pcDataDir : "";

  if ((DM_TRUE == g_stVoiceMgr.bInited) && (0 == strcmp(g_stVoiceMgr.acDataDir, pcEffDir)))
  {
    (void)bf_biz_voice_sync_register();
    voice__lock();
    voice__cfg_maybe_reload();
    voice__unlock();
    return DM_OK;
  }
  if (DM_TRUE == g_stVoiceMgr.bMuInit)
  {
    dm_mutex_destroy(&g_stVoiceMgr.stMu);
  }
  memset(&g_stVoiceMgr, 0, sizeof(g_stVoiceMgr));
  if (0 == dm_mutex_init(&g_stVoiceMgr.stMu))
  {
    g_stVoiceMgr.bMuInit = DM_TRUE;
  }
  bf_voice__cfg_defaults(&g_stVoiceMgr.stCfg);
  if ('\0' != pcEffDir[0])
  {
    bf_str_copy(g_stVoiceMgr.acDataDir, sizeof(g_stVoiceMgr.acDataDir), pcEffDir);
    (void)snprintf(g_stVoiceMgr.acCfgPath, sizeof(g_stVoiceMgr.acCfgPath), "%s/voice_asr.json",
                   g_stVoiceMgr.acDataDir);
    if (DM_OK == voice__cfg_load_file(g_stVoiceMgr.acCfgPath, &g_stVoiceMgr.stCfg))
    {
      voice__cfg_record_stat();
    }
  }
  g_stVoiceMgr.bInited = DM_TRUE;
  (void)bf_biz_voice_sync_register();
  return DM_OK;
}

void bf_biz_voice_fini(void)
{
  bf_voice__sync_fini();
  bf_voice_http_fini();
  if (DM_TRUE == g_stVoiceMgr.bMuInit)
  {
    dm_mutex_destroy(&g_stVoiceMgr.stMu);
    g_stVoiceMgr.bMuInit = DM_FALSE;
  }
  dm_mem_zeroize(&g_stVoiceMgr, sizeof(g_stVoiceMgr));
}

int bf_voice_asr_http_status_to_rc(dm_in int32 i32HttpStatus)
{
  if ((i32HttpStatus >= 200) && (i32HttpStatus < 300))
  {
    return DM_OK;
  }
  if ((401 == i32HttpStatus) || (403 == i32HttpStatus))
  {
    return DM_PERM;
  }
  if ((400 == i32HttpStatus) || (413 == i32HttpStatus) || (422 == i32HttpStatus))
  {
    return DM_INVALID;
  }
  if (429 == i32HttpStatus)
  {
    return DM_BUSY;
  }
  if ((408 == i32HttpStatus) || (504 == i32HttpStatus))
  {
    return DM_TIMEOUT;
  }
  if ((i32HttpStatus >= 400) && (i32HttpStatus < 500))
  {
    return DM_INVALID;
  }
  return DM_IO;
}

void bf_voice_asr_local_ready_get(dm_out bool_t *pbReadyOut, dm_out int64 *pi64CheckedMsOut)
{
  voice__lock();
  if (NULL != pbReadyOut)
  {
    *pbReadyOut = g_stVoiceMgr.bLocalAsrReady;
  }
  if (NULL != pi64CheckedMsOut)
  {
    *pi64CheckedMsOut = g_stVoiceMgr.i64LocalAsrCheckedMs;
  }
  voice__unlock();
}

static void voice__note_local_ready(dm_in bool_t bReady)
{
  voice__lock();
  if (0 == strcmp(g_stVoiceMgr.stCfg.acMode, "local"))
  {
    g_stVoiceMgr.bLocalAsrReady = bReady;
    g_stVoiceMgr.i64LocalAsrCheckedMs = bf_now_utc_ms();
  }
  voice__unlock();
}

static void voice__cfg_snapshot_locked_reload(dm_out bf_voice_asr_cfg_st *pstOut)
{
  voice__lock();
  if (DM_FALSE == g_stVoiceMgr.bInited)
  {
    bf_voice__cfg_defaults(pstOut);
  }
  else
  {
    voice__cfg_maybe_reload();
    *pstOut = g_stVoiceMgr.stCfg;
  }
  voice__unlock();
}

int bf_voice_asr_cfg_get(dm_out bf_voice_asr_cfg_st *pstOut)
{
  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  voice__cfg_snapshot_locked_reload(pstOut);
  pstOut->bHasApiKey = voice__vault_has_key(voice__effective_vault_ref(pstOut));
  if ((DM_TRUE == pstOut->bHasApiKey) && ('\0' == pstOut->acVaultRefID[0]))
  {
    bf_str_copy(pstOut->acVaultRefID, sizeof(pstOut->acVaultRefID), BF_VOICE_VAULT_REF_DEFAULT);
  }
  return DM_OK;
}

static int voice__apply_patch_fields(dm_io bf_voice_asr_cfg_st *pstNext,
                                     dm_in const bf_voice_asr_cfg_patch_st *pstPatch)
{
  if (DM_TRUE == pstPatch->bHasEnabled)
  {
    pstNext->bEnabled = pstPatch->bEnabled;
  }
  if ((DM_TRUE == pstPatch->bHasMode) && (NULL != pstPatch->pcMode))
  {
    if ((0 != strcmp(pstPatch->pcMode, "local")) && (0 != strcmp(pstPatch->pcMode, "cloud")))
    {
      return DM_INVALID;
    }
    bf_str_copy(pstNext->acMode, sizeof(pstNext->acMode), pstPatch->pcMode);
  }
  if (DM_TRUE == pstPatch->bHasEndpointUrl)
  {
    bf_str_copy(pstNext->acEndpointUrl, sizeof(pstNext->acEndpointUrl),
                (NULL != pstPatch->pcEndpointUrl) ? pstPatch->pcEndpointUrl : "");
  }
  if (DM_TRUE == pstPatch->bHasModel)
  {
    bf_str_copy(pstNext->acModel, sizeof(pstNext->acModel),
                (NULL != pstPatch->pcModel) ? pstPatch->pcModel : "");
  }
  if (DM_TRUE == pstPatch->bHasLanguage)
  {
    bf_str_copy(pstNext->acLanguage, sizeof(pstNext->acLanguage),
                (NULL != pstPatch->pcLanguage) ? pstPatch->pcLanguage : "");
  }
  if (DM_TRUE == pstPatch->bHasTimeoutMs)
  {
    pstNext->u32TimeoutMs = bf_voice__clamp_timeout(pstPatch->u32TimeoutMs);
  }
  if (DM_TRUE == pstPatch->bHasFormatBullets)
  {
    pstNext->bFormatBullets = pstPatch->bFormatBullets;
  }
  if (DM_TRUE == pstPatch->bHasPreferredMic)
  {
    bf_str_copy(pstNext->acPreferredMic, sizeof(pstNext->acPreferredMic),
                (NULL != pstPatch->pcPreferredMic) ? pstPatch->pcPreferredMic : "");
  }
  if (DM_TRUE == pstPatch->bHasPauseShortMs)
  {
    if ((pstPatch->u32PauseShortMs < 200u) || (pstPatch->u32PauseShortMs > 3000u))
      return DM_INVALID;
    pstNext->u32PauseShortMs = pstPatch->u32PauseShortMs;
  }
  if (DM_TRUE == pstPatch->bHasPauseLongMs)
  {
    if ((pstPatch->u32PauseLongMs < 300u) || (pstPatch->u32PauseLongMs > 5000u))
      return DM_INVALID;
    pstNext->u32PauseLongMs = pstPatch->u32PauseLongMs;
  }
  if (DM_TRUE == pstPatch->bHasSnrOnDb)
  {
    if ((pstPatch->fSnrOnDb < 2.0f) || (pstPatch->fSnrOnDb > 24.0f))
      return DM_INVALID;
    pstNext->fSnrOnDb = pstPatch->fSnrOnDb;
  }
  if (DM_TRUE == pstPatch->bHasSnrOffDb)
  {
    if ((pstPatch->fSnrOffDb < 1.0f) || (pstPatch->fSnrOffDb > 20.0f))
      return DM_INVALID;
    pstNext->fSnrOffDb = pstPatch->fSnrOffDb;
  }
  if (DM_TRUE == pstPatch->bHasProxyDeviceID)
  {
    bf_str_copy(pstNext->acProxyDeviceID, sizeof(pstNext->acProxyDeviceID),
                (NULL != pstPatch->pcProxyDeviceID) ? pstPatch->pcProxyDeviceID : "");
  }
  if (DM_TRUE == pstPatch->bHasProxyPolicy)
  {
    if (DM_FALSE == bf_voice__policy_is_valid(pstPatch->pcProxyPolicy))
    {
      return DM_INVALID;
    }
    bf_str_copy(pstNext->acProxyPolicy, sizeof(pstNext->acProxyPolicy), pstPatch->pcProxyPolicy);
  }
  if (DM_TRUE == pstPatch->bHasFallbackDeviceIDs)
  {
    uint32 u32I = 0u;
    uint32 u32Lim = (pstPatch->u32FallbackCount < BF_VOICE_FALLBACK_MAX)
                        ? pstPatch->u32FallbackCount
                        : BF_VOICE_FALLBACK_MAX;
    memset(pstNext->aacFallbackDeviceIDs, 0, sizeof(pstNext->aacFallbackDeviceIDs));
    pstNext->u32FallbackCount = 0u;
    for (u32I = 0u; u32I < u32Lim; u32I++)
    {
      bf_voice__append_fallback_dedup(pstNext, pstPatch->apcFallbackDeviceIDs[u32I]);
    }
  }
  return DM_OK;
}

static void voice__vault_delete_all(dm_in const char *pcCurRef)
{
  if ((NULL != pcCurRef) && ('\0' != pcCurRef[0]))
  {
    (void)gate_vault_delete(pcCurRef);
  }
  if ((NULL == pcCurRef) || (0 != strcmp(pcCurRef, BF_VOICE_VAULT_REF_DEFAULT)))
  {
    (void)gate_vault_delete(BF_VOICE_VAULT_REF_DEFAULT);
  }
}

int bf_voice_asr_cfg_set(dm_in const bf_voice_asr_cfg_patch_st *pstPatch,
                         dm_out bf_voice_asr_cfg_st *pstOut)
{
  bf_voice_asr_cfg_st stNext;
  int64 i64NowMs = 0;
  int iRc = DM_OK;

  if (NULL == pstPatch)
  {
    return DM_INVALID;
  }
  voice__lock();
  if (DM_FALSE == g_stVoiceMgr.bInited)
  {
    bf_voice__cfg_defaults(&g_stVoiceMgr.stCfg);
    g_stVoiceMgr.bInited = DM_TRUE;
  }
  stNext = g_stVoiceMgr.stCfg;
  voice__unlock();

  iRc = voice__apply_patch_fields(&stNext, pstPatch);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (('\0' != stNext.acEndpointUrl[0]) ||
      ((DM_TRUE == stNext.bEnabled) && ('\0' == stNext.acProxyDeviceID[0])))
  {
    iRc = bf_voice_check_asr_url(stNext.acEndpointUrl);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  if (DM_TRUE == pstPatch->bClearApiKey)
  {
    voice__vault_delete_all(stNext.acVaultRefID);
    stNext.acVaultRefID[0] = '\0';
    stNext.bHasApiKey = DM_FALSE;
  }
  else if ((NULL != pstPatch->pcApiKey) && ('\0' != pstPatch->pcApiKey[0]))
  {
    iRc = voice__store_api_key_vault(pstPatch->u8FrameFlags, pstPatch->pcApiKey,
                                     stNext.acVaultRefID, sizeof(stNext.acVaultRefID));
    if (DM_OK != iRc)
    {
      return iRc;
    }
    if ('\0' == stNext.acVaultRefID[0])
    {
      bf_str_copy(stNext.acVaultRefID, sizeof(stNext.acVaultRefID), BF_VOICE_VAULT_REF_DEFAULT);
    }
    stNext.bHasApiKey = DM_TRUE;
  }
  else
  {
    stNext.bHasApiKey = voice__vault_has_key(voice__effective_vault_ref(&stNext));
  }

  i64NowMs = bf_now_utc_ms();
  stNext.i64UpdatedMs = (i64NowMs > stNext.i64UpdatedMs) ? i64NowMs : (stNext.i64UpdatedMs + 1);
  voice__lock();
  iRc = voice__cfg_save_file(g_stVoiceMgr.acCfgPath, &stNext);
  if (DM_OK == iRc)
  {
    g_stVoiceMgr.stCfg = stNext;
    voice__cfg_record_stat();
  }
  voice__unlock();
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bf_voice__sync_notify_changed(&stNext);
  bf_voice__sync_emit_cfg_updated(&stNext);
  if (NULL != pstOut)
  {
    *pstOut = stNext;
  }
  return DM_OK;
}

int bf_voice_asr_vault_replica_apply(dm_in uint8 u8FrameFlags, dm_in const char *pcApiKeyOpt,
                                     dm_in bool_t bClearApiKey,
                                     dm_out bf_voice_asr_cfg_st *pstOutOpt)
{
  bf_voice_asr_cfg_st stNext;
  int iRc = DM_OK;

  if (0u == (u8FrameFlags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  voice__lock();
  if (DM_FALSE == g_stVoiceMgr.bInited)
  {
    bf_voice__cfg_defaults(&g_stVoiceMgr.stCfg);
    g_stVoiceMgr.bInited = DM_TRUE;
  }
  voice__cfg_maybe_reload();
  stNext = g_stVoiceMgr.stCfg;
  voice__unlock();

  if (DM_TRUE == bClearApiKey)
  {
    voice__vault_delete_all(stNext.acVaultRefID);
    stNext.acVaultRefID[0] = '\0';
    stNext.bHasApiKey = DM_FALSE;
  }
  else if ((NULL != pcApiKeyOpt) && ('\0' != pcApiKeyOpt[0]))
  {
    iRc = voice__store_api_key_vault(u8FrameFlags, pcApiKeyOpt, stNext.acVaultRefID,
                                     sizeof(stNext.acVaultRefID));
    if (DM_OK != iRc)
    {
      return iRc;
    }
    if ('\0' == stNext.acVaultRefID[0])
    {
      bf_str_copy(stNext.acVaultRefID, sizeof(stNext.acVaultRefID), BF_VOICE_VAULT_REF_DEFAULT);
    }
    stNext.bHasApiKey = DM_TRUE;
  }
  else
  {
    return DM_INVALID;
  }

  voice__lock();
  iRc = voice__cfg_save_file(g_stVoiceMgr.acCfgPath, &stNext);
  if (DM_OK == iRc)
  {
    g_stVoiceMgr.stCfg = stNext;
    voice__cfg_record_stat();
  }
  voice__unlock();
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bf_voice__sync_emit_cfg_updated(&stNext);
  if (NULL != pstOutOpt)
  {
    *pstOutOpt = stNext;
  }
  return DM_OK;
}

int bf_voice__cfg_snapshot_for_sync(dm_out bf_voice_asr_cfg_st *pstOut)
{
  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  voice__lock();
  if (DM_FALSE == g_stVoiceMgr.bInited)
  {
    bf_voice__cfg_defaults(pstOut);
  }
  else
  {
    *pstOut = g_stVoiceMgr.stCfg;
  }
  voice__unlock();
  return DM_OK;
}

int bf_voice__cfg_apply_remote_sync(dm_in const bf_voice_asr_cfg_st *pstRemote,
                                    dm_out bool_t *pbAppliedOut)
{
  bf_voice_asr_cfg_st stNext;
  int iRc = DM_OK;

  if (NULL != pbAppliedOut)
  {
    *pbAppliedOut = DM_FALSE;
  }
  if (NULL == pstRemote)
  {
    return DM_INVALID;
  }
  voice__lock();
  if (DM_FALSE == g_stVoiceMgr.bInited)
  {
    bf_voice__cfg_defaults(&g_stVoiceMgr.stCfg);
    g_stVoiceMgr.bInited = DM_TRUE;
  }
  if (pstRemote->i64UpdatedMs <= g_stVoiceMgr.stCfg.i64UpdatedMs)
  {
    voice__unlock();
    return DM_OK;
  }
  stNext = g_stVoiceMgr.stCfg;
  stNext.bEnabled = pstRemote->bEnabled;
  bf_str_copy(stNext.acMode, sizeof(stNext.acMode),
              (0 == strcmp(pstRemote->acMode, "cloud")) ? "cloud" : "local");
  if (('\0' != pstRemote->acEndpointUrl[0]) || ('\0' == pstRemote->acProxyDeviceID[0]))
  {
    bf_str_copy(stNext.acEndpointUrl, sizeof(stNext.acEndpointUrl), pstRemote->acEndpointUrl);
  }
  bf_str_copy(stNext.acModel, sizeof(stNext.acModel), pstRemote->acModel);
  bf_str_copy(stNext.acLanguage, sizeof(stNext.acLanguage), pstRemote->acLanguage);
  stNext.u32TimeoutMs = bf_voice__clamp_timeout(pstRemote->u32TimeoutMs);
  stNext.bFormatBullets = pstRemote->bFormatBullets;
  stNext.u32PauseShortMs =
      ((pstRemote->u32PauseShortMs >= 200u) && (pstRemote->u32PauseShortMs <= 3000u))
          ? pstRemote->u32PauseShortMs
          : BF_VOICE_PAUSE_SHORT_DEFAULT_MS;
  stNext.u32PauseLongMs =
      ((pstRemote->u32PauseLongMs >= 300u) && (pstRemote->u32PauseLongMs <= 5000u))
          ? pstRemote->u32PauseLongMs
          : BF_VOICE_PAUSE_LONG_DEFAULT_MS;
  stNext.fSnrOnDb = ((pstRemote->fSnrOnDb >= 2.0f) && (pstRemote->fSnrOnDb <= 24.0f))
                        ? pstRemote->fSnrOnDb
                        : BF_VOICE_SNR_ON_DEFAULT_DB;
  stNext.fSnrOffDb = ((pstRemote->fSnrOffDb >= 1.0f) && (pstRemote->fSnrOffDb <= 20.0f))
                         ? pstRemote->fSnrOffDb
                         : BF_VOICE_SNR_OFF_DEFAULT_DB;
  bf_str_copy(stNext.acProxyDeviceID, sizeof(stNext.acProxyDeviceID), pstRemote->acProxyDeviceID);
  bf_str_copy(stNext.acProxyPolicy, sizeof(stNext.acProxyPolicy),
              (DM_TRUE == bf_voice__policy_is_valid(pstRemote->acProxyPolicy))
                  ? pstRemote->acProxyPolicy
                  : BF_VOICE_POLICY_AUTO_FAILOVER);
  memset(stNext.aacFallbackDeviceIDs, 0, sizeof(stNext.aacFallbackDeviceIDs));
  stNext.u32FallbackCount = 0u;
  {
    uint32 u32I = 0u;
    for (u32I = 0u; (u32I < pstRemote->u32FallbackCount) && (u32I < BF_VOICE_FALLBACK_MAX); u32I++)
    {
      bf_voice__append_fallback_dedup(&stNext, pstRemote->aacFallbackDeviceIDs[u32I]);
    }
  }
  stNext.i64UpdatedMs = pstRemote->i64UpdatedMs;
  iRc = voice__cfg_save_file(g_stVoiceMgr.acCfgPath, &stNext);
  if (DM_OK == iRc)
  {
    g_stVoiceMgr.stCfg = stNext;
    voice__cfg_record_stat();
  }
  voice__unlock();
  if ((DM_OK == iRc) && (NULL != pbAppliedOut))
  {
    *pbAppliedOut = DM_TRUE;
  }
  return iRc;
}

static void voice__gen_boundary(dm_out char acOut[BF_VOICE_BOUNDARY_CAP])
{
  uint8 au8Rand[8] = {0};
  char acHex[17] = {0};

  if (DM_OK != dm_crypto_random(au8Rand, sizeof(au8Rand)))
  {
    uint64 u64Now = dm_hrtime();
    memcpy(au8Rand, &u64Now, sizeof(au8Rand));
  }
  (void)dm_hex_encode(au8Rand, sizeof(au8Rand), acHex, sizeof(acHex), DM_HEX_FLAG_LOWER);
  (void)snprintf(acOut, BF_VOICE_BOUNDARY_CAP, "----BotFlowASRBoundary%s", acHex);
}

static void voice__append_sanitized_err(dm_in const char *pcIn, dm_in size_t uInLen,
                                        dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uI = 0u;
  size_t uOut = 0u;
  size_t uMax = 140u;
  bool_t bPrevSpace = DM_TRUE;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if ((NULL == pcIn) || (0u == uInLen))
  {
    return;
  }
  if (uMax >= uCap)
  {
    uMax = uCap - 1u;
  }
  for (uI = 0u; (uI < uInLen) && ('\0' != pcIn[uI]) && (uOut < uMax); uI++)
  {
    uint8 u8Ch = (uint8)pcIn[uI];
    if (('\r' == (char)u8Ch) || ('\n' == (char)u8Ch) || ('\t' == (char)u8Ch) || (' ' == (char)u8Ch))
    {
      if (DM_FALSE == bPrevSpace)
      {
        pcOut[uOut++] = ' ';
        bPrevSpace = DM_TRUE;
      }
    }
    else if ((u8Ch >= 0x20u) && (0x7Fu != u8Ch))
    {
      pcOut[uOut++] = (char)u8Ch;
      bPrevSpace = DM_FALSE;
    }
  }
  while ((uOut > 0u) && (' ' == pcOut[uOut - 1u]))
  {
    uOut--;
  }
  uOut = dm_utf8_safe_len(pcOut, uOut, uOut);
  pcOut[uOut] = '\0';
}

static void voice__format_http_err(dm_in int32 i32HttpStatus, dm_in const char *pcBody,
                                   dm_in size_t uBodyLen, dm_out char *pcOut, dm_in size_t uCap)
{
  char acDetail[160];

  memset(acDetail, 0, sizeof(acDetail));
  if ((NULL != pcBody) && (uBodyLen > 0u))
  {
    dm_json_doc_t *pstDoc = dm_json_read(pcBody, uBodyLen, BF_VOICE_HTTP_RESP_MAX, NULL);
    if (NULL != pstDoc)
    {
      const dm_json_val_t *pstRoot = dm_json_doc_root(pstDoc);
      const char *pcMsg = dm_json_str(pstRoot, "/detail", NULL);
      if ((NULL == pcMsg) || ('\0' == pcMsg[0]))
      {
        pcMsg = dm_json_str(pstRoot, "/error/message", NULL);
      }
      if ((NULL == pcMsg) || ('\0' == pcMsg[0]))
      {
        pcMsg = dm_json_str(pstRoot, "/message", NULL);
      }
      if ((NULL == pcMsg) || ('\0' == pcMsg[0]))
      {
        pcMsg = dm_json_str(pstRoot, "/error", NULL);
      }
      if ((NULL != pcMsg) && ('\0' != pcMsg[0]))
      {
        voice__append_sanitized_err(pcMsg, strlen(pcMsg), acDetail, sizeof(acDetail));
      }
      dm_json_doc_free(pstDoc);
    }
    if ('\0' == acDetail[0])
    {
      voice__append_sanitized_err(pcBody, uBodyLen, acDetail, sizeof(acDetail));
    }
  }

  if ('\0' != acDetail[0])
  {
    (void)snprintf(pcOut, uCap, "HTTP %d: %s", (int)i32HttpStatus, acDetail);
  }
  else
  {
    (void)snprintf(pcOut, uCap, "HTTP %d", (int)i32HttpStatus);
  }
}

typedef struct voice_test_ctx
{
  uint64 u64StartNs;
  bf_voice_asr_test_cb pfDone;
  void *pvUser;
} voice_test_ctx_st;

static void voice__on_test_http_done(dm_in int iRc, dm_in int32 i32HttpStatus,
                                     dm_in const char *pcBody, dm_in size_t uBodyLen,
                                     dm_in const char *pcErrMsg, dm_io void *pvUser)
{
  voice_test_ctx_st *pstC = (voice_test_ctx_st *)pvUser;
  bf_voice_asr_test_res_st stRes;
  char acText[256];
  int iEmitRc = DM_OK;

  memset(&stRes, 0, sizeof(stRes));
  stRes.i32HttpStatus = i32HttpStatus;
  stRes.i64LatencyMs = (int64)((dm_hrtime() - pstC->u64StartNs) / 1000000u);

  if (DM_OK != iRc)
  {
    iEmitRc = iRc;
    stRes.bOk = DM_FALSE;
    bf_str_copy(stRes.acMessage, sizeof(stRes.acMessage),
                ((NULL != pcErrMsg) && ('\0' != pcErrMsg[0])) ? pcErrMsg : "request failed");
    voice__note_local_ready(DM_FALSE);
  }
  else if ((i32HttpStatus < 200) || (i32HttpStatus >= 300))
  {
    iEmitRc = bf_voice_asr_http_status_to_rc(i32HttpStatus);
    stRes.bOk = DM_FALSE;
    voice__format_http_err(i32HttpStatus, pcBody, uBodyLen, stRes.acMessage,
                           sizeof(stRes.acMessage));
    if ((0 == i32HttpStatus) || (i32HttpStatus >= 500))
    {
      voice__note_local_ready(DM_FALSE);
    }
  }
  else if (DM_OK != bf_voice_parse_response(pcBody, uBodyLen, acText, sizeof(acText)))
  {
    iEmitRc = DM_INVALID;
    stRes.bOk = DM_FALSE;
    bf_str_copy(stRes.acMessage, sizeof(stRes.acMessage), "unexpected ASR JSON response");
  }
  else
  {
    iEmitRc = DM_OK;
    stRes.bOk = DM_TRUE;
    bf_str_copy(stRes.acMessage, sizeof(stRes.acMessage), "ok");
    voice__note_local_ready(DM_TRUE);
  }

  if (NULL != pstC->pfDone)
  {
    pstC->pfDone(iEmitRc, &stRes, pstC->pvUser);
  }
  dm_free_tag(pstC);
}

int bf_voice_asr_test(dm_in const bf_voice_asr_test_req_st *pstReq,
                      dm_in bf_voice_asr_test_cb pfDone, dm_io void *pvUser)
{
  const char *pcUrl = NULL;
  const char *pcModel = NULL;
  bf_voice_asr_cfg_st stCfg;
  const char *pcLang = NULL;
  uint32 u32Timeout = 0u;
  uint8 *pu8Wav = NULL;
  size_t uWavLen = BF_VOICE_WAV_HDR_LEN + (BF_VOICE_TEST_SILENCE_SAMPLES * 2u);
  char acBoundary[BF_VOICE_BOUNDARY_CAP];
  char acContentType[128];
  char acKey[BF_VOICE_KEY_PLAIN_CAP];
  size_t uKeyLen = 0u;
  bf_voice_mp_in_st stMp;
  uint8 *pu8Body = NULL;
  size_t uBodyLen = 0u;
  bf_voice_http_req_st stHttp;
  voice_test_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if (NULL == pfDone)
  {
    return DM_INVALID;
  }
  voice__cfg_snapshot_locked_reload(&stCfg);
  pcUrl = ((NULL != pstReq) && (NULL != pstReq->pcEndpointUrlOpt) &&
           ('\0' != pstReq->pcEndpointUrlOpt[0]))
              ? pstReq->pcEndpointUrlOpt
              : stCfg.acEndpointUrl;
  pcModel = ((NULL != pstReq) && (NULL != pstReq->pcModelOpt)) ? pstReq->pcModelOpt : stCfg.acModel;
  pcLang = ((NULL != pstReq) && (NULL != pstReq->pcLanguageOpt)) ? pstReq->pcLanguageOpt
                                                                 : stCfg.acLanguage;
  u32Timeout = ((NULL != pstReq) && (pstReq->u32TimeoutMsOpt > 0u))
                   ? bf_voice__clamp_timeout(pstReq->u32TimeoutMsOpt)
                   : bf_voice__clamp_timeout(stCfg.u32TimeoutMs);

  iRc = bf_voice_check_asr_url(pcUrl);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  pu8Wav = (uint8 *)dm_calloc_tag(1u, uWavLen, BF_MEM_TAG_HTTP);
  if (NULL == pu8Wav)
  {
    return DM_ALLOC;
  }
  iRc = bf_voice_encode_wav_hdr(BF_VOICE_TEST_SILENCE_SAMPLES * 2u, BF_VOICE_SAMPLE_RATE, pu8Wav);
  if (DM_OK != iRc)
  {
    dm_free_tag(pu8Wav);
    return iRc;
  }

  voice__gen_boundary(acBoundary);
  (void)snprintf(acContentType, sizeof(acContentType), "multipart/form-data; boundary=%s",
                 acBoundary);
  memset(&stMp, 0, sizeof(stMp));
  stMp.pu8Audio = pu8Wav;
  stMp.uAudioLen = uWavLen;
  stMp.pcFilename = "probe.wav";
  stMp.pcMimeType = "audio/wav";
  stMp.pcModel = pcModel;
  stMp.pcLanguage = pcLang;
  stMp.pcBoundary = acBoundary;
  iRc = bf_voice_build_multipart(&stMp, &pu8Body, &uBodyLen);
  dm_free_tag(pu8Wav);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  pstC = (voice_test_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    dm_free_tag(pu8Body);
    return DM_ALLOC;
  }
  pstC->u64StartNs = dm_hrtime();
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;

  memset(acKey, 0, sizeof(acKey));
  (void)gate_vault_fetch_for_fill(voice__effective_vault_ref(&stCfg), acKey, sizeof(acKey),
                                  &uKeyLen);
  memset(&stHttp, 0, sizeof(stHttp));
  stHttp.pcUrl = pcUrl;
  stHttp.pcBearerOpt = ('\0' != acKey[0]) ? acKey : NULL;
  stHttp.pcContentType = acContentType;
  stHttp.pu8Body = pu8Body;
  stHttp.uBodyLen = uBodyLen;
  stHttp.u32TimeoutMs = u32Timeout;

  iRc = bf_voice_http_post(&stHttp, voice__on_test_http_done, pstC);
  dm_mem_zeroize(acKey, sizeof(acKey));
  dm_free_tag(pu8Body);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
  }
  return iRc;
}

typedef struct voice_transcribe_ctx
{
  uint64 u64StartNs;
  bool_t bFormatBullets;
  char acModel[BF_VOICE_MODEL_CAP];
  bf_voice_asr_transcribe_cb pfDone;
  void *pvUser;
} voice_transcribe_ctx_st;

static void voice__on_transcribe_http_done(dm_in int iRc, dm_in int32 i32HttpStatus,
                                           dm_in const char *pcBody, dm_in size_t uBodyLen,
                                           dm_in const char *pcErrMsg, dm_io void *pvUser)
{
  voice_transcribe_ctx_st *pstC = (voice_transcribe_ctx_st *)pvUser;
  bf_voice_asr_transcribe_res_st *pstRes =
      (bf_voice_asr_transcribe_res_st *)dm_calloc_tag(1u, sizeof(*pstRes), DM_MEM_TAG_SCENARIO);
  int iEmitRc = DM_OK;

  if (NULL == pstRes)
  {
    if (NULL != pstC->pfDone)
    {
      pstC->pfDone(DM_ALLOC, NULL, pstC->pvUser);
    }
    dm_free_tag(pstC);
    return;
  }
  pstRes->i32HttpStatus = i32HttpStatus;
  pstRes->i64LatencyMs = (int64)((dm_hrtime() - pstC->u64StartNs) / 1000000u);
  bf_str_copy(pstRes->acModel, sizeof(pstRes->acModel), pstC->acModel);

  if (DM_OK != iRc)
  {
    iEmitRc = iRc;
    bf_str_copy(pstRes->acErrMsg, sizeof(pstRes->acErrMsg),
                ((NULL != pcErrMsg) && ('\0' != pcErrMsg[0])) ? pcErrMsg : "ASR HTTP failed");
    voice__note_local_ready(DM_FALSE);
  }
  else if ((i32HttpStatus < 200) || (i32HttpStatus >= 300))
  {
    iEmitRc = bf_voice_asr_http_status_to_rc(i32HttpStatus);
    voice__format_http_err(i32HttpStatus, pcBody, uBodyLen, pstRes->acErrMsg,
                           sizeof(pstRes->acErrMsg));
    if ((0 == i32HttpStatus) || (i32HttpStatus >= 500))
    {
      voice__note_local_ready(DM_FALSE);
    }
  }
  else
  {
    iEmitRc =
        bf_voice_parse_response(pcBody, uBodyLen, pstRes->acRawText, sizeof(pstRes->acRawText));
    if (DM_OK == iEmitRc)
    {
      pstRes->bOk = DM_TRUE;
      voice__note_local_ready(DM_TRUE);
      if (DM_TRUE == pstC->bFormatBullets)
      {
        (void)bf_voice_format_list_newlines(pstRes->acRawText, NULL, NULL, pstRes->acText,
                                            sizeof(pstRes->acText));
      }
      else
      {
        bf_str_copy(pstRes->acText, sizeof(pstRes->acText), pstRes->acRawText);
      }
    }
    else
    {
      bf_str_copy(pstRes->acErrMsg, sizeof(pstRes->acErrMsg), "failed to parse ASR response");
    }
  }

  if (NULL != pstC->pfDone)
  {
    pstC->pfDone(iEmitRc, pstRes, pstC->pvUser);
  }
  dm_free_tag(pstRes);
  dm_free_tag(pstC);
}

static int voice__wrap_pcm16_wav(dm_in const int16 *pi16Samples, dm_in size_t uSampleCount,
                                 dm_in uint32 u32SampleRate, dm_in bool_t bBypassSilenceGate,
                                 dm_out uint8 **ppu8AudioOut, dm_out size_t *puAudioLenOut,
                                 dm_out bool_t *pbSkippedSilenceOut)
{
  uint32 u32Rate = (0u == u32SampleRate) ? BF_VOICE_SAMPLE_RATE : u32SampleRate;
  size_t uRawLen = uSampleCount * sizeof(int16);
  size_t uMaxPcm = (size_t)u32Rate * 2u * BF_VOICE_MAX_SECONDS;
  size_t uMinPcm = (size_t)u32Rate * 2u / 10u;
  uint8 *pu8Wav = NULL;
  int iRc = DM_OK;

  *pbSkippedSilenceOut = DM_FALSE;
  if ((NULL == pi16Samples) || (uRawLen < uMinPcm))
  {
    return DM_INVALID;
  }
  if ((uRawLen > BF_VOICE_MAX_PCM_BYTES) || (uRawLen > uMaxPcm))
  {
    return DM_OVERFLOW;
  }
  /* BF-867/T4-ISS-01: 唯一只读有声门控（在线 VAD 已确认开口时尾段软放行），绝不二次裁切 PCM */
  if ((DM_FALSE == bBypassSilenceGate) && (BF_VOICE_SAMPLE_RATE == u32Rate) &&
      (DM_FALSE == bf_svc_audio_vad_has_speech_pcm(pi16Samples, uSampleCount)))
  {
    *pbSkippedSilenceOut = DM_TRUE;
    return DM_OK;
  }
  pu8Wav = (uint8 *)dm_malloc_tag(BF_VOICE_WAV_HDR_LEN + uRawLen, BF_MEM_TAG_HTTP);
  if (NULL == pu8Wav)
  {
    return DM_ALLOC;
  }
  iRc = bf_voice_encode_wav_hdr(uRawLen, u32Rate, pu8Wav);
  if (DM_OK != iRc)
  {
    dm_free_tag(pu8Wav);
    return iRc;
  }
  memcpy(pu8Wav + BF_VOICE_WAV_HDR_LEN, pi16Samples, uRawLen);
  *ppu8AudioOut = pu8Wav;
  *puAudioLenOut = BF_VOICE_WAV_HDR_LEN + uRawLen;
  return DM_OK;
}

static int voice__prepare_audio_payload(dm_in const bf_voice_asr_transcribe_req_st *pstReq,
                                        dm_out uint8 **ppu8AudioOut, dm_out size_t *puAudioLenOut,
                                        dm_out const char **ppcFileOut,
                                        dm_out const char **ppcMimeOut,
                                        dm_out bool_t *pbSkippedSilenceOut)
{
  uint8 *pu8Raw = NULL;
  size_t uRawLen = 0u;
  int iRc = DM_OK;

  *pbSkippedSilenceOut = DM_FALSE;
  if ((NULL == pstReq->pcAudioB64) || (0u == pstReq->uAudioB64Len) || (NULL == pstReq->pcFormat))
  {
    return DM_INVALID;
  }
  if (pstReq->uAudioB64Len > BF_VOICE_MAX_B64_LEN)
  {
    return DM_OVERFLOW;
  }
  {
    size_t uMaxDec = ((pstReq->uAudioB64Len + 3u) / 4u) * 3u;
    size_t uAllocCap = (uMaxDec < BF_VOICE_MAX_AUDIO_BYTES) ? uMaxDec : BF_VOICE_MAX_AUDIO_BYTES;
    if (uAllocCap < 64u)
      uAllocCap = 64u;
    pu8Raw = (uint8 *)dm_malloc_tag(uAllocCap + 4u, BF_MEM_TAG_HTTP);
    if (NULL == pu8Raw)
      return DM_ALLOC;
    iRc =
        bf_voice_b64_decode(pstReq->pcAudioB64, pstReq->uAudioB64Len, pu8Raw, uAllocCap, &uRawLen);
  }
  if (DM_OK != iRc)
  {
    dm_free_tag(pu8Raw);
    return iRc;
  }

  if (0 == strcmp(pstReq->pcFormat, "pcm16le"))
  {
    if (0u != (uRawLen & 1u))
    {
      dm_free_tag(pu8Raw);
      return DM_INVALID;
    }
    iRc = voice__wrap_pcm16_wav((const int16 *)pu8Raw, uRawLen / 2u, pstReq->u32SampleRate,
                                DM_FALSE, ppu8AudioOut, puAudioLenOut, pbSkippedSilenceOut);
    dm_free_tag(pu8Raw);
    *ppcFileOut = "audio.wav";
    *ppcMimeOut = "audio/wav";
    return iRc;
  }

  if (0 == strcmp(pstReq->pcFormat, "wav"))
  {
    if ((uRawLen < BF_VOICE_WAV_HDR_LEN) || (0 != memcmp(pu8Raw, "RIFF", 4u)))
    {
      dm_free_tag(pu8Raw);
      return DM_INVALID;
    }
    /* BF-867: 只读有声门控，绝不回写/截断 WAV 载荷 */
    if ((uRawLen > BF_VOICE_WAV_HDR_LEN) && (0u == ((uRawLen - BF_VOICE_WAV_HDR_LEN) & 1u)) &&
        (1u == pu8Raw[22]) && (16u == pu8Raw[34]) && (0x80u == pu8Raw[24]) && (0x3Eu == pu8Raw[25]))
    {
      if (DM_FALSE ==
          bf_svc_audio_vad_has_speech_pcm((const int16 *)(pu8Raw + BF_VOICE_WAV_HDR_LEN),
                                          (uRawLen - BF_VOICE_WAV_HDR_LEN) / 2u))
      {
        dm_free_tag(pu8Raw);
        *pbSkippedSilenceOut = DM_TRUE;
        return DM_OK;
      }
    }
    *ppu8AudioOut = pu8Raw;
    *puAudioLenOut = uRawLen;
    *ppcFileOut = "audio.wav";
    *ppcMimeOut = "audio/wav";
    return DM_OK;
  }
  if ((0 == strcmp(pstReq->pcFormat, "webm")) || (0 == strcmp(pstReq->pcFormat, "mp3")))
  {
    if (0u == uRawLen)
    {
      dm_free_tag(pu8Raw);
      return DM_INVALID;
    }
    *ppu8AudioOut = pu8Raw;
    *puAudioLenOut = uRawLen;
    *ppcFileOut = (0 == strcmp(pstReq->pcFormat, "webm")) ? "audio.webm" : "audio.mp3";
    *ppcMimeOut = (0 == strcmp(pstReq->pcFormat, "webm")) ? "audio/webm" : "audio/mpeg";
    return DM_OK;
  }
  dm_free_tag(pu8Raw);
  return DM_INVALID;
}

static int voice__submit_audio_http(dm_in const bf_voice_asr_cfg_st *pstCfg,
                                    dm_in const char *pcUrl, dm_in const char *pcLangOpt,
                                    dm_in const char *pcPromptOpt, dm_in bool_t bFormatBullets,
                                    dm_in const uint8 *pu8Audio, dm_in size_t uAudioLen,
                                    dm_in const char *pcFile, dm_in const char *pcMime,
                                    dm_in bool_t bSkippedSilence, dm_in uint64 u64StartNs,
                                    dm_in bf_voice_asr_transcribe_cb pfDone, dm_io void *pvUser)
{
  const char *pcLang = NULL;
  char acBoundary[BF_VOICE_BOUNDARY_CAP];
  char acContentType[128];
  char acKey[BF_VOICE_KEY_PLAIN_CAP];
  size_t uKeyLen = 0u;
  bf_voice_mp_in_st stMp;
  uint8 *pu8Body = NULL;
  size_t uBodyLen = 0u;
  bf_voice_http_req_st stHttp;
  voice_transcribe_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if (DM_TRUE == bSkippedSilence)
  {
    bf_voice_asr_transcribe_res_st *pstRes =
        (bf_voice_asr_transcribe_res_st *)dm_calloc_tag(1u, sizeof(*pstRes), DM_MEM_TAG_SCENARIO);
    if (NULL == pstRes)
      return DM_ALLOC;
    pstRes->bOk = DM_TRUE;
    pstRes->bSkippedSilence = DM_TRUE;
    pstRes->i64LatencyMs = (int64)((dm_hrtime() - u64StartNs) / 1000000u);
    bf_str_copy(pstRes->acModel, sizeof(pstRes->acModel), pstCfg->acModel);
    pfDone(DM_OK, pstRes, pvUser);
    dm_free_tag(pstRes);
    return DM_OK;
  }

  pcLang = ((NULL != pcLangOpt) && ('\0' != pcLangOpt[0])) ? pcLangOpt : pstCfg->acLanguage;
  voice__gen_boundary(acBoundary);
  (void)snprintf(acContentType, sizeof(acContentType), "multipart/form-data; boundary=%s",
                 acBoundary);
  memset(&stMp, 0, sizeof(stMp));
  stMp.pu8Audio = pu8Audio;
  stMp.uAudioLen = uAudioLen;
  stMp.pcFilename = pcFile;
  stMp.pcMimeType = pcMime;
  stMp.pcModel = pstCfg->acModel;
  stMp.pcLanguage = pcLang;
  stMp.pcPrompt = pcPromptOpt;
  stMp.pcBoundary = acBoundary;

  iRc = bf_voice_build_multipart(&stMp, &pu8Body, &uBodyLen);
  if (DM_OK != iRc)
    return iRc;

  pstC = (voice_transcribe_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    dm_free_tag(pu8Body);
    return DM_ALLOC;
  }
  pstC->u64StartNs = dm_hrtime();
  pstC->bFormatBullets = bFormatBullets;
  bf_str_copy(pstC->acModel, sizeof(pstC->acModel), pstCfg->acModel);
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;

  memset(acKey, 0, sizeof(acKey));
  (void)gate_vault_fetch_for_fill(voice__effective_vault_ref(pstCfg), acKey, sizeof(acKey),
                                  &uKeyLen);
  memset(&stHttp, 0, sizeof(stHttp));
  stHttp.pcUrl = pcUrl;
  stHttp.pcBearerOpt = ('\0' != acKey[0]) ? acKey : NULL;
  stHttp.pcContentType = acContentType;
  stHttp.pu8Body = pu8Body;
  stHttp.uBodyLen = uBodyLen;
  stHttp.u32TimeoutMs = bf_voice__clamp_timeout(pstCfg->u32TimeoutMs);

  iRc = bf_voice_http_post(&stHttp, voice__on_transcribe_http_done, pstC);
  dm_mem_zeroize(acKey, sizeof(acKey));
  dm_free_tag(pu8Body);
  if (DM_OK != iRc)
    dm_free_tag(pstC);
  return iRc;
}

int bf_voice_asr_transcribe(dm_in const bf_voice_asr_transcribe_req_st *pstReq,
                            dm_in bf_voice_asr_transcribe_cb pfDone, dm_io void *pvUser)
{
  const char *pcUrl = NULL;
  uint8 *pu8Audio = NULL;
  size_t uAudioLen = 0u;
  const char *pcFile = NULL;
  const char *pcMime = NULL;
  bf_voice_asr_cfg_st stCfg;
  bool_t bSkipped = DM_FALSE;
  uint64 u64StartNs = dm_hrtime();
  int iRc = DM_OK;

  if ((NULL == pstReq) || (NULL == pfDone))
    return DM_INVALID;
  voice__cfg_snapshot_locked_reload(&stCfg);
  if ((NULL != pstReq->pcEndpointUrlOpt) && ('\0' != pstReq->pcEndpointUrlOpt[0]))
    pcUrl = pstReq->pcEndpointUrlOpt;
  else
  {
    if (DM_FALSE == stCfg.bEnabled)
      return DM_PERM;
    pcUrl = stCfg.acEndpointUrl;
  }
  iRc = bf_voice_check_asr_url(pcUrl);
  if (DM_OK != iRc)
    return iRc;
  iRc = voice__prepare_audio_payload(pstReq, &pu8Audio, &uAudioLen, &pcFile, &pcMime, &bSkipped);
  if (DM_OK != iRc)
    return iRc;
  iRc = voice__submit_audio_http(
      &stCfg, pcUrl, pstReq->pcLanguageOpt, pstReq->pcPromptOpt,
      (DM_TRUE == pstReq->bHasFormatBullets) ? pstReq->bFormatBullets : stCfg.bFormatBullets,
      pu8Audio, uAudioLen, pcFile, pcMime, bSkipped, u64StartNs, pfDone, pvUser);
  dm_free_tag(pu8Audio);
  return iRc;
}

int bf_voice__asr_transcribe_pcm_ex(dm_in const bf_voice_asr_pcm_req_st *pstReq,
                                    dm_in bool_t bBypassSilenceGate,
                                    dm_in bf_voice_asr_transcribe_cb pfDone, dm_io void *pvUser)
{
  const char *pcUrl = NULL;
  uint8 *pu8Wav = NULL;
  size_t uWavLen = 0u;
  bf_voice_asr_cfg_st stCfg;
  bool_t bSkipped = DM_FALSE;
  uint64 u64StartNs = dm_hrtime();
  int iRc = DM_OK;

  if ((NULL == pstReq) || (NULL == pfDone))
    return DM_INVALID;
  voice__cfg_snapshot_locked_reload(&stCfg);
  if ((NULL != pstReq->pcEndpointUrlOpt) && ('\0' != pstReq->pcEndpointUrlOpt[0]))
    pcUrl = pstReq->pcEndpointUrlOpt;
  else
  {
    if (DM_FALSE == stCfg.bEnabled)
      return DM_PERM;
    pcUrl = stCfg.acEndpointUrl;
  }
  iRc = bf_voice_check_asr_url(pcUrl);
  if (DM_OK != iRc)
    return iRc;
  iRc = voice__wrap_pcm16_wav(pstReq->pi16Samples, pstReq->uSampleCount, pstReq->u32SampleRate,
                              bBypassSilenceGate, &pu8Wav, &uWavLen, &bSkipped);
  if (DM_OK != iRc)
    return iRc;
  iRc = voice__submit_audio_http(
      &stCfg, pcUrl, pstReq->pcLanguageOpt, pstReq->pcPromptOpt,
      (DM_TRUE == pstReq->bHasFormatBullets) ? pstReq->bFormatBullets : stCfg.bFormatBullets,
      pu8Wav, uWavLen, "audio.wav", "audio/wav", bSkipped, u64StartNs, pfDone, pvUser);
  dm_free_tag(pu8Wav);
  return iRc;
}

int bf_voice_asr_transcribe_pcm(dm_in const bf_voice_asr_pcm_req_st *pstReq,
                                dm_in bf_voice_asr_transcribe_cb pfDone, dm_io void *pvUser)
{
  return bf_voice__asr_transcribe_pcm_ex(pstReq, DM_FALSE, pfDone, pvUser);
}
