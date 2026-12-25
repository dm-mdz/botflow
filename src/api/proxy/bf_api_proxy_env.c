/**
 ******************************************************************************
 * @file    bf_api_proxy_env.c
 * @brief   L4 代理池出站配置字段读写、上游厂商匹配、ACP 子进程环境指纹与 M6
 *          配额代理供应实现（归位 api/proxy，严守 BF-ARCH-01/02）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.proxy.env"

#include "bf_api_proxy.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/crypto.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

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

static bool_t bf__pe_vendor_matches(dm_in const char *pcVendor, dm_in const char *pcUpVendor)
{
  if (DM_TRUE == bf__pe_vendor_matches_exact(pcVendor, pcUpVendor))
  {
    return DM_TRUE;
  }
  if ((NULL == pcVendor) || (NULL == pcUpVendor) || ('\0' == pcUpVendor[0]))
  {
    return DM_FALSE;
  }
  if ((0 == strcmp(pcVendor, "claude")) && (0 == strcmp(pcUpVendor, "anthropic")))
  {
    return DM_TRUE;
  }
  if ((0 == strcmp(pcVendor, "codex")) && (0 == strcmp(pcUpVendor, "openai")))
  {
    return DM_TRUE;
  }
  if (((0 == strcmp(pcVendor, "gemini")) || (0 == strcmp(pcVendor, "agy"))) &&
      ((0 == strcmp(pcUpVendor, "gemini")) || (0 == strcmp(pcUpVendor, "google"))))
  {
    return DM_TRUE;
  }
  if ((0 == strcmp(pcVendor, "opencode")) &&
      ((0 == strcmp(pcUpVendor, "openai")) || (0 == strcmp(pcUpVendor, "anthropic")) ||
       (0 == strcmp(pcUpVendor, "claude")) || (0 == strcmp(pcUpVendor, "codex"))))
  {
    return DM_TRUE;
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
            (DM_TRUE == bf__pe_vendor_matches(pcVendor, pastUps[u32I].acVendor)))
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
