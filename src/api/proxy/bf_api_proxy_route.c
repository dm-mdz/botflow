/**
 ******************************************************************************
 * @file    bf_api_proxy_route.c
 * @brief   BF-794 Stage 1 Proxy Core GAP-B1..B7 helpers:
 *          - GAP-B1: bf__proxy_join_upstream_path (version-segment dedup for relay+probe);
 *          - GAP-B2: strict auth_mode & protocol parsers;
 *          - GAP-B3: /r/up/<id>, /r/openai, /r/anthropic, /r/qwen, /r/kimi prefix routing,
 *            8-family aliases & fail-closed cross-protocol/traversal guard;
 *          - GAP-B5: bf_proxy_build_opencode_config (<=7680B merged JSON, NewAPI gate,
 *            whole-provider safe truncation, 0 real keys, dm_crypto_zero on all paths);
 *          - GAP-B6: passthrough model_map_json exact + wildcard + [1m] strip + OpenRouter / & :;
 *          - GAP-B7: probe_path resolution & HTTP 200/401/403/404/5xx classification.
 ******************************************************************************
 */

#define DM_LOG_MOD "api.proxy.route"

#include "bf_api_proxy_priv.h"
#include "bf_mem_tags.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==================== GAP-B1: Upstream Path Join ==================== */

static bool_t route__is_version_segment(dm_in const char *pcSeg, dm_in size_t uLen)
{
  size_t i = 0u;
  size_t uDigits = 0u;

  if ((NULL == pcSeg) || (uLen < 2u) || (('v' != pcSeg[0]) && ('V' != pcSeg[0])))
  {
    return DM_FALSE;
  }
  i = 1u;
  while ((i < uLen) && (pcSeg[i] >= '0') && (pcSeg[i] <= '9'))
  {
    uDigits++;
    i++;
  }
  if (0u == uDigits)
  {
    return DM_FALSE;
  }
  while (i < uLen)
  {
    char c = pcSeg[i];
    bool_t bOk = ((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) ||
                 ((c >= '0') && (c <= '9')) || ('_' == c) || ('-' == c);
    if (DM_FALSE == bOk)
    {
      return DM_FALSE;
    }
    i++;
  }
  return DM_TRUE;
}

int bf__proxy_join_upstream_path(dm_in const char *pcBasePath, dm_in const char *pcReqPath,
                                 dm_in const char *pcQueryOpt, dm_out char *pcOut,
                                 dm_in size_t uOutCap)
{
  const char *pcBase = (NULL != pcBasePath) ? pcBasePath : "";
  const char *pcReq = ((NULL != pcReqPath) && ('\0' != pcReqPath[0])) ? pcReqPath : "/";
  size_t uBaseLen = strlen(pcBase);
  const char *pcLastSlash = NULL;
  const char *pcSeg = NULL;
  size_t uSegLen = 0u;
  const char *pcReqAdj = pcReq;
  bool_t bBaseEndsVer = DM_FALSE;
  size_t uPos = 0u;

  if ((NULL == pcOut) || (uOutCap < 4u))
  {
    return DM_INVALID;
  }
  while ((uBaseLen > 0u) && ('/' == pcBase[uBaseLen - 1u]))
  {
    uBaseLen--;
  }
  if (uBaseLen > 0u)
  {
    size_t k = uBaseLen;
    while ((k > 0u) && ('/' != pcBase[k - 1u]))
    {
      k--;
    }
    pcLastSlash = (k > 0u) ? (pcBase + k - 1u) : NULL;
    pcSeg = (NULL != pcLastSlash) ? (pcLastSlash + 1u) : pcBase;
    uSegLen = uBaseLen - (size_t)(pcSeg - pcBase);
    bBaseEndsVer = route__is_version_segment(pcSeg, uSegLen);
  }
  if ((DM_TRUE == bBaseEndsVer) && (0 == strncmp(pcReqAdj, "/v1/", 4u)))
  {
    pcReqAdj += 3u;
  }
  else if ((DM_TRUE == bBaseEndsVer) && (0 == strcmp(pcReqAdj, "/v1")))
  {
    pcReqAdj = "";
  }

  if (uBaseLen > 0u)
  {
    if (uBaseLen >= uOutCap)
    {
      return DM_OVERFLOW;
    }
    memcpy(pcOut, pcBase, uBaseLen);
    uPos = uBaseLen;
  }
  if ('\0' != pcReqAdj[0])
  {
    size_t uRLen = strlen(pcReqAdj);
    bool_t bNeedSlash = ('/' != pcReqAdj[0]) ? DM_TRUE : DM_FALSE;
    if ((uPos + (DM_TRUE == bNeedSlash ? 1u : 0u) + uRLen) >= uOutCap)
    {
      return DM_OVERFLOW;
    }
    if (DM_TRUE == bNeedSlash)
    {
      pcOut[uPos++] = '/';
    }
    memcpy(pcOut + uPos, pcReqAdj, uRLen);
    uPos += uRLen;
  }
  if (0u == uPos)
  {
    pcOut[uPos++] = '/';
  }
  if ((NULL != pcQueryOpt) && ('\0' != pcQueryOpt[0]))
  {
    size_t uQLen = strlen(pcQueryOpt);
    if ((uPos + 1u + uQLen) >= uOutCap)
    {
      return DM_OVERFLOW;
    }
    pcOut[uPos++] = '?';
    memcpy(pcOut + uPos, pcQueryOpt, uQLen);
    uPos += uQLen;
  }
  pcOut[uPos] = '\0';
  return DM_OK;
}

/* ==================== GAP-B2: Strict Auth Mode & Protocol ==================== */

bool_t bf__proxy_parse_auth_mode_strict(dm_in const char *pcStr,
                                        dm_out bf_proxy_auth_mode_et *peOut)
{
  if (NULL == peOut)
  {
    return DM_FALSE;
  }
  if ((NULL == pcStr) || ('\0' == pcStr[0]) || (0 == bf__proxy_strcasecmp(pcStr, "bearer")))
  {
    *peOut = BF_PROXY_AUTH_BEARER;
    return DM_TRUE;
  }
  if ((0 == bf__proxy_strcasecmp(pcStr, "x_api_key")) ||
      (0 == bf__proxy_strcasecmp(pcStr, "x-api-key")))
  {
    *peOut = BF_PROXY_AUTH_X_API_KEY;
    return DM_TRUE;
  }
  if (0 == bf__proxy_strcasecmp(pcStr, "query"))
  {
    *peOut = BF_PROXY_AUTH_QUERY;
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf__proxy_normalize_protocol_strict(dm_in const char *pcStr, dm_out char *pcOut,
                                           dm_in size_t uOutCap)
{
  if ((NULL == pcOut) || (0u == uOutCap))
  {
    return DM_FALSE;
  }
  if ((NULL == pcStr) || ('\0' == pcStr[0]))
  {
    pcOut[0] = '\0';
    return DM_TRUE;
  }
  if (0 == bf__proxy_strcasecmp(pcStr, "openai_compat"))
  {
    bf_str_copy(pcOut, uOutCap, "openai_compat");
    return DM_TRUE;
  }
  if (0 == bf__proxy_strcasecmp(pcStr, "anthropic_compat"))
  {
    bf_str_copy(pcOut, uOutCap, "anthropic_compat");
    return DM_TRUE;
  }
  if (0 == bf__proxy_strcasecmp(pcStr, "gemini_compat"))
  {
    bf_str_copy(pcOut, uOutCap, "gemini_compat");
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t route__ends_with_ci(dm_in const char *pcStr, dm_in const char *pcSuf)
{
  size_t uSLen = 0u;
  size_t uFLen = 0u;
  if ((NULL == pcStr) || (NULL == pcSuf))
  {
    return DM_FALSE;
  }
  uSLen = strlen(pcStr);
  uFLen = strlen(pcSuf);
  if (uSLen < uFLen)
  {
    return DM_FALSE;
  }
  return (0 == bf__proxy_strcasecmp(pcStr + (uSLen - uFLen), pcSuf)) ? DM_TRUE : DM_FALSE;
}

const char *bf__proxy_infer_protocol(dm_in const bf_proxy_upstream_st *pstUp)
{
  if (NULL == pstUp)
  {
    return "openai_compat";
  }
  if ('\0' != pstUp->acProtocol[0])
  {
    return pstUp->acProtocol;
  }
  if (DM_TRUE == route__ends_with_ci(pstUp->acTemplateID, "-anthropic"))
  {
    return "anthropic_compat";
  }
  if ((DM_TRUE == route__ends_with_ci(pstUp->acTemplateID, "-openai")) ||
      (0 == bf__proxy_strcasecmp(pstUp->acTemplateID, "xai-grok")))
  {
    return "openai_compat";
  }
  if ((NULL != strstr(pstUp->acBaseUrl, "/anthropic")) ||
      (0 == bf__proxy_strcasecmp(pstUp->acVendor, "claude")) ||
      (0 == bf__proxy_strcasecmp(pstUp->acVendor, "anthropic")))
  {
    return "anthropic_compat";
  }
  if ((0 == bf__proxy_strcasecmp(pstUp->acVendor, "gemini")) ||
      (0 == bf__proxy_strcasecmp(pstUp->acVendor, "google")) ||
      (0 == bf__proxy_strcasecmp(pstUp->acVendor, "agy")))
  {
    return "gemini_compat";
  }
  return "openai_compat";
}

bool_t bf__proxy_is_anthropic_compat(dm_in const bf_proxy_upstream_st *pstUp)
{
  return (0 == bf__proxy_strcasecmp(bf__proxy_infer_protocol(pstUp), "anthropic_compat"))
             ? DM_TRUE
             : DM_FALSE;
}

/* ==================== GAP-B3: 8-Family Aliases & Prefix Router ==================== */

const char *bf__proxy_canonical_family(dm_in const char *pcName)
{
  if ((NULL == pcName) || ('\0' == pcName[0]))
  {
    return "";
  }
  if ((0 == bf__proxy_strcasecmp(pcName, "zhipu")) || (0 == bf__proxy_strcasecmp(pcName, "glm")) ||
      (0 == bf__proxy_strcasecmp(pcName, "bigmodel")) ||
      (0 == bf__proxy_strncasecmp(pcName, "zhipu-", 6u)))
  {
    return "zhipu";
  }
  if ((0 == bf__proxy_strcasecmp(pcName, "minimax")) ||
      (0 == bf__proxy_strncasecmp(pcName, "minimax-", 8u)))
  {
    return "minimax";
  }
  if ((0 == bf__proxy_strcasecmp(pcName, "doubao")) ||
      (0 == bf__proxy_strcasecmp(pcName, "volcengine")) ||
      (0 == bf__proxy_strcasecmp(pcName, "ark")) ||
      (0 == bf__proxy_strcasecmp(pcName, "bytedance")) ||
      (0 == bf__proxy_strncasecmp(pcName, "doubao-", 7u)))
  {
    return "doubao";
  }
  if ((0 == bf__proxy_strcasecmp(pcName, "xai")) || (0 == bf__proxy_strcasecmp(pcName, "grok")) ||
      (0 == bf__proxy_strncasecmp(pcName, "xai-", 4u)))
  {
    return "xai";
  }
  if ((0 == bf__proxy_strcasecmp(pcName, "dashscope")) ||
      (0 == bf__proxy_strcasecmp(pcName, "qwen")) ||
      (0 == bf__proxy_strcasecmp(pcName, "qwen-code")) ||
      (0 == bf__proxy_strcasecmp(pcName, "qianwen")) ||
      (0 == bf__proxy_strcasecmp(pcName, "bailian")) ||
      (0 == bf__proxy_strncasecmp(pcName, "dashscope-", 10u)))
  {
    return "dashscope";
  }
  if ((0 == bf__proxy_strcasecmp(pcName, "kimi")) ||
      (0 == bf__proxy_strcasecmp(pcName, "kimi-code")) ||
      (0 == bf__proxy_strcasecmp(pcName, "kimi-cli")) ||
      (0 == bf__proxy_strcasecmp(pcName, "moonshot")) ||
      (0 == bf__proxy_strncasecmp(pcName, "moonshot-", 9u)))
  {
    return "kimi";
  }
  if ((0 == bf__proxy_strcasecmp(pcName, "openrouter")) ||
      (0 == bf__proxy_strncasecmp(pcName, "openrouter-", 11u)))
  {
    return "openrouter";
  }
  if ((0 == bf__proxy_strcasecmp(pcName, "newapi")) ||
      (0 == bf__proxy_strcasecmp(pcName, "oneapi")) ||
      (0 == bf__proxy_strcasecmp(pcName, "new-api")) ||
      (0 == bf__proxy_strcasecmp(pcName, "one-api")) ||
      (0 == bf__proxy_strncasecmp(pcName, "newapi-", 7u)))
  {
    return "newapi";
  }
  if ((0 == bf__proxy_strcasecmp(pcName, "claude")) ||
      (0 == bf__proxy_strcasecmp(pcName, "anthropic")))
  {
    return "anthropic";
  }
  if ((0 == bf__proxy_strcasecmp(pcName, "codex")) || (0 == bf__proxy_strcasecmp(pcName, "openai")))
  {
    return "openai";
  }
  if ((0 == bf__proxy_strcasecmp(pcName, "gemini")) || (0 == bf__proxy_strcasecmp(pcName, "agy")) ||
      (0 == bf__proxy_strcasecmp(pcName, "google")))
  {
    return "gemini";
  }
  if (0 == bf__proxy_strcasecmp(pcName, "deepseek"))
  {
    return "deepseek";
  }
  return "";
}

bool_t bf__proxy_vendor_alias_matches(dm_in const char *pcRouteVendor, dm_in const char *pcUpVendor,
                                      dm_in const char *pcTemplateIDOpt)
{
  const char *pcReqFam = NULL;
  const char *pcUpFam = NULL;
  const char *pcTplFam = NULL;

  if ((NULL == pcRouteVendor) || ('\0' == pcRouteVendor[0]) || (NULL == pcUpVendor) ||
      ('\0' == pcUpVendor[0]))
  {
    return DM_FALSE;
  }
  if (0 == bf__proxy_strcasecmp(pcRouteVendor, pcUpVendor))
  {
    return DM_TRUE;
  }
  pcReqFam = bf__proxy_canonical_family(pcRouteVendor);
  pcUpFam = bf__proxy_canonical_family(pcUpVendor);
  pcTplFam = (NULL != pcTemplateIDOpt) ? bf__proxy_canonical_family(pcTemplateIDOpt) : "";
  if (('\0' != pcReqFam[0]) &&
      ((0 == strcmp(pcReqFam, pcUpFam)) || (0 == strcmp(pcReqFam, pcTplFam))))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t route__has_encoded_traversal(dm_in const char *pcPath)
{
  size_t i = 0u;
  for (i = 0u; '\0' != pcPath[i]; i++)
  {
    if ('\\' == pcPath[i])
    {
      return DM_TRUE;
    }
    if (('%' == pcPath[i]) && ('\0' != pcPath[i + 1u]) && ('\0' != pcPath[i + 2u]))
    {
      if ((0 == bf__proxy_strncasecmp(pcPath + i, "%2e", 3u)) ||
          (0 == bf__proxy_strncasecmp(pcPath + i, "%2f", 3u)) ||
          (0 == bf__proxy_strncasecmp(pcPath + i, "%5c", 3u)))
      {
        return DM_TRUE;
      }
    }
  }
  return DM_FALSE;
}

static void route__infer_req_protocol_from_path(dm_in const char *pcInnerPath, dm_out char *pcOut,
                                                dm_in size_t uOutCap)
{
  pcOut[0] = '\0';
  if ((NULL == pcInnerPath) || ('\0' == pcInnerPath[0]))
  {
    return;
  }
  if ((0 == strncmp(pcInnerPath, "/v1/messages", 12u)) ||
      (0 == strncmp(pcInnerPath, "/messages", 9u)))
  {
    bf_str_copy(pcOut, uOutCap, "anthropic_compat");
    return;
  }
  if ((0 == strncmp(pcInnerPath, "/v1/chat/completions", 20u)) ||
      (0 == strncmp(pcInnerPath, "/chat/completions", 17u)) ||
      (0 == strncmp(pcInnerPath, "/v1/responses", 13u)) ||
      (0 == strncmp(pcInnerPath, "/responses", 10u)) ||
      (0 == strncmp(pcInnerPath, "/v1/completions", 15u)) ||
      (0 == strncmp(pcInnerPath, "/v1/embeddings", 14u)))
  {
    bf_str_copy(pcOut, uOutCap, "openai_compat");
  }
}

int bf__proxy_parse_route_prefix(dm_in const char *pcInPath, dm_out bf_proxy_route_info_st *pstOut)
{
  const char *pcRest = NULL;
  const char *pcSlash = NULL;
  char acSeg[48];
  size_t uSegLen = 0u;

  if ((NULL == pcInPath) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  if ((DM_FALSE == bf__proxy_is_safe_http_target(pcInPath)) ||
      (DM_TRUE == route__has_encoded_traversal(pcInPath)))
  {
    return DM_INVALID;
  }
  if ((0 != strncmp(pcInPath, "/r/", 3u)) && (0 != strcmp(pcInPath, "/r")))
  {
    pstOut->eKind = BF_PROXY_ROUTE_NONE;
    bf_str_copy(pstOut->acInnerPath, sizeof(pstOut->acInnerPath), pcInPath);
    return DM_OK;
  }
  if (0 == strcmp(pcInPath, "/r"))
  {
    return DM_INVALID;
  }
  pcRest = pcInPath + 3u;
  pcSlash = strchr(pcRest, '/');
  uSegLen = (NULL != pcSlash) ? (size_t)(pcSlash - pcRest) : strlen(pcRest);
  if ((0u == uSegLen) || (uSegLen >= sizeof(acSeg)))
  {
    return DM_INVALID;
  }
  memcpy(acSeg, pcRest, uSegLen);
  acSeg[uSegLen] = '\0';

  if (0 == bf__proxy_strcasecmp(acSeg, "up"))
  {
    const char *pcIdStart = (NULL != pcSlash) ? (pcSlash + 1u) : NULL;
    const char *pcIdEnd = NULL;
    int64 i64ID = 0;
    size_t i = 0u;
    size_t uIdLen = 0u;

    if ((NULL == pcIdStart) || ('\0' == pcIdStart[0]))
    {
      return DM_INVALID;
    }
    pcIdEnd = strchr(pcIdStart, '/');
    uIdLen = (NULL != pcIdEnd) ? (size_t)(pcIdEnd - pcIdStart) : strlen(pcIdStart);
    if ((0u == uIdLen) || (uIdLen > 18u))
    {
      return DM_INVALID;
    }
    for (i = 0u; i < uIdLen; i++)
    {
      if ((pcIdStart[i] < '0') || (pcIdStart[i] > '9'))
      {
        return DM_INVALID;
      }
      i64ID = (i64ID * 10) + (int64)(pcIdStart[i] - '0');
    }
    if (i64ID <= 0)
    {
      return DM_INVALID;
    }
    pstOut->eKind = BF_PROXY_ROUTE_UPSTREAM_ID;
    pstOut->i64TargetUpstreamID = i64ID;
    bf_str_copy(pstOut->acInnerPath, sizeof(pstOut->acInnerPath),
                (NULL != pcIdEnd) ? pcIdEnd : "/");
    route__infer_req_protocol_from_path(pstOut->acInnerPath, pstOut->acReqProtocol,
                                        sizeof(pstOut->acReqProtocol));
    return DM_OK;
  }

  bf_str_copy(pstOut->acInnerPath, sizeof(pstOut->acInnerPath), (NULL != pcSlash) ? pcSlash : "/");
  if (0 == bf__proxy_strcasecmp(acSeg, "openai"))
  {
    pstOut->eKind = BF_PROXY_ROUTE_PROTOCOL;
    bf_str_copy(pstOut->acReqProtocol, sizeof(pstOut->acReqProtocol), "openai_compat");
    return DM_OK;
  }
  if (0 == bf__proxy_strcasecmp(acSeg, "anthropic"))
  {
    pstOut->eKind = BF_PROXY_ROUTE_PROTOCOL;
    bf_str_copy(pstOut->acReqProtocol, sizeof(pstOut->acReqProtocol), "anthropic_compat");
    return DM_OK;
  }
  if (('\0' != bf__proxy_canonical_family(acSeg)[0]) ||
      (0 == bf__proxy_strcasecmp(acSeg, "opencode")))
  {
    pstOut->eKind = BF_PROXY_ROUTE_VENDOR;
    bf_str_copy(pstOut->acRouteVendor, sizeof(pstOut->acRouteVendor), acSeg);
    route__infer_req_protocol_from_path(pstOut->acInnerPath, pstOut->acReqProtocol,
                                        sizeof(pstOut->acReqProtocol));
    return DM_OK;
  }
  return DM_INVALID;
}

static bool_t route__id_in_list(dm_in int64 i64ID, dm_in const int64 *pi64List,
                                dm_in uint32 u32Count)
{
  uint32 i = 0u;
  for (i = 0u; i < u32Count; i++)
  {
    if (pi64List[i] == i64ID)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t route__slot_cb_available(dm_io bf_proxy_upstream_slot_st *pstS,
                                       dm_in int64 i64NowMonoMs)
{
  if (BF_PROXY_CB_OPEN == pstS->stPub.eCbState)
  {
    if (i64NowMonoMs < pstS->stPub.i64OpenUntilMs)
    {
      return DM_FALSE;
    }
    pstS->stPub.eCbState = BF_PROXY_CB_HALF_OPEN;
    pstS->bHalfOpenInFlight = DM_FALSE;
    bf__proxy_emit_circuit_ev(pstS, BF_PROXY_CB_OPEN, BF_PROXY_CB_HALF_OPEN, DM_OK);
  }
  if ((BF_PROXY_CB_HALF_OPEN == pstS->stPub.eCbState) && (DM_TRUE == pstS->bHalfOpenInFlight))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t route__slot_matches_proto(dm_in const bf_proxy_upstream_st *pstUp,
                                        dm_in const char *pcReqProto, dm_in bool_t bBridgeOn)
{
  if ((NULL == pcReqProto) || ('\0' == pcReqProto[0]))
  {
    return DM_TRUE;
  }
  if ((DM_TRUE == bBridgeOn) && (BF_PROXY_BRIDGE_NONE != pstUp->eBridgeMode))
  {
    return DM_TRUE;
  }
  return (0 == bf__proxy_strcasecmp(bf__proxy_infer_protocol(pstUp), pcReqProto)) ? DM_TRUE
                                                                                  : DM_FALSE;
}

static bf_proxy_upstream_slot_st *
route__pick_by_upstream_id(dm_io bf_proxy_state_st *pstSt,
                           dm_in const bf_proxy_route_info_st *pstRt,
                           dm_in const int64 *pi64TriedIds, dm_in uint32 u32TriedCount,
                           dm_in int64 i64NowMonoMs, dm_out int *piFailStatusOut)
{
  uint32 i = 0u;
  for (i = 0u; i < BF_PROXY_UPSTREAM_MAX; i++)
  {
    bf_proxy_upstream_slot_st *pstS = &pstSt->astUpstreams[i];
    if ((DM_FALSE == pstS->bUsed) || (pstS->stPub.i64ID != pstRt->i64TargetUpstreamID))
    {
      continue;
    }
    if (DM_TRUE == route__id_in_list(pstS->stPub.i64ID, pi64TriedIds, u32TriedCount))
    {
      if (NULL != piFailStatusOut)
      {
        *piFailStatusOut = 503;
      }
      return NULL;
    }
    if (DM_FALSE == pstS->stPub.bEnabled)
    {
      if (NULL != piFailStatusOut)
      {
        *piFailStatusOut = 503;
      }
      return NULL;
    }
    if (DM_FALSE == route__slot_matches_proto(&pstS->stPub, pstRt->acReqProtocol,
                                              pstSt->stCfg.bProtocolBridgeOn))
    {
      if (NULL != piFailStatusOut)
      {
        *piFailStatusOut = 400;
      }
      return NULL;
    }
    if (DM_FALSE == route__slot_cb_available(pstS, i64NowMonoMs))
    {
      if (NULL != piFailStatusOut)
      {
        *piFailStatusOut = 503;
      }
      return NULL;
    }
    pstS->stPub.u64ReqTotal++;
    if (BF_PROXY_CB_HALF_OPEN == pstS->stPub.eCbState)
    {
      pstS->bHalfOpenInFlight = DM_TRUE;
    }
    return pstS;
  }
  if (NULL != piFailStatusOut)
  {
    *piFailStatusOut = 404;
  }
  return NULL;
}

bf_proxy_upstream_slot_st *bf__proxy_pick_upstream_routed(dm_in const bf_proxy_route_info_st *pstRt,
                                                          dm_in const char *pcVendorOpt,
                                                          dm_in const int64 *pi64TriedIds,
                                                          dm_in uint32 u32TriedCount,
                                                          dm_in int64 i64NowMonoMs,
                                                          dm_out int *piFailStatusOut)
{
  bf_proxy_state_st *pstSt = bf__proxy_state();
  bf_proxy_upstream_slot_st *pstBest = NULL;
  uint32 u32Pass = 0u;
  uint32 u32MaxPass = 1u;
  const char *pcEffVendor = pcVendorOpt;

  if (NULL != piFailStatusOut)
  {
    *piFailStatusOut = 502;
  }

  /* 1. Explicit /r/up/<id> pinned upstream routing (fail-closed) */
  if ((NULL != pstRt) && (BF_PROXY_ROUTE_UPSTREAM_ID == pstRt->eKind))
  {
    return route__pick_by_upstream_id(pstSt, pstRt, pi64TriedIds, u32TriedCount, i64NowMonoMs,
                                      piFailStatusOut);
  }

  /* 2. Protocol (/r/openai, /r/anthropic), vendor (/r/<family>), or legacy routing */
  if ((NULL != pstRt) && (BF_PROXY_ROUTE_VENDOR == pstRt->eKind))
  {
    pcEffVendor = pstRt->acRouteVendor;
  }
  else if ((NULL != pstRt) && (BF_PROXY_ROUTE_PROTOCOL == pstRt->eKind))
  {
    pcEffVendor = NULL;
  }

  if ((NULL != pcEffVendor) && (0 == bf__proxy_strcasecmp(pcEffVendor, "opencode")))
  {
    u32MaxPass = 2u;
  }

  for (u32Pass = 0u; (u32Pass < u32MaxPass) && (NULL == pstBest); u32Pass++)
  {
    bool_t bAllowFallback = (u32Pass > 0u) ? DM_TRUE : DM_FALSE;
    uint32 i = 0u;
    for (i = 0u; i < BF_PROXY_UPSTREAM_MAX; i++)
    {
      bf_proxy_upstream_slot_st *pstS = &pstSt->astUpstreams[i];
      if ((DM_FALSE == pstS->bUsed) || (DM_FALSE == pstS->stPub.bEnabled))
      {
        continue;
      }
      if (DM_TRUE == route__id_in_list(pstS->stPub.i64ID, pi64TriedIds, u32TriedCount))
      {
        continue;
      }
      if ((NULL != pstRt) && (BF_PROXY_ROUTE_NONE != pstRt->eKind))
      {
        if (DM_FALSE == route__slot_matches_proto(&pstS->stPub, pstRt->acReqProtocol,
                                                  pstSt->stCfg.bProtocolBridgeOn))
        {
          continue;
        }
      }
      if ((NULL != pcEffVendor) && ('\0' != pcEffVendor[0]))
      {
        bool_t bVMatch = bf__proxy_vendor_alias_matches(pcEffVendor, pstS->stPub.acVendor,
                                                        pstS->stPub.acTemplateID);
        if ((DM_FALSE == bVMatch) && (DM_TRUE == bAllowFallback) &&
            (0 == bf__proxy_strcasecmp(pcEffVendor, "opencode")))
        {
          const char *pcP = bf__proxy_infer_protocol(&pstS->stPub);
          bVMatch = ((0 == strcmp(pcP, "openai_compat")) || (0 == strcmp(pcP, "anthropic_compat")))
                        ? DM_TRUE
                        : DM_FALSE;
        }
        if (DM_FALSE == bVMatch)
        {
          continue;
        }
      }
      if (DM_FALSE == route__slot_cb_available(pstS, i64NowMonoMs))
      {
        continue;
      }
      if ((NULL == pstBest) || (pstS->stPub.i32Priority < pstBest->stPub.i32Priority) ||
          ((pstS->stPub.i32Priority == pstBest->stPub.i32Priority) &&
           (pstS->stPub.i64ID < pstBest->stPub.i64ID)))
      {
        pstBest = pstS;
      }
    }
  }

  if (NULL != pstBest)
  {
    pstBest->stPub.u64ReqTotal++;
    if (BF_PROXY_CB_HALF_OPEN == pstBest->stPub.eCbState)
    {
      pstBest->bHalfOpenInFlight = DM_TRUE;
    }
    return pstBest;
  }
  if ((NULL != piFailStatusOut) && (NULL != pstRt) && (BF_PROXY_ROUTE_NONE != pstRt->eKind))
  {
    *piFailStatusOut = 503;
  }
  return NULL;
}

/* ==================== GAP-B6: Passthrough model_map & [1m] Strip ==================== */

bool_t bf__proxy_is_valid_model_id_ext(dm_in const char *pcModel)
{
  size_t i = 0u;
  size_t uLen = 0u;

  if ((NULL == pcModel) || ('\0' == pcModel[0]))
  {
    return DM_FALSE;
  }
  uLen = strlen(pcModel);
  if ((uLen >= 128u) || (NULL != strstr(pcModel, "..")) || (NULL != strstr(pcModel, "//")) ||
      ('/' == pcModel[0]) || ('/' == pcModel[uLen - 1u]))
  {
    return DM_FALSE;
  }
  for (i = 0u; i < uLen; i++)
  {
    char c = pcModel[i];
    bool_t bOk = ((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) ||
                 ((c >= '0') && (c <= '9')) || ('.' == c) || ('_' == c) || ('-' == c) ||
                 ('/' == c) || (':' == c);
    if (DM_FALSE == bOk)
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

void bf__proxy_strip_1m_suffix(dm_io char *pcModel)
{
  size_t uLen = 0u;
  if (NULL == pcModel)
  {
    return;
  }
  uLen = strlen(pcModel);
  if ((uLen > 4u) && (0 == bf__proxy_strcasecmp(pcModel + (uLen - 4u), "[1m]")))
  {
    pcModel[uLen - 4u] = '\0';
  }
}

void bf__proxy_make_json_ptr_key(dm_in const char *pcKey, dm_out char *pcPtr, dm_in size_t uCap)
{
  size_t uPos = 0u;
  size_t i = 0u;
  if ((NULL == pcPtr) || (uCap < 2u))
  {
    return;
  }
  pcPtr[uPos++] = '/';
  for (i = 0u; (NULL != pcKey) && ('\0' != pcKey[i]) && ((uPos + 2u) < uCap); i++)
  {
    if ('~' == pcKey[i])
    {
      pcPtr[uPos++] = '~';
      pcPtr[uPos++] = '0';
    }
    else if ('/' == pcKey[i])
    {
      pcPtr[uPos++] = '~';
      pcPtr[uPos++] = '1';
    }
    else
    {
      pcPtr[uPos++] = pcKey[i];
    }
  }
  pcPtr[uPos] = '\0';
}

int bf__proxy_rewrite_passthrough_model(dm_in const char *pcBody, dm_in size_t uBodyLen,
                                        dm_in const char *pcModelMapJson, dm_out char **ppcOutBody,
                                        dm_out size_t *puOutLen, dm_out char *pcModelOut,
                                        dm_in size_t uModelCap)
{
  bf_proxy_json_slice_st stRootSl;
  bf_proxy_json_slice_st stValSl;
  dm_json_doc_t *pstDoc = NULL;
  const char *pcOrigModel = NULL;
  char acClean[160];
  char acMapped[160];

  if ((NULL == ppcOutBody) || (NULL == puOutLen))
  {
    return DM_INVALID;
  }
  *ppcOutBody = NULL;
  *puOutLen = 0u;
  if ((NULL != pcModelOut) && (uModelCap > 0u))
  {
    pcModelOut[0] = '\0';
  }
  if ((NULL == pcBody) || (0u == uBodyLen))
  {
    return DM_OK;
  }

  stRootSl.pcStart = pcBody;
  stRootSl.uLen = uBodyLen;
  if ((DM_FALSE == bf__jscan_obj_get(stRootSl, "model", &stValSl)) || (stValSl.uLen < 2u) ||
      ('"' != stValSl.pcStart[0]))
  {
    return DM_OK;
  }

  pstDoc = dm_json_read(pcBody, uBodyLen, BF_PROXY_MAX_REQ_BODY_BYTES, NULL);
  if (NULL == pstDoc)
  {
    return DM_OK;
  }
  pcOrigModel = dm_json_str(dm_json_doc_root(pstDoc), "/model", NULL);
  if ((NULL == pcOrigModel) || ('\0' == pcOrigModel[0]))
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }

  bf_str_copy(acClean, sizeof(acClean), pcOrigModel);
  bf__proxy_strip_1m_suffix(acClean);
  if (DM_FALSE == bf__proxy_is_valid_model_id_ext(acClean))
  {
    dm_json_doc_free(pstDoc);
    return DM_INVALID;
  }

  bf_str_copy(acMapped, sizeof(acMapped), acClean);
  if ((NULL != pcModelMapJson) && ('\0' != pcModelMapJson[0]) &&
      (0 != strcmp(pcModelMapJson, "{}")))
  {
    dm_json_doc_t *pstMap = dm_json_read(pcModelMapJson, strlen(pcModelMapJson), 16384u, NULL);
    if (NULL != pstMap)
    {
      const dm_json_val_t *pstMR = dm_json_doc_root(pstMap);
      char acPtr[256];
      const char *pcHit = NULL;
      bf__proxy_make_json_ptr_key(acClean, acPtr, sizeof(acPtr));
      pcHit = dm_json_str(pstMR, acPtr, NULL);
      if ((NULL == pcHit) && (0 != strcmp(pcOrigModel, acClean)))
      {
        bf__proxy_make_json_ptr_key(pcOrigModel, acPtr, sizeof(acPtr));
        pcHit = dm_json_str(pstMR, acPtr, NULL);
      }
      if (NULL == pcHit)
      {
        pcHit = dm_json_str(pstMR, "/*", NULL);
      }
      if ((NULL != pcHit) && ('\0' != pcHit[0]))
      {
        bf_str_copy(acMapped, sizeof(acMapped), pcHit);
        bf__proxy_strip_1m_suffix(acMapped);
      }
      dm_json_doc_free(pstMap);
    }
  }

  if (DM_FALSE == bf__proxy_is_valid_model_id_ext(acMapped))
  {
    dm_json_doc_free(pstDoc);
    return DM_INVALID;
  }
  if ((NULL != pcModelOut) && (uModelCap > 0u))
  {
    bf_str_copy(pcModelOut, uModelCap, acMapped);
  }
  if (0 == strcmp(pcOrigModel, acMapped))
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  dm_json_doc_free(pstDoc);

  {
    bf_jbuf_st stOut;
    size_t uPrefixLen = (size_t)(stValSl.pcStart - pcBody);
    size_t uSuffixOff = uPrefixLen + stValSl.uLen;
    size_t uSuffixLen = uBodyLen - uSuffixOff;
    int iRc = DM_OK;

    (void)bf_jbuf_init(&stOut, uBodyLen + 64u, DM_MEM_TAG_SCENARIO);
    iRc = bf_jbuf_append_n(&stOut, pcBody, uPrefixLen);
    if (DM_OK == iRc)
    {
      iRc = bf__jbuf_append_json_n(&stOut, acMapped, strlen(acMapped));
    }
    if ((DM_OK == iRc) && (uSuffixLen > 0u))
    {
      iRc = bf_jbuf_append_n(&stOut, pcBody + uSuffixOff, uSuffixLen);
    }
    if (DM_OK != iRc)
    {
      bf_jbuf_fini(&stOut);
      return iRc;
    }
    *ppcOutBody = stOut.pcBuf;
    *puOutLen = stOut.uLen;
  }
  return DM_OK;
}

/* ==================== GAP-B7: Probe Path & Status Classification ==================== */

const char *bf__proxy_default_probe_path(dm_in const char *pcProtocol, dm_in const char *pcVendor,
                                         dm_in const char *pcTemplateID,
                                         dm_in const char *pcExplicitProbe)
{
  (void)pcProtocol;
  (void)pcVendor;
  (void)pcTemplateID;
  if ((NULL != pcExplicitProbe) && ('/' == pcExplicitProbe[0]))
  {
    return pcExplicitProbe;
  }
  return "/v1/models";
}

void bf__proxy_classify_probe_status(dm_in int iHttpStatus, dm_io bf_proxy_test_res_st *pstRes)
{
  if (NULL == pstRes)
  {
    return;
  }
  pstRes->i32HttpStatus = (int32)iHttpStatus;
  if ((iHttpStatus >= 200) && (iHttpStatus <= 299))
  {
    pstRes->bReachable = DM_TRUE;
    pstRes->bAuthOk = DM_TRUE;
    pstRes->acError[0] = '\0';
  }
  else if ((401 == iHttpStatus) || (403 == iHttpStatus))
  {
    pstRes->bReachable = DM_FALSE;
    pstRes->bAuthOk = DM_FALSE;
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError), "auth_failed");
  }
  else if ((404 == iHttpStatus) || (405 == iHttpStatus))
  {
    pstRes->bReachable = DM_FALSE;
    pstRes->bAuthOk = DM_FALSE;
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError), "probe_path_not_supported");
  }
  else if ((iHttpStatus >= 500) && (iHttpStatus <= 599))
  {
    pstRes->bReachable = DM_FALSE;
    pstRes->bAuthOk = DM_FALSE;
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError), "upstream_5xx");
  }
  else
  {
    pstRes->bReachable = DM_FALSE;
    pstRes->bAuthOk = DM_FALSE;
    bf_str_copy(pstRes->acError, sizeof(pstRes->acError), "http_error");
  }
}
