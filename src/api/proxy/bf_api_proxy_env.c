/**
 ******************************************************************************
 * @file    bf_api_proxy_env.c
 * @brief   L4 代理池出站配置字段读写、上游厂商匹配、ACP 子进程环境指纹与 M6
 *          配额代理供应实现（归位 api/proxy，严守 BF-ARCH-01/02）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.proxy.env"

#include "bf_api_proxy_priv.h"
#include "bf_mem_tags.h"
#include "bf_proxy_templates_gen.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/crypto.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

#define BF_PROXY_OC_MAX_BYTES 7680u
#define BF_PROXY_OC_MODEL_MAX 8u

static void bf__pe_copy_str(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc)
{
  size_t uLen = 0u;
  if ((NULL == pcDst) || (0u == uCap))
  {
    return;
  }
  if (NULL == pcSrc)
  {
    pcDst[0] = '\0';
    return;
  }
  uLen = strlen(pcSrc);
  if (uLen >= uCap)
  {
    uLen = uCap - 1u;
  }
  if (uLen > 0u)
  {
    memcpy(pcDst, pcSrc, uLen);
  }
  pcDst[uLen] = '\0';
}

int bf_proxy_outbound_get_fields(dm_out bool_t *pbConfigured, dm_out char *pcUrl,
                                 dm_in size_t uUrlCap, dm_out char *pcUser, dm_in size_t uUserCap,
                                 dm_out char *pcSecretRef, dm_in size_t uRefCap,
                                 dm_out bool_t *pbHasPass, dm_out char *pcNoProxy,
                                 dm_in size_t uNoProxyCap, dm_io void *pvUser)
{
  bf_proxy_outbound_cfg_st stCfg;
  int iRc = DM_OK;

  (void)pvUser;
  memset(&stCfg, 0, sizeof(stCfg));
  iRc = bf_proxy_outbound_get(&stCfg);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (NULL != pbConfigured)
  {
    *pbConfigured = stCfg.bConfigured;
  }
  bf__pe_copy_str(pcUrl, uUrlCap, stCfg.acUrl);
  bf__pe_copy_str(pcUser, uUserCap, stCfg.acUser);
  bf__pe_copy_str(pcSecretRef, uRefCap, stCfg.acSecretRefID);
  if (NULL != pbHasPass)
  {
    *pbHasPass = stCfg.bHasPassword;
  }
  bf__pe_copy_str(pcNoProxy, uNoProxyCap, stCfg.acNoProxy);
  return DM_OK;
}

int bf_proxy_outbound_set_fields(dm_in const char *pcUrl, dm_in const char *pcUser,
                                 dm_in const char *pcSecretRef, dm_in bool_t bHasPass,
                                 dm_in const char *pcNoProxy)
{
  bf_proxy_outbound_cfg_st stCfg;
  memset(&stCfg, 0, sizeof(stCfg));
  bf__pe_copy_str(stCfg.acUrl, sizeof(stCfg.acUrl), pcUrl);
  bf__pe_copy_str(stCfg.acUser, sizeof(stCfg.acUser), pcUser);
  bf__pe_copy_str(stCfg.acSecretRefID, sizeof(stCfg.acSecretRefID), pcSecretRef);
  bf__pe_copy_str(stCfg.acNoProxy, sizeof(stCfg.acNoProxy), pcNoProxy);
  stCfg.bHasPassword = bHasPass;
  return bf_proxy_outbound_set(&stCfg, NULL, NULL);
}

bool_t bf_proxy_resolve_acp_env(dm_out char *pcProxyUrl, dm_in size_t uUrlCap,
                                dm_out char *pcNoProxy, dm_in size_t uNoProxyCap,
                                dm_io void *pvUser)
{
  bf_proxy_outbound_cfg_st stCfg;
  (void)pvUser;

  if ((NULL == pcProxyUrl) || (0u == uUrlCap))
  {
    return DM_FALSE;
  }
  pcProxyUrl[0] = '\0';
  if ((NULL != pcNoProxy) && (uNoProxyCap > 0u))
  {
    pcNoProxy[0] = '\0';
  }
  if (DM_OK != bf_proxy_outbound_build_url(pcProxyUrl, uUrlCap))
  {
    return DM_FALSE;
  }
  if ('\0' == pcProxyUrl[0])
  {
    return DM_FALSE;
  }
  memset(&stCfg, 0, sizeof(stCfg));
  if ((DM_OK == bf_proxy_outbound_get(&stCfg)) && (NULL != pcNoProxy) && (uNoProxyCap > 0u))
  {
    bf__pe_copy_str(pcNoProxy, uNoProxyCap, stCfg.acNoProxy);
  }
  return DM_TRUE;
}

static bool_t bf__pe_vendor_matches_exact(dm_in const char *pcVendor, dm_in const char *pcUpVendor)
{
  if ((NULL == pcVendor) || (NULL == pcUpVendor) || ('\0' == pcUpVendor[0]))
  {
    return DM_FALSE;
  }
  return (0 == strcmp(pcVendor, pcUpVendor)) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__pe_vendor_matches(dm_in const char *pcVendor,
                                    dm_in const bf_proxy_upstream_st *pstUp)
{
  const char *pcUpVendor = (NULL != pstUp) ? pstUp->acVendor : NULL;
  const char *pcTpl = (NULL != pstUp) ? pstUp->acTemplateID : NULL;

  if (DM_TRUE == bf__pe_vendor_matches_exact(pcVendor, pcUpVendor))
  {
    return DM_TRUE;
  }
  if ((NULL == pcVendor) || (NULL == pcUpVendor) || ('\0' == pcUpVendor[0]))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf__proxy_vendor_alias_matches(pcVendor, pcUpVendor, pcTpl))
  {
    return DM_TRUE;
  }
  if (0 == bf__proxy_strcasecmp(pcVendor, "opencode"))
  {
    const char *pcProto = bf__proxy_infer_protocol(pstUp);
    if ((0 == strcmp(pcProto, "openai_compat")) || (0 == strcmp(pcProto, "anthropic_compat")))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_proxy_resolve_api_relay(dm_in const char *pcVendor, dm_out char *pcBaseUrl,
                                  dm_in size_t uUrlCap, dm_out char *pcToken, dm_in size_t uTokCap,
                                  dm_io void *pvUser)
{
  bf_proxy_status_st stSt;
  bf_proxy_upstream_st *pastUps = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  uint16 u16Port = 0u;
  bool_t bMatched = DM_FALSE;

  (void)pvUser;
  if ((NULL == pcVendor) || ('\0' == pcVendor[0]) || (NULL == pcBaseUrl) || (0u == uUrlCap) ||
      (NULL == pcToken) || (0u == uTokCap))
  {
    return DM_FALSE;
  }
  pcBaseUrl[0] = '\0';
  pcToken[0] = '\0';
  memset(&stSt, 0, sizeof(stSt));
  if ((DM_OK != bf_proxy_status_get(&stSt)) || (DM_TRUE != stSt.bEnabled) ||
      (DM_TRUE != stSt.bListening))
  {
    return DM_FALSE;
  }
  u16Port = bf_proxy_listen_port_get();
  if (0u == u16Port)
  {
    return DM_FALSE;
  }
  pastUps = (bf_proxy_upstream_st *)dm_calloc_tag(BF_PROXY_UPSTREAM_MAX, sizeof(*pastUps),
                                                  DM_MEM_TAG_SCENARIO);
  if (NULL == pastUps)
  {
    return DM_FALSE;
  }
  if (DM_OK == bf_proxy_upstream_list(pastUps, BF_PROXY_UPSTREAM_MAX, &u32Cnt))
  {
    /* Pass 1: 显式精确 vendor 优先匹配（如 opencode 优先命中 vendor="opencode"） */
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if ((DM_TRUE == pastUps[u32I].bEnabled) &&
          (DM_TRUE == bf__pe_vendor_matches_exact(pcVendor, pastUps[u32I].acVendor)))
      {
        bMatched = DM_TRUE;
        break;
      }
    }
    /* Pass 2: 未配置显式上游时回退匹配兼容通用厂商（openai/anthropic/claude/codex） */
    if (DM_TRUE != bMatched)
    {
      for (u32I = 0u; u32I < u32Cnt; u32I++)
      {
        if ((DM_TRUE == pastUps[u32I].bEnabled) &&
            (DM_TRUE == bf__pe_vendor_matches(pcVendor, &pastUps[u32I])))
        {
          bMatched = DM_TRUE;
          break;
        }
      }
    }
  }
  dm_free_tag(pastUps);
  if (DM_TRUE != bMatched)
  {
    return DM_FALSE;
  }
  if (DM_OK != bf_proxy_token_get(pcToken, uTokCap))
  {
    pcToken[0] = '\0';
    return DM_FALSE;
  }
  (void)snprintf(pcBaseUrl, uUrlCap, "http://127.0.0.1:%u", (unsigned)u16Port);
  return DM_TRUE;
}

void bf_proxy_compute_env_fp(dm_in const char *pcVendor, dm_out char *pcFpOut, dm_in size_t uCap,
                             dm_io void *pvUser)
{
  char acProxyUrl[768];
  char acNoProxy[512];
  char acRelayUrl[256];
  char acRelayTok[128];
  char acMeta[128];
  bf_proxy_status_st stSt;
  dm_sha256_ctx_t stSha;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  char acHex[DM_SHA256_HEX_SIZE];
  bool_t bRelay = DM_FALSE;

  (void)pvUser;
  if ((NULL == pcFpOut) || (0u == uCap))
  {
    return;
  }
  pcFpOut[0] = '\0';
  memset(acProxyUrl, 0, sizeof(acProxyUrl));
  memset(acNoProxy, 0, sizeof(acNoProxy));
  memset(acRelayUrl, 0, sizeof(acRelayUrl));
  memset(acRelayTok, 0, sizeof(acRelayTok));
  memset(&stSt, 0, sizeof(stSt));
  (void)bf_proxy_resolve_acp_env(acProxyUrl, sizeof(acProxyUrl), acNoProxy, sizeof(acNoProxy),
                                 NULL);
  bRelay = bf_proxy_resolve_api_relay(pcVendor, acRelayUrl, sizeof(acRelayUrl), acRelayTok,
                                      sizeof(acRelayTok), NULL);
  (void)bf_proxy_status_get(&stSt);
  (void)snprintf(acMeta, sizeof(acMeta), "|%d|%u|%lld|%d|", (DM_TRUE == stSt.bEnabled) ? 1 : 0,
                 (unsigned)stSt.u16ListenPort, (long long)stSt.i64ConfigEpoch,
                 (DM_TRUE == bRelay) ? 1 : 0);

  dm_sha256_init(&stSha);
  (void)dm_sha256_update(&stSha, acProxyUrl, strlen(acProxyUrl) + 1u);
  (void)dm_sha256_update(&stSha, acNoProxy, strlen(acNoProxy) + 1u);
  (void)dm_sha256_update(&stSha, acRelayUrl, strlen(acRelayUrl) + 1u);
  (void)dm_sha256_update(&stSha, acMeta, strlen(acMeta));
  if ((NULL != pcVendor) && (0 == bf__proxy_strcasecmp(pcVendor, "opencode")))
  {
    char *pcOcCfg = (char *)dm_malloc_tag(BF_PROXY_OC_MAX_BYTES + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pcOcCfg)
    {
      if (DM_TRUE ==
          bf_proxy_build_opencode_config(DM_FALSE, pcOcCfg, BF_PROXY_OC_MAX_BYTES + 1u, NULL))
      {
        (void)dm_sha256_update(&stSha, pcOcCfg, strlen(pcOcCfg));
      }
      dm_crypto_zero(pcOcCfg, BF_PROXY_OC_MAX_BYTES + 1u);
      dm_free_tag(pcOcCfg);
    }
  }
  (void)dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, acHex, sizeof(acHex));
  dm_crypto_zero(acProxyUrl, sizeof(acProxyUrl));
  dm_crypto_zero(acRelayTok, sizeof(acRelayTok));
  bf__pe_copy_str(pcFpOut, (uCap < 33u) ? uCap : 33u, acHex);
}

bool_t bf_proxy_usage_cfg_get(dm_out struct bf_usage_proxy_cfg *pstOut, dm_io void *pvUser)
{
  bf_proxy_outbound_cfg_st stCfg;
  (void)pvUser;

  if (NULL == pstOut)
  {
    return DM_FALSE;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  if (DM_OK != bf_proxy_outbound_build_url(pstOut->acUrl, sizeof(pstOut->acUrl)))
  {
    return DM_FALSE;
  }
  if ('\0' == pstOut->acUrl[0])
  {
    return DM_FALSE;
  }
  memset(&stCfg, 0, sizeof(stCfg));
  if (DM_OK == bf_proxy_outbound_get(&stCfg))
  {
    bf__pe_copy_str(pstOut->acNoProxy, sizeof(pstOut->acNoProxy), stCfg.acNoProxy);
  }
  pstOut->bEnabled = DM_TRUE;
  return DM_TRUE;
}

/* ==================== GAP-B5: bf_proxy_build_opencode_config ==================== */

typedef struct oc_model_spec
{
  char acID[128];
  int64 i64Context;
  int64 i64Output;
} oc_model_spec_st;

typedef struct oc_tpl_default
{
  const char *pcMatch;
  const char *pcModelID;
  int64 i64Context;
  int64 i64Output;
} oc_tpl_default_st;

static const oc_tpl_default_st g_astOcLegacyDefaults[] = {
    {"anthropic", "claude-sonnet-4-5", 200000, 64000},
    {"openai", "gpt-5", 400000, 128000},
    {"deepseek", "deepseek-chat", 131072, 32768},
};

static bool_t oc__is_newapi_upstream(dm_in const bf_proxy_upstream_st *pstUp)
{
  return ((0 == strcmp(bf__proxy_canonical_family(pstUp->acVendor), "newapi")) ||
          (0 == strcmp(bf__proxy_canonical_family(pstUp->acTemplateID), "newapi")))
             ? DM_TRUE
             : DM_FALSE;
}

static size_t oc__skip_ws(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  while ((uPos < uLen) &&
         ((' ' == pcS[uPos]) || ('\t' == pcS[uPos]) || ('\r' == pcS[uPos]) || ('\n' == pcS[uPos])))
  {
    uPos++;
  }
  return uPos;
}

static size_t oc__skip_json_str(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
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
      uPos += 2u;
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

static size_t oc__skip_json_val(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uPos)
{
  uint32 u32Depth = 0u;
  uPos = oc__skip_ws(pcS, uLen, uPos);
  if (uPos >= uLen)
  {
    return uLen;
  }
  if ('"' == pcS[uPos])
  {
    return oc__skip_json_str(pcS, uLen, uPos);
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
    if ('"' == pcS[uPos])
    {
      uPos = oc__skip_json_str(pcS, uLen, uPos);
      continue;
    }
    if (('{' == pcS[uPos]) || ('[' == pcS[uPos]))
    {
      u32Depth++;
    }
    else if (('}' == pcS[uPos]) || (']' == pcS[uPos]))
    {
      if (u32Depth > 0u)
      {
        u32Depth--;
      }
      if (0u == u32Depth)
      {
        return uPos + 1u;
      }
    }
    uPos++;
  }
  return uLen;
}

static uint32 oc__extract_explicit_models(dm_in const char *pcMapJson,
                                          dm_out oc_model_spec_st astOut[BF_PROXY_OC_MODEL_MAX])
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  size_t uLen = 0u;
  size_t uPos = 0u;
  uint32 u32Cnt = 0u;

  if ((NULL == pcMapJson) || ('\0' == pcMapJson[0]) || (0 == strcmp(pcMapJson, "{}")))
  {
    return 0u;
  }
  uLen = strlen(pcMapJson);
  pstDoc = dm_json_read(pcMapJson, uLen, 16384u, NULL);
  if (NULL == pstDoc)
  {
    return 0u;
  }
  pstR = dm_json_doc_root(pstDoc);

  uPos = oc__skip_ws(pcMapJson, uLen, 0u);
  if ((uPos < uLen) && ('{' == pcMapJson[uPos]))
  {
    uPos = oc__skip_ws(pcMapJson, uLen, uPos + 1u);
    while ((uPos < uLen) && ('}' != pcMapJson[uPos]) && (u32Cnt < BF_PROXY_OC_MODEL_MAX))
    {
      size_t uKS = 0u;
      size_t uKE = 0u;
      char acKey[128];
      char acPtr[320];
      char acSub[352];
      int64 i64Ctx = 0;
      int64 i64Out = 0;

      if ('"' != pcMapJson[uPos])
      {
        break;
      }
      uKS = uPos + 1u;
      uPos = oc__skip_json_str(pcMapJson, uLen, uPos);
      uKE = (uPos > uKS) ? (uPos - 1u) : uKS;
      if ((uKE > uKS) && ((uKE - uKS) < sizeof(acKey)))
      {
        memcpy(acKey, pcMapJson + uKS, uKE - uKS);
        acKey[uKE - uKS] = '\0';
        bf__proxy_make_json_ptr_key(acKey, acPtr, sizeof(acPtr));
        (void)snprintf(acSub, sizeof(acSub), "%s/limit/context", acPtr);
        i64Ctx = dm_json_int(pstR, acSub, 0);
        if (i64Ctx <= 0)
        {
          (void)snprintf(acSub, sizeof(acSub), "%s/context", acPtr);
          i64Ctx = dm_json_int(pstR, acSub, 0);
        }
        if (i64Ctx <= 0)
        {
          (void)snprintf(acSub, sizeof(acSub), "%s/context_window", acPtr);
          i64Ctx = dm_json_int(pstR, acSub, 0);
        }
        (void)snprintf(acSub, sizeof(acSub), "%s/limit/output", acPtr);
        i64Out = dm_json_int(pstR, acSub, 0);
        if (i64Out <= 0)
        {
          (void)snprintf(acSub, sizeof(acSub), "%s/output", acPtr);
          i64Out = dm_json_int(pstR, acSub, 0);
        }
        if (i64Out <= 0)
        {
          (void)snprintf(acSub, sizeof(acSub), "%s/max_output_tokens", acPtr);
          i64Out = dm_json_int(pstR, acSub, 0);
        }
        if ((i64Ctx > 0) && (i64Out > 0) && (DM_TRUE == bf__proxy_is_valid_model_id_ext(acKey)))
        {
          bf_str_copy(astOut[u32Cnt].acID, sizeof(astOut[u32Cnt].acID), acKey);
          astOut[u32Cnt].i64Context = i64Ctx;
          astOut[u32Cnt].i64Output = i64Out;
          u32Cnt++;
        }
      }
      uPos = oc__skip_ws(pcMapJson, uLen, uPos);
      if ((uPos >= uLen) || (':' != pcMapJson[uPos]))
      {
        break;
      }
      uPos = oc__skip_json_val(pcMapJson, uLen, uPos + 1u);
      uPos = oc__skip_ws(pcMapJson, uLen, uPos);
      if ((uPos < uLen) && (',' == pcMapJson[uPos]))
      {
        uPos = oc__skip_ws(pcMapJson, uLen, uPos + 1u);
      }
    }
  }
  dm_json_doc_free(pstDoc);
  return u32Cnt;
}

static uint32 oc__copy_tpl_models(dm_in const bf_proxy_template_def_st *pstTpl,
                                  dm_out oc_model_spec_st astOut[BF_PROXY_OC_MODEL_MAX])
{
  uint32 u32Cnt = 0u;
  uint32 i = 0u;

  if ((NULL == pstTpl) || (DM_TRUE == pstTpl->bRequiresExplicitModels))
  {
    return 0u;
  }
  for (i = 0u; (i < pstTpl->u32ModelCount) && (u32Cnt < BF_PROXY_OC_MODEL_MAX); i++)
  {
    const bf_proxy_tpl_model_st *pstM = &pstTpl->astModels[i];
    if ((NULL != pstM->pcID) && (pstM->u32ContextWindow > 0u) && (pstM->u32MaxOutputTokens > 0u))
    {
      bf_str_copy(astOut[u32Cnt].acID, sizeof(astOut[u32Cnt].acID), pstM->pcID);
      astOut[u32Cnt].i64Context = (int64)pstM->u32ContextWindow;
      astOut[u32Cnt].i64Output = (int64)pstM->u32MaxOutputTokens;
      u32Cnt++;
    }
  }
  return u32Cnt;
}

static uint32 oc__collect_upstream_models(dm_in const bf_proxy_upstream_st *pstUp,
                                          dm_out oc_model_spec_st astOut[BF_PROXY_OC_MODEL_MAX])
{
  uint32 u32Cnt = oc__extract_explicit_models(pstUp->acModelMapJson, astOut);
  const bf_proxy_template_def_st *pstTpl = NULL;
  const char *pcFam = NULL;
  const char *pcProto = NULL;
  uint32 i = 0u;

  if (u32Cnt > 0u)
  {
    return u32Cnt;
  }
  if ('\0' != pstUp->acTemplateID[0])
  {
    pstTpl = bf_proxy_template_by_id(pstUp->acTemplateID);
    if (NULL != pstTpl)
    {
      return oc__copy_tpl_models(pstTpl, astOut);
    }
  }
  /* GAP-B5 NewAPI gate: NewAPI/OneAPI without explicit models+positive limits is skipped */
  if (DM_TRUE == oc__is_newapi_upstream(pstUp))
  {
    return 0u;
  }
  pcFam = bf__proxy_canonical_family(pstUp->acVendor);
  pcProto = bf__proxy_infer_protocol(pstUp);
  for (i = 0u; i < BF_PROXY_TEMPLATE_COUNT; i++)
  {
    if ((0 == bf__proxy_strcasecmp(g_astBfProxyTemplates[i].pcGroup, pcFam)) &&
        (0 == strcmp(g_astBfProxyTemplates[i].pcProtocol, pcProto)))
    {
      u32Cnt = oc__copy_tpl_models(&g_astBfProxyTemplates[i], astOut);
      if (u32Cnt > 0u)
      {
        return u32Cnt;
      }
    }
  }
  for (i = 0u; i < BF_PROXY_TEMPLATE_COUNT; i++)
  {
    if (0 == bf__proxy_strcasecmp(g_astBfProxyTemplates[i].pcGroup, pcFam))
    {
      u32Cnt = oc__copy_tpl_models(&g_astBfProxyTemplates[i], astOut);
      if (u32Cnt > 0u)
      {
        return u32Cnt;
      }
    }
  }
  for (i = 0u; (i < (uint32)ARRAY_SIZE(g_astOcLegacyDefaults)) && (u32Cnt < BF_PROXY_OC_MODEL_MAX);
       i++)
  {
    if (0 == bf__proxy_strcasecmp(g_astOcLegacyDefaults[i].pcMatch, pcFam))
    {
      bf_str_copy(astOut[u32Cnt].acID, sizeof(astOut[u32Cnt].acID),
                  g_astOcLegacyDefaults[i].pcModelID);
      astOut[u32Cnt].i64Context = g_astOcLegacyDefaults[i].i64Context;
      astOut[u32Cnt].i64Output = g_astOcLegacyDefaults[i].i64Output;
      u32Cnt++;
    }
  }
  return u32Cnt;
}

static int oc__format_provider_entry(dm_in const bf_proxy_upstream_st *pstUp, dm_in uint16 u16Port,
                                     dm_in const char *pcLocalTok,
                                     dm_in const oc_model_spec_st *pastModels,
                                     dm_in uint32 u32ModelCnt, dm_io bf_jbuf_st *pstEntry)
{
  const char *pcProto = bf__proxy_infer_protocol(pstUp);
  const char *pcNpm = (0 == strcmp(pcProto, "anthropic_compat")) ? "@ai-sdk/anthropic"
                                                                 : "@ai-sdk/openai-compatible";
  char acKey[96];
  char acBaseUrl[128];
  uint32 i = 0u;
  int iRc = DM_OK;

  (void)snprintf(acKey, sizeof(acKey), "bf-up-%lld", (long long)pstUp->i64ID);
  (void)snprintf(acBaseUrl, sizeof(acBaseUrl), "http://127.0.0.1:%u/r/up/%lld/v1",
                 (unsigned)u16Port, (long long)pstUp->i64ID);

  iRc = bf__jbuf_append_json_n(pstEntry, acKey, strlen(acKey));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstEntry, ":{\"npm\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstEntry, pcNpm, strlen(pcNpm));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstEntry, ",\"name\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstEntry, pstUp->acName, strlen(pstUp->acName));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstEntry, ",\"options\":{\"baseURL\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstEntry, acBaseUrl, strlen(acBaseUrl));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstEntry, ",\"apiKey\":");
  if (DM_OK == iRc)
    iRc = bf__jbuf_append_json_n(pstEntry, pcLocalTok, strlen(pcLocalTok));
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstEntry, ",\"setCacheKey\":true},\"models\":{");

  for (i = 0u; (DM_OK == iRc) && (i < u32ModelCnt); i++)
  {
    char acLim[96];
    if (i > 0u)
      iRc = bf_jbuf_append_c(pstEntry, ',');
    if (DM_OK == iRc)
      iRc = bf__jbuf_append_json_n(pstEntry, pastModels[i].acID, strlen(pastModels[i].acID));
    if (DM_OK == iRc)
      iRc = bf_jbuf_append_s(pstEntry, ":{\"name\":");
    if (DM_OK == iRc)
      iRc = bf__jbuf_append_json_n(pstEntry, pastModels[i].acID, strlen(pastModels[i].acID));
    if (DM_OK == iRc)
    {
      (void)snprintf(acLim, sizeof(acLim), ",\"limit\":{\"context\":%lld,\"output\":%lld}}",
                     (long long)pastModels[i].i64Context, (long long)pastModels[i].i64Output);
      iRc = bf_jbuf_append_s(pstEntry, acLim);
    }
  }
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(pstEntry, "}}");
  return iRc;
}

static int oc__append_all_providers(dm_in bool_t bRestrictSubagents, dm_in uint16 u16Port,
                                    dm_in const char *pcLocalTok, dm_in size_t uMaxBytes,
                                    dm_io bf_jbuf_st *pstOut, dm_io bf_jbuf_st *pstProv,
                                    dm_out uint32 *pu32Added, dm_out uint32 *pu32Trunc)
{
  bf_proxy_upstream_st *pastUps = NULL;
  size_t uProvPrefixLen = (DM_TRUE == bRestrictSubagents) ? 13u : 12u; /* ,"provider":{ */
  uint32 u32Cnt = 0u;
  uint32 u32Added = 0u;
  uint32 u32Trunc = 0u;
  uint32 i = 0u;
  int iRc = DM_OK;

  pastUps = (bf_proxy_upstream_st *)dm_calloc_tag(BF_PROXY_UPSTREAM_MAX, sizeof(*pastUps),
                                                  DM_MEM_TAG_SCENARIO);
  if ((NULL != pastUps) &&
      (DM_OK == bf_proxy_upstream_list(pastUps, BF_PROXY_UPSTREAM_MAX, &u32Cnt)))
  {
    for (i = 0u; (DM_OK == iRc) && (i < u32Cnt); i++)
    {
      oc_model_spec_st astModels[BF_PROXY_OC_MODEL_MAX];
      uint32 u32MCnt = 0u;
      const char *pcProto = NULL;
      size_t uNeed = 0u;

      if (DM_FALSE == pastUps[i].bEnabled)
      {
        continue;
      }
      pcProto = bf__proxy_infer_protocol(&pastUps[i]);
      if ((0 != strcmp(pcProto, "openai_compat")) && (0 != strcmp(pcProto, "anthropic_compat")))
      {
        continue;
      }
      memset(astModels, 0, sizeof(astModels));
      u32MCnt = oc__collect_upstream_models(&pastUps[i], astModels);
      if (0u == u32MCnt)
      {
        continue;
      }
      if (NULL != pstProv->pcBuf)
      {
        dm_crypto_zero(pstProv->pcBuf, pstProv->uLen);
      }
      pstProv->uLen = 0u;
      iRc =
          oc__format_provider_entry(&pastUps[i], u16Port, pcLocalTok, astModels, u32MCnt, pstProv);
      if (DM_OK != iRc)
      {
        break;
      }
      uNeed = pstOut->uLen + ((0u == u32Added) ? uProvPrefixLen : 1u) + pstProv->uLen + 2u;
      if (uNeed > uMaxBytes)
      {
        u32Trunc++;
        continue;
      }
      if (0u == u32Added)
      {
        iRc = bf_jbuf_append_s(pstOut, (DM_TRUE == bRestrictSubagents) ? ",\"provider\":{"
                                                                       : "\"provider\":{");
      }
      else
      {
        iRc = bf_jbuf_append_c(pstOut, ',');
      }
      if (DM_OK == iRc)
      {
        iRc = bf_jbuf_append_n(pstOut, pstProv->pcBuf, pstProv->uLen);
      }
      if (DM_OK == iRc)
      {
        u32Added++;
      }
    }
    if ((DM_OK == iRc) && (u32Added > 0u))
    {
      iRc = bf_jbuf_append_c(pstOut, '}');
    }
  }
  if (NULL != pastUps)
  {
    dm_free_tag(pastUps);
  }
  *pu32Added = u32Added;
  *pu32Trunc = u32Trunc;
  return iRc;
}

bool_t bf_proxy_build_opencode_config(dm_in bool_t bRestrictSubagents, dm_out char *pcJsonOut,
                                      dm_in size_t uJsonCap, dm_io void *pvUser)
{
  bf_proxy_status_st stSt;
  char acTok[BF_PROXY_TOKEN_CAP];
  bf_jbuf_st stOut;
  bf_jbuf_st stProv;
  size_t uMaxBytes = 0u;
  uint32 u32Added = 0u;
  uint32 u32Trunc = 0u;
  uint16 u16Port = 0u;
  bool_t bHasProxy = DM_FALSE;
  bool_t bOk = DM_FALSE;
  int iRc = DM_OK;

  (void)pvUser;
  if ((NULL == pcJsonOut) || (uJsonCap < 32u))
  {
    if ((NULL != pcJsonOut) && (uJsonCap > 0u))
    {
      dm_crypto_zero(pcJsonOut, uJsonCap);
    }
    return DM_FALSE;
  }
  pcJsonOut[0] = '\0';
  uMaxBytes = ((uJsonCap - 1u) < BF_PROXY_OC_MAX_BYTES) ? (uJsonCap - 1u) : BF_PROXY_OC_MAX_BYTES;
  memset(&stSt, 0, sizeof(stSt));
  memset(acTok, 0, sizeof(acTok));
  (void)bf_jbuf_init(&stOut, 512u, DM_MEM_TAG_SCENARIO);
  (void)bf_jbuf_init(&stProv, 512u, DM_MEM_TAG_SCENARIO);

  if ((DM_OK == bf_proxy_status_get(&stSt)) && (DM_TRUE == stSt.bEnabled) &&
      (DM_TRUE == stSt.bListening))
  {
    u16Port = bf_proxy_listen_port_get();
    if ((u16Port > 0u) && (DM_OK == bf_proxy_token_get(acTok, sizeof(acTok))) && ('\0' != acTok[0]))
    {
      bHasProxy = DM_TRUE;
    }
  }

  iRc = bf_jbuf_append_c(&stOut, '{');
  if ((DM_OK == iRc) && (DM_TRUE == bRestrictSubagents))
  {
    iRc = bf_jbuf_append_s(&stOut, "\"permission\":{\"task\":\"deny\"}");
  }
  if ((DM_OK == iRc) && (DM_TRUE == bHasProxy))
  {
    iRc = oc__append_all_providers(bRestrictSubagents, u16Port, acTok, uMaxBytes, &stOut, &stProv,
                                   &u32Added, &u32Trunc);
  }
  if (u32Trunc > 0u)
  {
    DM_LOG_WARN("opencode config truncated %u provider(s) to stay within %uB budget",
                (unsigned)u32Trunc, (unsigned)uMaxBytes);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_c(&stOut, '}');
  }

  if ((DM_OK == iRc) && ((DM_TRUE == bRestrictSubagents) || (u32Added > 0u)) &&
      (stOut.uLen <= uMaxBytes) && (stOut.uLen < uJsonCap))
  {
    memcpy(pcJsonOut, stOut.pcBuf, stOut.uLen);
    pcJsonOut[stOut.uLen] = '\0';
    bOk = DM_TRUE;
  }
  else
  {
    dm_crypto_zero(pcJsonOut, uJsonCap);
    pcJsonOut[0] = '\0';
    bOk = DM_FALSE;
  }

  dm_crypto_zero(acTok, sizeof(acTok));
  if (NULL != stProv.pcBuf)
  {
    dm_crypto_zero(stProv.pcBuf, stProv.uLen);
  }
  if (NULL != stOut.pcBuf)
  {
    dm_crypto_zero(stOut.pcBuf, stOut.uLen);
  }
  bf_jbuf_fini(&stProv);
  bf_jbuf_fini(&stOut);
  return bOk;
}
