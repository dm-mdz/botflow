/**
 ******************************************************************************
 * @file    bf_api_proxy.c
 * @brief   本地 LLM 聚合代理池主控制面：生命周期、256-bit 令牌、熔断状态机、
 *          BF-ARCH-06 敏感帧强检、M6 用量/预算桥接、M2 推送及 6913~6918 RPC 分发。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.proxy"

#include "bf_api_proxy_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/usage/bf_svc_usage.h"

#include <stdio.h>
#include <string.h>

static bf_proxy_state_st g_stProxy;

bf_proxy_state_st *bf__proxy_state(void)
{
  return &g_stProxy;
}

/* ==================== Common Utilities ==================== */

char bf__proxy_ascii_lower(dm_in char cCh)
{
  if ((cCh >= 'A') && (cCh <= 'Z'))
  {
    return (char)(cCh + ('a' - 'A'));
  }
  return cCh;
}

int bf__proxy_strcasecmp(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t i = 0u;

  if ((NULL == pcA) || (NULL == pcB))
  {
    return (pcA == pcB) ? 0 : -1;
  }
  while (('\0' != pcA[i]) && ('\0' != pcB[i]))
  {
    char cA = bf__proxy_ascii_lower(pcA[i]);
    char cB = bf__proxy_ascii_lower(pcB[i]);
    if (cA != cB)
    {
      return (int)(uint8)cA - (int)(uint8)cB;
    }
    i++;
  }
  return (int)(uint8)bf__proxy_ascii_lower(pcA[i]) - (int)(uint8)bf__proxy_ascii_lower(pcB[i]);
}

int bf__proxy_strncasecmp(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uLen)
{
  size_t i = 0u;

  for (i = 0u; i < uLen; i++)
  {
    char cA = bf__proxy_ascii_lower(pcA[i]);
    char cB = bf__proxy_ascii_lower(pcB[i]);
    if (cA != cB)
    {
      return (int)(uint8)cA - (int)(uint8)cB;
    }
    if ('\0' == cA)
    {
      return 0;
    }
  }
  return 0;
}

const char *bf__proxy_bridge_mode_str(dm_in bf_proxy_bridge_mode_et eMode)
{
  switch (eMode)
  {
  case BF_PROXY_BRIDGE_ANTHROPIC_TO_GEMINI:
    return "anthropic_to_gemini";
  case BF_PROXY_BRIDGE_GEMINI_TO_ANTHROPIC:
    return "gemini_to_anthropic";
  case BF_PROXY_BRIDGE_NONE:
  default:
    return "none";
  }
}

bf_proxy_bridge_mode_et bf__proxy_bridge_mode_parse(dm_in const char *pcStr)
{
  if (NULL == pcStr)
  {
    return BF_PROXY_BRIDGE_NONE;
  }
  if (0 == strcmp(pcStr, "anthropic_to_gemini"))
  {
    return BF_PROXY_BRIDGE_ANTHROPIC_TO_GEMINI;
  }
  if (0 == strcmp(pcStr, "gemini_to_anthropic"))
  {
    return BF_PROXY_BRIDGE_GEMINI_TO_ANTHROPIC;
  }
  return BF_PROXY_BRIDGE_NONE;
}

const char *bf__proxy_auth_mode_str(dm_in bf_proxy_auth_mode_et eMode)
{
  switch (eMode)
  {
  case BF_PROXY_AUTH_X_API_KEY:
    return "x_api_key";
  case BF_PROXY_AUTH_QUERY:
    return "query";
  case BF_PROXY_AUTH_BEARER:
  default:
    return "bearer";
  }
}

bf_proxy_auth_mode_et bf__proxy_auth_mode_parse(dm_in const char *pcStr)
{
  if (NULL == pcStr)
  {
    return BF_PROXY_AUTH_BEARER;
  }
  if (0 == strcmp(pcStr, "x_api_key"))
  {
    return BF_PROXY_AUTH_X_API_KEY;
  }
  if (0 == strcmp(pcStr, "query"))
  {
    return BF_PROXY_AUTH_QUERY;
  }
  return BF_PROXY_AUTH_BEARER;
}

const char *bf__proxy_cb_state_str(dm_in bf_proxy_cb_state_et eState)
{
  switch (eState)
  {
  case BF_PROXY_CB_OPEN:
    return "OPEN";
  case BF_PROXY_CB_HALF_OPEN:
    return "HALF_OPEN";
  case BF_PROXY_CB_CLOSED:
  default:
    return "CLOSED";
  }
}

/* ==================== Token Generation & Defaults ==================== */

static int proxy__gen_token(dm_out char acOut[BF_PROXY_TOKEN_CAP])
{
  static const char acHex[] = "0123456789abcdef";
  uint8 au8Rand[32];
  size_t i = 0u;
  int iRc = DM_OK;

  memset(au8Rand, 0, sizeof(au8Rand));
  iRc = dm_crypto_random(au8Rand, sizeof(au8Rand));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  memcpy(acOut, BF_PROXY_TOKEN_PREFIX, 6u);
  for (i = 0u; i < 32u; i++)
  {
    acOut[6u + (i * 2u)] = acHex[(au8Rand[i] >> 4u) & 0x0Fu];
    acOut[6u + (i * 2u) + 1u] = acHex[au8Rand[i] & 0x0Fu];
  }
  acOut[BF_PROXY_TOKEN_LEN] = '\0';
  dm_crypto_zero(au8Rand, sizeof(au8Rand));
  return DM_OK;
}

static void proxy__set_default_config(dm_out bf_proxy_config_st *pstCfg)
{
  memset(pstCfg, 0, sizeof(*pstCfg));
  pstCfg->bEnabled = DM_FALSE;
  pstCfg->u16ListenPort = 0u;
  pstCfg->u32DefaultCbFails = 3u;
  pstCfg->u32DefaultCbCooldownMs = 30000u;
  pstCfg->bFailoverOn429 = DM_TRUE;
  pstCfg->bFailoverOn5xx = DM_TRUE;
  pstCfg->u32MaxFailoverHops = 3u;
  pstCfg->bProtocolBridgeOn = DM_FALSE;
  pstCfg->i64ConfigEpoch = 1;
  pstCfg->i64UpdatedMs = bf_now_utc_ms();
}

static uint16 proxy__effective_self_port(void)
{
  if (0u != g_stProxy.u16BoundPort)
  {
    return g_stProxy.u16BoundPort;
  }
  return g_stProxy.stCfg.u16ListenPort;
}

/* ==================== Lifecycle ==================== */

int bf_api_proxy_init(dm_in const bf_proxy_hooks_st *pstHooks)
{
  int iRc = DM_OK;
  dm_db_st *pstDb = NULL;

  if (DM_TRUE == g_stProxy.bInited)
  {
    if (NULL != pstHooks)
    {
      g_stProxy.stHooks = *pstHooks;
    }
    return DM_OK;
  }

  memset(&g_stProxy, 0, sizeof(g_stProxy));
  proxy__set_default_config(&g_stProxy.stCfg);
  g_stProxy.i64NextUpstreamID = 1;
  g_stProxy.stHooks.bForwardUsageToM6 = DM_TRUE;
  if (NULL != pstHooks)
  {
    g_stProxy.stHooks = *pstHooks;
  }

  iRc = proxy__gen_token(g_stProxy.acToken);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  pstDb = dm_db_init_handle();
  if (NULL != pstDb)
  {
    iRc = bf__proxy_store_migrate_init(pstDb);
    if (DM_OK != iRc)
    {
      dm_crypto_zero(g_stProxy.acToken, sizeof(g_stProxy.acToken));
      return iRc;
    }
    iRc = bf__proxy_store_load_init(pstDb, &g_stProxy);
    if (DM_OK != iRc)
    {
      dm_crypto_zero(g_stProxy.acToken, sizeof(g_stProxy.acToken));
      return iRc;
    }
  }

  g_stProxy.bInited = DM_TRUE;

  if (DM_TRUE == g_stProxy.stCfg.bEnabled)
  {
    iRc = bf__proxy_http_start(&g_stProxy, g_stProxy.stCfg.u16ListenPort);
    if (DM_OK != iRc)
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PROXY_AUTOSTART_FAIL", .i32Rc = iRc}), "err=%s",
                  dm_errno_str(iRc));
    }
  }
  return DM_OK;
}

void bf_api_proxy_fini(void)
{
  uint32 i = 0u;

  if (DM_FALSE == g_stProxy.bInited)
  {
    return;
  }
  g_stProxy.bStopping = DM_TRUE;
  bf__proxy_http_stop(&g_stProxy);
  bf__proxy_probe_fini();
  bf__proxy_tls_global_fini();

  dm_crypto_zero(g_stProxy.acToken, sizeof(g_stProxy.acToken));
  for (i = 0u; i < BF_PROXY_UPSTREAM_MAX; i++)
  {
    dm_crypto_zero(g_stProxy.astUpstreams[i].acSecretPlain,
                   sizeof(g_stProxy.astUpstreams[i].acSecretPlain));
  }
  memset(&g_stProxy, 0, sizeof(g_stProxy));
}

/* ==================== Circuit Breaker & Telemetry ==================== */

static void proxy__emit_circuit_ev(dm_in const bf_proxy_upstream_slot_st *pstSlot,
                                   dm_in bf_proxy_cb_state_et eOld, dm_in bf_proxy_cb_state_et eNew,
                                   dm_in int iErrCode)
{
  bf_proxy_circuit_ev_st stEv;
  bf_jbuf_st stJson;
  const char *pcOld = bf__proxy_cb_state_str(eOld);
  const char *pcNew = bf__proxy_cb_state_str(eNew);

  memset(&stEv, 0, sizeof(stEv));
  stEv.i64UpstreamID = pstSlot->stPub.i64ID;
  bf_str_copy(stEv.acVendor, sizeof(stEv.acVendor), pstSlot->stPub.acVendor);
  bf_str_copy(stEv.acName, sizeof(stEv.acName), pstSlot->stPub.acName);
  stEv.eOldState = eOld;
  stEv.eNewState = eNew;
  stEv.u32ConsecFails = pstSlot->stPub.u32ConsecFails;
  stEv.i64OpenUntilMs = pstSlot->stPub.i64OpenUntilMs;
  stEv.iErrCode = iErrCode;

  if (NULL != g_stProxy.stHooks.pfOnCircuit)
  {
    g_stProxy.stHooks.pfOnCircuit(&stEv, g_stProxy.stHooks.pvUser);
  }
  /* P2-1: escape all string fields with bf__jbuf_append_json_n */
  (void)bf_jbuf_init(&stJson, 0u, DM_MEM_TAG_SCENARIO);
  if ((DM_OK == bf_jbuf_append_s(&stJson, "{\"event\":\"EV_PROXY_CIRCUIT\",\"upstream_id\":")) &&
      (DM_OK == bf_jbuf_append_i64(&stJson, stEv.i64UpstreamID)) &&
      (DM_OK == bf_jbuf_append_s(&stJson, ",\"vendor\":")) &&
      (DM_OK == bf__jbuf_append_json_n(&stJson, stEv.acVendor, strlen(stEv.acVendor))) &&
      (DM_OK == bf_jbuf_append_s(&stJson, ",\"name\":")) &&
      (DM_OK == bf__jbuf_append_json_n(&stJson, stEv.acName, strlen(stEv.acName))) &&
      (DM_OK == bf_jbuf_append_s(&stJson, ",\"old_state\":")) &&
      (DM_OK == bf__jbuf_append_json_n(&stJson, pcOld, strlen(pcOld))) &&
      (DM_OK == bf_jbuf_append_s(&stJson, ",\"new_state\":")) &&
      (DM_OK == bf__jbuf_append_json_n(&stJson, pcNew, strlen(pcNew))) &&
      (DM_OK == bf_jbuf_append_s(&stJson, ",\"consec_fails\":")) &&
      (DM_OK == bf_jbuf_append_i64(&stJson, (int64)stEv.u32ConsecFails)) &&
      (DM_OK == bf_jbuf_append_s(&stJson, ",\"err_code\":")) &&
      (DM_OK == bf_jbuf_append_i64(&stJson, (int64)iErrCode)) &&
      (DM_OK == bf_jbuf_append_c(&stJson, '}')))
  {
    (void)push_emit(BF_TOPIC_PROXY, "EV_PROXY_CIRCUIT", stJson.pcBuf, (uint32)stJson.uLen);
  }
  bf_jbuf_fini(&stJson);
}

void bf__proxy_emit_usage(dm_in const bf_proxy_usage_ev_st *pstEv)
{
  bf_jbuf_st stJson;

  if (NULL == pstEv)
  {
    return;
  }
  if (NULL != g_stProxy.stHooks.pfOnUsage)
  {
    g_stProxy.stHooks.pfOnUsage(pstEv, g_stProxy.stHooks.pvUser);
  }
  if (DM_TRUE == g_stProxy.stHooks.bForwardUsageToM6)
  {
    bf_usage_turn_in_st stTurn;
    memset(&stTurn, 0, sizeof(stTurn));
    stTurn.i64TurnID = bf_now_mono_ms();
    stTurn.i64ProjID = pstEv->i64ProjID;
    stTurn.pcDeviceID = "local";
    stTurn.pcVendor = ('\0' != pstEv->acVendor[0]) ? pstEv->acVendor : "claude";
    stTurn.pcModel = pstEv->acModel;
    stTurn.i64ProviderID = pstEv->i64UpstreamID;
    stTurn.i64RawInputTokens = pstEv->i64InputTokens;
    stTurn.i64RawOutputTokens = pstEv->i64OutputTokens;
    stTurn.i64RawCacheReadTokens = pstEv->i64CacheReadTokens;
    stTurn.i64RawCacheCreateTokens = pstEv->i64CacheCreateTokens;
    stTurn.i64RawReasoningTokens = pstEv->i64ReasoningTokens;
    stTurn.i64StartMs = pstEv->i64StartMs;
    stTurn.i64FirstChunkMs = pstEv->i64FirstChunkMs;
    stTurn.i64EndMs = pstEv->i64EndMs;
    stTurn.bAlreadyNormalized = DM_TRUE;
    stTurn.pcDataSource = "proxy";
    (void)usage_record_turn(&stTurn);
  }
  /* P2-1: escape all string fields with bf__jbuf_append_json_n */
  (void)bf_jbuf_init(&stJson, 0u, DM_MEM_TAG_SCENARIO);
  if ((DM_OK == bf_jbuf_append_s(&stJson, "{\"event\":\"EV_PROXY_USAGE\",\"proj_id\":")) &&
      (DM_OK == bf_jbuf_append_i64(&stJson, pstEv->i64ProjID)) &&
      (DM_OK == bf_jbuf_append_s(&stJson, ",\"upstream_id\":")) &&
      (DM_OK == bf_jbuf_append_i64(&stJson, pstEv->i64UpstreamID)) &&
      (DM_OK == bf_jbuf_append_s(&stJson, ",\"vendor\":")) &&
      (DM_OK == bf__jbuf_append_json_n(&stJson, pstEv->acVendor, strlen(pstEv->acVendor))) &&
      (DM_OK == bf_jbuf_append_s(&stJson, ",\"model\":")) &&
      (DM_OK == bf__jbuf_append_json_n(&stJson, pstEv->acModel, strlen(pstEv->acModel))) &&
      (DM_OK == bf_jbuf_append_s(&stJson, ",\"input_tokens\":")) &&
      (DM_OK == bf_jbuf_append_i64(&stJson, pstEv->i64InputTokens)) &&
      (DM_OK == bf_jbuf_append_s(&stJson, ",\"output_tokens\":")) &&
      (DM_OK == bf_jbuf_append_i64(&stJson, pstEv->i64OutputTokens)) &&
      (DM_OK == bf_jbuf_append_s(&stJson, ",\"cache_read_tokens\":")) &&
      (DM_OK == bf_jbuf_append_i64(&stJson, pstEv->i64CacheReadTokens)) &&
      (DM_OK == bf_jbuf_append_c(&stJson, '}')))
  {
    (void)push_emit(BF_TOPIC_PROXY, "EV_PROXY_USAGE", stJson.pcBuf, (uint32)stJson.uLen);
  }
  bf_jbuf_fini(&stJson);
}

bool_t bf__proxy_check_budget_blocked(dm_in int64 i64ProjID)
{
  bf_budget_level_et eLevel = BF_BUDGET_OK;

  if (NULL != g_stProxy.stHooks.pfIsBudgetBlocked)
  {
    return g_stProxy.stHooks.pfIsBudgetBlocked(i64ProjID, g_stProxy.stHooks.pvUser);
  }
  if (DM_OK == budget_check_gate(i64ProjID, &eLevel))
  {
    return (BF_BUDGET_BLOCKED == eLevel) ? DM_TRUE : DM_FALSE;
  }
  return DM_FALSE;
}

static bool_t proxy__id_in_list(dm_in int64 i64ID, dm_in const int64 *pi64List,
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

static bool_t proxy__vendor_matches_pass(dm_in const char *pcVendorOpt,
                                         dm_in const char *pcUpVendor, dm_in bool_t bAllowFallback)
{
  if ((NULL == pcVendorOpt) || ('\0' == pcVendorOpt[0]))
  {
    return DM_TRUE;
  }
  if (0 == bf__proxy_strcasecmp(pcUpVendor, pcVendorOpt))
  {
    return DM_TRUE;
  }
  if ((DM_TRUE == bAllowFallback) && (0 == bf__proxy_strcasecmp(pcVendorOpt, "opencode")))
  {
    if ((0 == bf__proxy_strcasecmp(pcUpVendor, "openai")) ||
        (0 == bf__proxy_strcasecmp(pcUpVendor, "anthropic")) ||
        (0 == bf__proxy_strcasecmp(pcUpVendor, "claude")) ||
        (0 == bf__proxy_strcasecmp(pcUpVendor, "codex")))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bf_proxy_upstream_slot_st *bf__proxy_pick_upstream(dm_in const char *pcVendorOpt,
                                                   dm_in const int64 *pi64TriedIds,
                                                   dm_in uint32 u32TriedCount,
                                                   dm_in int64 i64NowMonoMs)
{
  bf_proxy_upstream_slot_st *pstBest = NULL;
  uint32 u32Pass = 0u;
  uint32 u32MaxPass =
      ((NULL != pcVendorOpt) && (0 == bf__proxy_strcasecmp(pcVendorOpt, "opencode"))) ? 2u : 1u;

  for (u32Pass = 0u; (u32Pass < u32MaxPass) && (NULL == pstBest); u32Pass++)
  {
    bool_t bAllowFallback = (u32Pass > 0u) ? DM_TRUE : DM_FALSE;
    uint32 i = 0u;
    for (i = 0u; i < BF_PROXY_UPSTREAM_MAX; i++)
    {
      bf_proxy_upstream_slot_st *pstS = &g_stProxy.astUpstreams[i];

      if ((DM_FALSE == pstS->bUsed) || (DM_FALSE == pstS->stPub.bEnabled))
      {
        continue;
      }
      if (DM_TRUE != proxy__vendor_matches_pass(pcVendorOpt, pstS->stPub.acVendor, bAllowFallback))
      {
        continue;
      }
      if (DM_TRUE == proxy__id_in_list(pstS->stPub.i64ID, pi64TriedIds, u32TriedCount))
      {
        continue;
      }

      if (BF_PROXY_CB_OPEN == pstS->stPub.eCbState)
      {
        if (i64NowMonoMs >= pstS->stPub.i64OpenUntilMs)
        {
          pstS->stPub.eCbState = BF_PROXY_CB_HALF_OPEN;
          pstS->bHalfOpenInFlight = DM_FALSE;
          proxy__emit_circuit_ev(pstS, BF_PROXY_CB_OPEN, BF_PROXY_CB_HALF_OPEN, DM_OK);
        }
        else
        {
          continue;
        }
      }
      if ((BF_PROXY_CB_HALF_OPEN == pstS->stPub.eCbState) && (DM_TRUE == pstS->bHalfOpenInFlight))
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
  }
  return pstBest;
}

void bf__proxy_record_upstream_success(dm_io bf_proxy_upstream_slot_st *pstSlot)
{
  bf_proxy_cb_state_et eOld = BF_PROXY_CB_CLOSED;

  if (NULL == pstSlot)
  {
    return;
  }
  eOld = pstSlot->stPub.eCbState;
  pstSlot->bHalfOpenInFlight = DM_FALSE;
  pstSlot->stPub.u32ConsecFails = 0u;
  pstSlot->stPub.i64OpenUntilMs = 0;
  pstSlot->stPub.eCbState = BF_PROXY_CB_CLOSED;
  if (BF_PROXY_CB_CLOSED != eOld)
  {
    proxy__emit_circuit_ev(pstSlot, eOld, BF_PROXY_CB_CLOSED, DM_OK);
  }
}

void bf__proxy_record_upstream_failure(dm_io bf_proxy_upstream_slot_st *pstSlot, dm_in int iErrCode,
                                       dm_in int64 i64NowMonoMs)
{
  bf_proxy_cb_state_et eOld = BF_PROXY_CB_CLOSED;
  uint32 u32Threshold = 0u;
  uint32 u32Cooldown = 0u;

  if (NULL == pstSlot)
  {
    return;
  }
  eOld = pstSlot->stPub.eCbState;
  pstSlot->bHalfOpenInFlight = DM_FALSE;
  pstSlot->stPub.u32ConsecFails++;
  pstSlot->stPub.u64FailTotal++;

  u32Threshold = (pstSlot->stPub.u32CbFails > 0u) ? pstSlot->stPub.u32CbFails
                                                  : g_stProxy.stCfg.u32DefaultCbFails;
  if (0u == u32Threshold)
  {
    u32Threshold = 3u;
  }
  u32Cooldown = (pstSlot->stPub.u32CbCooldownMs > 0u) ? pstSlot->stPub.u32CbCooldownMs
                                                      : g_stProxy.stCfg.u32DefaultCbCooldownMs;
  if (u32Cooldown < 1000u)
  {
    u32Cooldown = 30000u;
  }

  if ((BF_PROXY_CB_HALF_OPEN == eOld) || (pstSlot->stPub.u32ConsecFails >= u32Threshold))
  {
    pstSlot->stPub.eCbState = BF_PROXY_CB_OPEN;
    pstSlot->stPub.i64OpenUntilMs = i64NowMonoMs + (int64)u32Cooldown;
    if (BF_PROXY_CB_OPEN != eOld)
    {
      proxy__emit_circuit_ev(pstSlot, eOld, BF_PROXY_CB_OPEN, iErrCode);
    }
  }
}

/* ==================== Management APIs ==================== */

int bf_proxy_status_get(dm_out bf_proxy_status_st *pstOut)
{
  uint32 i = 0u;
  uint32 u32Count = 0u;
  uint32 u32Open = 0u;

  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->bInited = g_stProxy.bInited;
  if (DM_FALSE == g_stProxy.bInited)
  {
    return DM_OK;
  }
  for (i = 0u; i < BF_PROXY_UPSTREAM_MAX; i++)
  {
    if (DM_TRUE == g_stProxy.astUpstreams[i].bUsed)
    {
      u32Count++;
      if (BF_PROXY_CB_OPEN == g_stProxy.astUpstreams[i].stPub.eCbState)
      {
        u32Open++;
      }
    }
  }
  pstOut->bEnabled = g_stProxy.stCfg.bEnabled;
  pstOut->bListening = g_stProxy.bListening;
  pstOut->u16ListenPort =
      (g_stProxy.u16BoundPort > 0u) ? g_stProxy.u16BoundPort : g_stProxy.stCfg.u16ListenPort;
  pstOut->bProtocolBridgeOn = g_stProxy.stCfg.bProtocolBridgeOn;
  pstOut->i64ConfigEpoch = g_stProxy.stCfg.i64ConfigEpoch;
  pstOut->u32UpstreamCount = u32Count;
  pstOut->u32OpenCircuitCount = u32Open;
  pstOut->u64TotalRequests = g_stProxy.u64TotalRequests;
  pstOut->u64TotalFailovers = g_stProxy.u64TotalFailovers;
  pstOut->u64TotalMidStreamAborts = g_stProxy.u64TotalMidStreamAborts;
  pstOut->u64TotalAuthRejects = g_stProxy.u64TotalAuthRejects;
  pstOut->u64TotalBudgetRejects = g_stProxy.u64TotalBudgetRejects;
  pstOut->iLastErrCode = g_stProxy.iLastErrCode;
  return DM_OK;
}

static int proxy__revalidate_upstreams_on_port(dm_in uint16 u16Port)
{
  uint32 u32Idx = 0u;

  for (u32Idx = 0u; u32Idx < BF_PROXY_UPSTREAM_MAX; u32Idx++)
  {
    if (DM_TRUE != g_stProxy.astUpstreams[u32Idx].bUsed)
    {
      continue;
    }
    int iVRc =
        bf_proxy_validate_upstream_url(g_stProxy.astUpstreams[u32Idx].stPub.acBaseUrl, u16Port);
    if (DM_OK != iVRc)
    {
      return iVRc;
    }
  }
  return DM_OK;
}

int bf_proxy_config_set(dm_in const bf_proxy_config_st *pstCfg, dm_in bf_proxy_done_cb pfDone,
                        dm_io void *pvUser)
{
  bf_proxy_config_st stNext;
  bool_t bNeedRestart = DM_FALSE;
  int iRc = DM_OK;

  if (DM_FALSE == g_stProxy.bInited)
  {
    return DM_LINK_ERR_STATE;
  }
  if (NULL == pstCfg)
  {
    return DM_INVALID;
  }
  stNext = *pstCfg;
  if (0u == stNext.u32DefaultCbFails)
  {
    stNext.u32DefaultCbFails = g_stProxy.stCfg.u32DefaultCbFails;
  }
  if (0u == stNext.u32DefaultCbCooldownMs)
  {
    stNext.u32DefaultCbCooldownMs = g_stProxy.stCfg.u32DefaultCbCooldownMs;
  }
  if ((stNext.u32DefaultCbFails < 1u) || (stNext.u32DefaultCbFails > 20u) ||
      (stNext.u32DefaultCbCooldownMs < 1000u) || (stNext.u32DefaultCbCooldownMs > 600000u) ||
      (stNext.u32MaxFailoverHops > 16u))
  {
    return DM_RANGE;
  }

  if ((g_stProxy.stCfg.bEnabled != stNext.bEnabled) ||
      ((DM_TRUE == stNext.bEnabled) && (0u != stNext.u16ListenPort) &&
       (stNext.u16ListenPort != g_stProxy.u16BoundPort)) ||
      ((DM_TRUE == stNext.bEnabled) && (DM_FALSE == g_stProxy.bListening)))
  {
    bNeedRestart = DM_TRUE;
  }

  if (DM_FALSE == bNeedRestart)
  {
    stNext.i64ConfigEpoch = g_stProxy.stCfg.i64ConfigEpoch + 1;
    stNext.i64UpdatedMs = bf_now_utc_ms();
    g_stProxy.stCfg = stNext;
    return bf__proxy_store_save_config_async(&g_stProxy.stCfg, pfDone, pvUser);
  }

  {
    bf_proxy_config_st stPrev = g_stProxy.stCfg;
    stNext.i64ConfigEpoch = g_stProxy.stCfg.i64ConfigEpoch + 1;
    stNext.i64UpdatedMs = bf_now_utc_ms();
    g_stProxy.stCfg = stNext;
    bf__proxy_http_stop(&g_stProxy);
    if (DM_TRUE == g_stProxy.stCfg.bEnabled)
    {
      iRc = bf__proxy_http_start(&g_stProxy, g_stProxy.stCfg.u16ListenPort);
      if (DM_OK != iRc)
      {
        g_stProxy.stCfg = stPrev;
        return iRc;
      }
      /* P1-3: re-validate all existing upstreams against the actual bound port */
      iRc = proxy__revalidate_upstreams_on_port(g_stProxy.u16BoundPort);
      if (DM_OK != iRc)
      {
        bf__proxy_http_stop(&g_stProxy);
        g_stProxy.stCfg = stPrev;
        if (DM_TRUE == stPrev.bEnabled)
        {
          (void)bf__proxy_http_start(&g_stProxy, stPrev.u16ListenPort);
        }
        return iRc;
      }
    }
  }

  return bf__proxy_store_save_config_async(&g_stProxy.stCfg, pfDone, pvUser);
}

int bf_proxy_upstream_list(dm_out bf_proxy_upstream_st *pastOut, dm_in uint32 u32Cap,
                           dm_out uint32 *pu32CountOut)
{
  uint32 u32N = 0u;
  uint32 i = 0u;
  uint32 j = 0u;

  if ((DM_FALSE == g_stProxy.bInited) || (NULL == pu32CountOut))
  {
    return (DM_FALSE == g_stProxy.bInited) ? DM_LINK_ERR_STATE : DM_INVALID;
  }
  *pu32CountOut = 0u;

  for (i = 0u; i < BF_PROXY_UPSTREAM_MAX; i++)
  {
    if (DM_TRUE == g_stProxy.astUpstreams[i].bUsed)
    {
      if ((NULL != pastOut) && (u32N < u32Cap))
      {
        pastOut[u32N] = g_stProxy.astUpstreams[i].stPub;
      }
      u32N++;
    }
  }
  /* Insertion sort by (priority ASC, id ASC) */
  if (NULL != pastOut)
  {
    uint32 u32Limit = (u32N < u32Cap) ? u32N : u32Cap;
    for (i = 1u; i < u32Limit; i++)
    {
      bf_proxy_upstream_st stKey = pastOut[i];
      j = i;
      while ((j > 0u) && ((pastOut[j - 1u].i32Priority > stKey.i32Priority) ||
                          ((pastOut[j - 1u].i32Priority == stKey.i32Priority) &&
                           (pastOut[j - 1u].i64ID > stKey.i64ID))))
      {
        pastOut[j] = pastOut[j - 1u];
        j--;
      }
      pastOut[j] = stKey;
    }
  }
  *pu32CountOut = u32N;
  return DM_OK;
}

static int proxy__validate_upsert_url(dm_in const char *pcBaseUrl, dm_in bool_t bAllowSs)
{
  if (DM_TRUE == bAllowSs)
  {
    bf_proxy_url_parts_st stU;
    int iRc = bf__proxy_parse_url(pcBaseUrl, &stU);
    if ((DM_OK == iRc) && ((DM_FALSE == stU.bIsHttps) ||
                           (DM_FALSE == bf_proxy_host_is_lan_private(stU.acHost, NULL))))
    {
      return BF_PROXY_E_FORBIDDEN_HOST;
    }
    if ((DM_OK == iRc) && (0u != proxy__effective_self_port()) &&
        (stU.u16Port == proxy__effective_self_port()))
    {
      return BF_PROXY_E_LOOP_DETECTED;
    }
    return iRc;
  }
  return bf_proxy_validate_upstream_url(pcBaseUrl, proxy__effective_self_port());
}

static bf_proxy_upstream_slot_st *proxy__find_or_alloc_slot(dm_in const char *pcVendor,
                                                            dm_in const char *pcName)
{
  uint32 i = 0u;

  for (i = 0u; i < BF_PROXY_UPSTREAM_MAX; i++)
  {
    if ((DM_TRUE == g_stProxy.astUpstreams[i].bUsed) &&
        (0 == strcmp(g_stProxy.astUpstreams[i].stPub.acVendor, pcVendor)) &&
        (0 == strcmp(g_stProxy.astUpstreams[i].stPub.acName, pcName)))
    {
      return &g_stProxy.astUpstreams[i];
    }
  }
  for (i = 0u; i < BF_PROXY_UPSTREAM_MAX; i++)
  {
    if (DM_FALSE == g_stProxy.astUpstreams[i].bUsed)
    {
      bf_proxy_upstream_slot_st *pstS = &g_stProxy.astUpstreams[i];
      memset(pstS, 0, sizeof(*pstS));
      pstS->bUsed = DM_TRUE;
      pstS->stPub.i64ID = g_stProxy.i64NextUpstreamID++;
      pstS->stPub.eCbState = BF_PROXY_CB_CLOSED;
      return pstS;
    }
  }
  return NULL;
}

static void proxy__upsert_sync_vault_secret(dm_io bf_proxy_upstream_slot_st *pstTarget,
                                            dm_in const char *pcApiKey)
{
  dm_json_mut_doc_t *pstVDoc = NULL;
  dm_json_mut_val_t *pstVObj = NULL;
  size_t uVLen = 0u;
  char *pcVJson = NULL;

  dm_crypto_zero(pstTarget->acSecretPlain, sizeof(pstTarget->acSecretPlain));
  bf_str_copy(pstTarget->acSecretPlain, sizeof(pstTarget->acSecretPlain), pcApiKey);
  pstTarget->stPub.bHasSecret = ('\0' != pcApiKey[0]) ? DM_TRUE : DM_FALSE;
  if ('\0' == pcApiKey[0])
  {
    return;
  }
  /* P1-3: sync API key into M4 Vault if initialized (zero plaintext in SQLite) */
  pstVDoc = dm_json_mut_new(DM_TRUE);
  if (NULL == pstVDoc)
  {
    return;
  }
  pstVObj = dm_json_mut_obj(pstVDoc);
  dm_json_mut_set_root(pstVDoc, pstVObj);
  (void)dm_json_mut_obj_add_str(pstVDoc, pstVObj, "ref_id", pstTarget->stPub.acSecretRef);
  (void)dm_json_mut_obj_add_str(pstVDoc, pstVObj, "scope", "botflow.proxy.upstream");
  (void)dm_json_mut_obj_add_str(pstVDoc, pstVObj, "username", pstTarget->stPub.acName);
  (void)dm_json_mut_obj_add_str(pstVDoc, pstVObj, "secret", pcApiKey);
  pcVJson = dm_json_write_sensitive(pstVDoc, &uVLen);
  if (NULL != pcVJson)
  {
    (void)gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)pcVJson, uVLen, NULL, 0u);
    dm_json_free_sensitive(pcVJson);
  }
  dm_json_mut_free(pstVDoc);
}

static void proxy__upsert_populate_slot(dm_io bf_proxy_upstream_slot_st *pstTarget,
                                        dm_in const dm_json_val_t *pstRoot,
                                        dm_in const char *pcVendor, dm_in const char *pcName,
                                        dm_in const char *pcBaseUrl, dm_in const char *pcModelMap,
                                        dm_in int64 i64Pri, dm_in int64 i64Weight,
                                        dm_in int64 i64CbFails, dm_in int64 i64CbCool)
{
  const char *pcAuthMode = dm_json_str(pstRoot, "/auth_mode", "bearer");
  const char *pcSecretRef = dm_json_str(pstRoot, "/secret_ref", "");
  const char *pcApiKey = dm_json_str(pstRoot, "/api_key", NULL);
  const char *pcBridge = dm_json_str(pstRoot, "/bridge_mode", "none");

  bf_str_copy(pstTarget->stPub.acVendor, sizeof(pstTarget->stPub.acVendor), pcVendor);
  bf_str_copy(pstTarget->stPub.acName, sizeof(pstTarget->stPub.acName), pcName);
  bf_str_copy(pstTarget->stPub.acBaseUrl, sizeof(pstTarget->stPub.acBaseUrl), pcBaseUrl);
  pstTarget->stPub.eAuthMode = bf__proxy_auth_mode_parse(pcAuthMode);
  if ((NULL != pcSecretRef) && ('\0' != pcSecretRef[0]))
  {
    bf_str_copy(pstTarget->stPub.acSecretRef, sizeof(pstTarget->stPub.acSecretRef), pcSecretRef);
  }
  else if ('\0' == pstTarget->stPub.acSecretRef[0])
  {
    (void)snprintf(pstTarget->stPub.acSecretRef, sizeof(pstTarget->stPub.acSecretRef),
                   "botflow.proxy.upstream.%lld", (long long)pstTarget->stPub.i64ID);
  }
  if (NULL != pcApiKey)
  {
    proxy__upsert_sync_vault_secret(pstTarget, pcApiKey);
  }
  pstTarget->stPub.i32Priority = (int32)i64Pri;
  pstTarget->stPub.i32Weight = (int32)i64Weight;
  pstTarget->stPub.u32CbFails = (uint32)i64CbFails;
  pstTarget->stPub.u32CbCooldownMs = (uint32)i64CbCool;
  bf_str_copy(pstTarget->stPub.acModelMapJson, sizeof(pstTarget->stPub.acModelMapJson), pcModelMap);
  pstTarget->stPub.eBridgeMode = bf__proxy_bridge_mode_parse(pcBridge);
  pstTarget->stPub.bEnabled = dm_json_bool(pstRoot, "/enabled", DM_TRUE);
  pstTarget->stPub.bAllowSelfSigned = dm_json_bool(pstRoot, "/allow_self_signed", DM_FALSE);
  pstTarget->stPub.i64UpdatedMs = bf_now_utc_ms();
}

int bf_proxy_upstream_upsert_frame(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                                   dm_in size_t uPayloadLen, dm_out int64 *pi64IdOut,
                                   dm_in bf_proxy_done_cb pfDone, dm_io void *pvUser)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcVendor = NULL;
  const char *pcName = NULL;
  const char *pcBaseUrl = NULL;
  const char *pcModelMap = NULL;
  int64 i64Pri = 100;
  int64 i64Weight = 100;
  int64 i64CbFails = 0;
  int64 i64CbCool = 0;
  int iJsonErr = DM_OK;
  int iRc = DM_OK;
  bf_proxy_upstream_slot_st *pstTarget = NULL;

  /* BF-ARCH-06: "proxy.upstream.upsert" MUST carry DM_FRAME_F_SENSITIVE (0x04) */
  if (0u == (u8FrameFlag & DM_FRAME_F_SENSITIVE))
  {
    if ((NULL != pu8Payload) && (uPayloadLen > 0u))
    {
      dm_crypto_zero(pu8Payload, uPayloadLen);
    }
    return BF_PROXY_E_SENSITIVE_REQUIRED;
  }
  if (DM_FALSE == g_stProxy.bInited)
  {
    if ((NULL != pu8Payload) && (uPayloadLen > 0u))
    {
      dm_crypto_zero(pu8Payload, uPayloadLen);
    }
    return DM_LINK_ERR_STATE;
  }
  if ((NULL == pu8Payload) || (0u == uPayloadLen))
  {
    return DM_INVALID;
  }

  pstDoc = dm_json_read_sensitive((const char *)pu8Payload, uPayloadLen, 16384u, &iJsonErr);
  dm_crypto_zero(pu8Payload, uPayloadLen);
  if (NULL == pstDoc)
  {
    return (DM_OK != iJsonErr) ? iJsonErr : DM_JSON_SYNTAX;
  }

  pstRoot = dm_json_doc_root(pstDoc);
  pcVendor = dm_json_str(pstRoot, "/vendor", NULL);
  pcName = dm_json_str(pstRoot, "/name", NULL);
  pcBaseUrl = dm_json_str(pstRoot, "/base_url", NULL);
  if ((NULL == pcVendor) || ('\0' == pcVendor[0]) || (NULL == pcName) || ('\0' == pcName[0]) ||
      (NULL == pcBaseUrl) || ('\0' == pcBaseUrl[0]))
  {
    dm_json_doc_free(pstDoc);
    return DM_INVALID;
  }

  /* Loopback self-loop (-211002), Forbidden host (-211004) & LAN self-signed guardrail (P7-Q2A) */
  iRc =
      proxy__validate_upsert_url(pcBaseUrl, dm_json_bool(pstRoot, "/allow_self_signed", DM_FALSE));
  if (DM_OK != iRc)
  {
    dm_json_doc_free(pstDoc);
    return iRc;
  }

  i64Pri = dm_json_int(pstRoot, "/priority", 100);
  i64Weight = dm_json_int(pstRoot, "/weight", 100);
  i64CbFails = dm_json_int(pstRoot, "/cb_fails", (int64)g_stProxy.stCfg.u32DefaultCbFails);
  i64CbCool =
      dm_json_int(pstRoot, "/cb_cooldown_ms", (int64)g_stProxy.stCfg.u32DefaultCbCooldownMs);
  if ((i64Pri < 1) || (i64Pri > 1000) || (i64Weight < 1) || (i64Weight > 1000) ||
      (i64CbFails < 1) || (i64CbFails > 20) || (i64CbCool < 1000) || (i64CbCool > 600000))
  {
    dm_json_doc_free(pstDoc);
    return DM_RANGE;
  }

  pcModelMap = dm_json_str(pstRoot, "/model_map_json", "{}");
  if ((NULL != pcModelMap) && ('\0' != pcModelMap[0]))
  {
    dm_json_doc_t *pstMapCheck = dm_json_read(pcModelMap, strlen(pcModelMap), 4096u, NULL);
    if (NULL == pstMapCheck)
    {
      dm_json_doc_free(pstDoc);
      return DM_JSON_SYNTAX;
    }
    dm_json_doc_free(pstMapCheck);
  }

  pstTarget = proxy__find_or_alloc_slot(pcVendor, pcName);
  if (NULL == pstTarget)
  {
    dm_json_doc_free(pstDoc);
    return DM_OVERFLOW;
  }
  proxy__upsert_populate_slot(pstTarget, pstRoot, pcVendor, pcName, pcBaseUrl, pcModelMap, i64Pri,
                              i64Weight, i64CbFails, i64CbCool);
  if (NULL != pi64IdOut)
  {
    *pi64IdOut = pstTarget->stPub.i64ID;
  }
  dm_json_doc_free(pstDoc);
  return bf__proxy_store_upsert_upstream_async(&pstTarget->stPub, pfDone, pvUser);
}

int bf_proxy_upstream_delete(dm_in int64 i64UpstreamID, dm_in bf_proxy_done_cb pfDone,
                             dm_io void *pvUser)
{
  uint32 i = 0u;

  if (DM_FALSE == g_stProxy.bInited)
  {
    return DM_LINK_ERR_STATE;
  }
  for (i = 0u; i < BF_PROXY_UPSTREAM_MAX; i++)
  {
    if ((DM_TRUE == g_stProxy.astUpstreams[i].bUsed) &&
        (g_stProxy.astUpstreams[i].stPub.i64ID == i64UpstreamID))
    {
      if ('\0' != g_stProxy.astUpstreams[i].stPub.acSecretRef[0])
      {
        (void)gate_vault_delete(g_stProxy.astUpstreams[i].stPub.acSecretRef);
      }
      dm_crypto_zero(g_stProxy.astUpstreams[i].acSecretPlain,
                     sizeof(g_stProxy.astUpstreams[i].acSecretPlain));
      memset(&g_stProxy.astUpstreams[i], 0, sizeof(g_stProxy.astUpstreams[i]));
      return bf__proxy_store_delete_upstream_async(i64UpstreamID, pfDone, pvUser);
    }
  }
  return DM_NOT_FOUND;
}

int bf_proxy_health_reset(dm_in int64 i64UpstreamID)
{
  uint32 i = 0u;
  bool_t bFound = DM_FALSE;

  if (DM_FALSE == g_stProxy.bInited)
  {
    return DM_LINK_ERR_STATE;
  }
  for (i = 0u; i < BF_PROXY_UPSTREAM_MAX; i++)
  {
    bf_proxy_upstream_slot_st *pstS = &g_stProxy.astUpstreams[i];
    if (DM_FALSE == pstS->bUsed)
    {
      continue;
    }
    if ((0 != i64UpstreamID) && (pstS->stPub.i64ID != i64UpstreamID))
    {
      continue;
    }
    bFound = DM_TRUE;
    {
      bf_proxy_cb_state_et eOld = pstS->stPub.eCbState;
      pstS->stPub.eCbState = BF_PROXY_CB_CLOSED;
      pstS->stPub.u32ConsecFails = 0u;
      pstS->stPub.i64OpenUntilMs = 0;
      pstS->bHalfOpenInFlight = DM_FALSE;
      if (BF_PROXY_CB_CLOSED != eOld)
      {
        proxy__emit_circuit_ev(pstS, eOld, BF_PROXY_CB_CLOSED, DM_OK);
      }
    }
  }
  if ((0 != i64UpstreamID) && (DM_FALSE == bFound))
  {
    return DM_NOT_FOUND;
  }
  return DM_OK;
}

int bf_proxy_token_get(dm_out char *pcOut, dm_in size_t uCap)
{
  if ((DM_FALSE == g_stProxy.bInited) || (NULL == pcOut) || (uCap <= BF_PROXY_TOKEN_LEN))
  {
    return (DM_FALSE == g_stProxy.bInited) ? DM_LINK_ERR_STATE : DM_INVALID;
  }
  memcpy(pcOut, g_stProxy.acToken, BF_PROXY_TOKEN_LEN + 1u);
  return DM_OK;
}

uint16 bf_proxy_listen_port_get(void)
{
  return g_stProxy.u16BoundPort;
}

int bf_proxy_outbound_get(dm_out bf_proxy_outbound_cfg_st *pstOut)
{
  if ((DM_FALSE == g_stProxy.bInited) || (NULL == pstOut))
  {
    return (DM_FALSE == g_stProxy.bInited) ? DM_LINK_ERR_STATE : DM_INVALID;
  }
  *pstOut = g_stProxy.stOutbound;
  return DM_OK;
}

int bf_proxy_outbound_set(dm_in const bf_proxy_outbound_cfg_st *pstCfg,
                          dm_in bf_proxy_done_cb pfDone, dm_io void *pvUser)
{
  if ((DM_FALSE == g_stProxy.bInited) || (NULL == pstCfg))
  {
    return (DM_FALSE == g_stProxy.bInited) ? DM_LINK_ERR_STATE : DM_INVALID;
  }
  memset(&g_stProxy.stOutbound, 0, sizeof(g_stProxy.stOutbound));
  bf_str_copy(g_stProxy.stOutbound.acUrl, sizeof(g_stProxy.stOutbound.acUrl), pstCfg->acUrl);
  bf_str_copy(g_stProxy.stOutbound.acUser, sizeof(g_stProxy.stOutbound.acUser), pstCfg->acUser);
  bf_str_copy(g_stProxy.stOutbound.acSecretRefID, sizeof(g_stProxy.stOutbound.acSecretRefID),
              pstCfg->acSecretRefID);
  bf_str_copy(g_stProxy.stOutbound.acNoProxy, sizeof(g_stProxy.stOutbound.acNoProxy),
              pstCfg->acNoProxy);
  g_stProxy.stOutbound.bConfigured = ('\0' != g_stProxy.stOutbound.acUrl[0]) ? DM_TRUE : DM_FALSE;
  g_stProxy.stOutbound.bHasPassword =
      ((DM_TRUE == pstCfg->bHasPassword) || ('\0' != g_stProxy.stOutbound.acSecretRefID[0]))
          ? DM_TRUE
          : DM_FALSE;
  g_stProxy.stOutbound.i64UpdatedMs = bf_now_utc_ms();
  return bf__proxy_store_save_outbound_async(&g_stProxy.stOutbound, pfDone, pvUser);
}

int bf_proxy_outbound_build_url(dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcSep = NULL;
  char acPass[256];
  size_t uPassLen = 0u;
  int iN = 0;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return DM_INVALID;
  }
  pcOut[0] = '\0';
  if ((DM_FALSE == g_stProxy.bInited) || (DM_TRUE != g_stProxy.stOutbound.bConfigured) ||
      ('\0' == g_stProxy.stOutbound.acUrl[0]))
  {
    return DM_NOT_FOUND;
  }

  pcSep = strstr(g_stProxy.stOutbound.acUrl, "://");
  if ((NULL == pcSep) || (NULL != strchr(pcSep + 3, '@')) ||
      ('\0' == g_stProxy.stOutbound.acUser[0]))
  {
    bf_str_copy(pcOut, uCap, g_stProxy.stOutbound.acUrl);
    return DM_OK;
  }

  memset(acPass, 0, sizeof(acPass));
  if ('\0' != g_stProxy.stOutbound.acSecretRefID[0])
  {
    if (DM_OK != gate_vault_fetch_for_fill(g_stProxy.stOutbound.acSecretRefID, acPass,
                                           sizeof(acPass), &uPassLen))
    {
      acPass[0] = '\0';
      uPassLen = 0u;
    }
  }
  if (uPassLen > 0u)
  {
    size_t uSchemeLen = (size_t)(pcSep - g_stProxy.stOutbound.acUrl);
    iN = snprintf(pcOut, uCap, "%.*s://%s:%s@%s", (int)uSchemeLen, g_stProxy.stOutbound.acUrl,
                  g_stProxy.stOutbound.acUser, acPass, pcSep + 3);
  }
  else
  {
    size_t uSchemeLen = (size_t)(pcSep - g_stProxy.stOutbound.acUrl);
    iN = snprintf(pcOut, uCap, "%.*s://%s@%s", (int)uSchemeLen, g_stProxy.stOutbound.acUrl,
                  g_stProxy.stOutbound.acUser, pcSep + 3);
  }
  dm_crypto_zero(acPass, sizeof(acPass));
  if ((iN < 0) || ((size_t)iN >= uCap))
  {
    dm_crypto_zero(pcOut, uCap);
    pcOut[0] = '\0';
    return DM_OVERFLOW;
  }
  return DM_OK;
}

/* ==================== Unified RPC Dispatcher (6913..6918) ==================== */

static int proxy__rpc_status(dm_io bf_jbuf_st *pstOut)
{
  bf_proxy_status_st stStat;
  char acBuf[512];
  int iN = 0;
  int iRc = bf_proxy_status_get(&stStat);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iN = snprintf(acBuf, sizeof(acBuf),
                "{\"enabled\":%s,\"listening\":%s,\"listen_port\":%u,"
                "\"protocol_bridge_on\":%s,\"config_epoch\":%lld,\"upstream_count\":%u,"
                "\"open_circuit_count\":%u,\"total_requests\":%llu,\"total_failovers\":%llu,"
                "\"total_mid_stream_aborts\":%llu,\"last_err_code\":%d}",
                (DM_TRUE == stStat.bEnabled) ? "true" : "false",
                (DM_TRUE == stStat.bListening) ? "true" : "false", (unsigned)stStat.u16ListenPort,
                (DM_TRUE == stStat.bProtocolBridgeOn) ? "true" : "false",
                (long long)stStat.i64ConfigEpoch, (unsigned)stStat.u32UpstreamCount,
                (unsigned)stStat.u32OpenCircuitCount, (unsigned long long)stStat.u64TotalRequests,
                (unsigned long long)stStat.u64TotalFailovers,
                (unsigned long long)stStat.u64TotalMidStreamAborts, stStat.iLastErrCode);
  if ((iN > 0) && ((size_t)iN < sizeof(acBuf)))
  {
    return bf_jbuf_append_n(pstOut, acBuf, (size_t)iN);
  }
  return DM_OK;
}

static int proxy__rpc_config_set(dm_in const uint8 *pu8Payload, dm_in size_t uPayloadLen,
                                 dm_io bf_jbuf_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  bf_proxy_config_st stCfg = g_stProxy.stCfg;
  int iJsonErr = DM_OK;
  int iRc = DM_OK;

  if ((NULL == pu8Payload) || (0u == uPayloadLen))
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read((const char *)pu8Payload, uPayloadLen, 8192u, &iJsonErr);
  if (NULL == pstDoc)
  {
    return (DM_OK != iJsonErr) ? iJsonErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  stCfg.bEnabled = dm_json_bool(pstRoot, "/enabled", stCfg.bEnabled);
  stCfg.u16ListenPort = (uint16)dm_json_int(
      pstRoot, "/listen_port", dm_json_int(pstRoot, "/port", (int64)stCfg.u16ListenPort));
  stCfg.u32DefaultCbFails =
      (uint32)dm_json_int(pstRoot, "/default_cb_fails",
                          dm_json_int(pstRoot, "/cb_fails", (int64)stCfg.u32DefaultCbFails));
  stCfg.u32DefaultCbCooldownMs =
      (uint32)dm_json_int(pstRoot, "/default_cb_cooldown_ms", (int64)stCfg.u32DefaultCbCooldownMs);
  stCfg.bFailoverOn429 = dm_json_bool(pstRoot, "/failover_on_429", stCfg.bFailoverOn429);
  stCfg.bFailoverOn5xx = dm_json_bool(pstRoot, "/failover_on_5xx", stCfg.bFailoverOn5xx);
  stCfg.u32MaxFailoverHops =
      (uint32)dm_json_int(pstRoot, "/max_failover_hops", (int64)stCfg.u32MaxFailoverHops);
  stCfg.bProtocolBridgeOn = dm_json_bool(
      pstRoot, "/protocol_bridge_on", dm_json_bool(pstRoot, "/bridge_on", stCfg.bProtocolBridgeOn));
  dm_json_doc_free(pstDoc);

  iRc = bf_proxy_config_set(&stCfg, NULL, NULL);
  if (DM_OK == iRc)
  {
    char acBuf[160];
    int iN =
        snprintf(acBuf, sizeof(acBuf), "{\"ok\":true,\"listen_port\":%u,\"config_epoch\":%lld}",
                 (unsigned)((g_stProxy.u16BoundPort > 0u) ? g_stProxy.u16BoundPort
                                                          : g_stProxy.stCfg.u16ListenPort),
                 (long long)g_stProxy.stCfg.i64ConfigEpoch);
    if ((iN > 0) && ((size_t)iN < sizeof(acBuf)))
    {
      iRc = bf_jbuf_append_n(pstOut, acBuf, (size_t)iN);
    }
  }
  return iRc;
}

static int proxy__rpc_upstream_list(dm_io bf_jbuf_st *pstOut)
{
  bf_proxy_upstream_st *pastList = (bf_proxy_upstream_st *)dm_calloc_tag(
      BF_PROXY_UPSTREAM_MAX, sizeof(*pastList), DM_MEM_TAG_SCENARIO);
  uint32 u32Count = 0u;
  uint32 i = 0u;
  int iRc = DM_OK;

  if (NULL == pastList)
  {
    return DM_ALLOC;
  }
  iRc = bf_proxy_upstream_list(pastList, BF_PROXY_UPSTREAM_MAX, &u32Count);
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(pstOut, "{\"items\":[");
    for (i = 0u; (DM_OK == iRc) && (i < u32Count); i++)
    {
      if (i > 0u)
      {
        iRc = bf_jbuf_append_c(pstOut, ',');
      }
      if (DM_OK == iRc)
      {
        iRc = bf__proxy_append_upstream_json(pstOut, &pastList[i]);
      }
    }
    if (DM_OK == iRc)
    {
      iRc = bf_jbuf_append_s(pstOut, "]}");
    }
  }
  dm_free_tag(pastList);
  return iRc;
}

static int proxy__rpc_upstream_delete(dm_in const uint8 *pu8Payload, dm_in size_t uPayloadLen,
                                      dm_io bf_jbuf_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  int64 i64ID = 0;
  int iRc = DM_OK;

  if ((NULL == pu8Payload) || (0u == uPayloadLen))
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read((const char *)pu8Payload, uPayloadLen, 4096u, NULL);
  if (NULL == pstDoc)
  {
    return DM_JSON_SYNTAX;
  }
  i64ID = dm_json_int(dm_json_doc_root(pstDoc), "/id", 0);
  dm_json_doc_free(pstDoc);
  iRc = bf_proxy_upstream_delete(i64ID, NULL, NULL);
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(pstOut, "{\"ok\":true}");
  }
  return iRc;
}

static int proxy__rpc_health_reset(dm_in const uint8 *pu8Payload, dm_in size_t uPayloadLen,
                                   dm_io bf_jbuf_st *pstOut)
{
  int64 i64ID = 0;
  int iRc = DM_OK;

  if ((NULL != pu8Payload) && (uPayloadLen > 0u))
  {
    dm_json_doc_t *pstDoc = dm_json_read((const char *)pu8Payload, uPayloadLen, 4096u, NULL);
    if (NULL != pstDoc)
    {
      i64ID = dm_json_int(dm_json_doc_root(pstDoc), "/id", 0);
      dm_json_doc_free(pstDoc);
    }
  }
  iRc = bf_proxy_health_reset(i64ID);
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(pstOut, "{\"ok\":true}");
  }
  return iRc;
}

int bf_proxy_rpc_dispatch(dm_in uint32 u32LinkID, dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                          dm_in size_t uPayloadLen, dm_out char **ppcRespOut,
                          dm_out size_t *puRespLenOut)
{
  bf_jbuf_st stOut;
  int iRc = DM_OK;

  if ((NULL == ppcRespOut) || (NULL == puRespLenOut))
  {
    return DM_INVALID;
  }
  *ppcRespOut = NULL;
  *puRespLenOut = 0u;
  (void)bf_jbuf_init(&stOut, 0u, DM_MEM_TAG_SCENARIO);

  switch (u32LinkID)
  {
  case BF_RPC_PROXY_STATUS:
    iRc = proxy__rpc_status(&stOut);
    break;
  case BF_RPC_PROXY_CONFIG_SET:
    iRc = proxy__rpc_config_set(pu8Payload, uPayloadLen, &stOut);
    break;
  case BF_RPC_PROXY_UPSTREAM_LIST:
    iRc = proxy__rpc_upstream_list(&stOut);
    break;
  case BF_RPC_PROXY_UPSTREAM_UPSERT:
  {
    int64 i64ID = 0;
    /* Explicit BF-ARCH-06 sensitive check at RPC dispatcher boundary */
    if (0u == (u8FrameFlag & DM_FRAME_F_SENSITIVE))
    {
      if ((NULL != pu8Payload) && (uPayloadLen > 0u))
      {
        dm_crypto_zero(pu8Payload, uPayloadLen);
      }
      return BF_PROXY_E_SENSITIVE_REQUIRED;
    }
    {
      /* Pre-validate JSON via dm_json_read_sensitive before handing to upsert */
      dm_json_doc_t *pstCheck =
          dm_json_read_sensitive((const char *)pu8Payload, uPayloadLen, 16384u, NULL);
      if (NULL == pstCheck)
      {
        if ((NULL != pu8Payload) && (uPayloadLen > 0u))
        {
          dm_crypto_zero(pu8Payload, uPayloadLen);
        }
        return DM_JSON_SYNTAX;
      }
      dm_json_doc_free(pstCheck);
    }
    iRc = bf_proxy_upstream_upsert_frame(u8FrameFlag, pu8Payload, uPayloadLen, &i64ID, NULL, NULL);
    if (DM_OK == iRc)
    {
      char acBuf[64];
      int iN = snprintf(acBuf, sizeof(acBuf), "{\"ok\":true,\"id\":%lld}", (long long)i64ID);
      if ((iN > 0) && ((size_t)iN < sizeof(acBuf)))
      {
        iRc = bf_jbuf_append_n(&stOut, acBuf, (size_t)iN);
      }
    }
    break;
  }
  case BF_RPC_PROXY_UPSTREAM_DELETE:
    iRc = proxy__rpc_upstream_delete(pu8Payload, uPayloadLen, &stOut);
    break;
  case BF_RPC_PROXY_HEALTH_RESET:
    iRc = proxy__rpc_health_reset(pu8Payload, uPayloadLen, &stOut);
    break;
  default:
    return DM_LINK_ERR_NOT_FOUND;
  }

  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stOut);
    return iRc;
  }
  *ppcRespOut = stOut.pcBuf;
  *puRespLenOut = stOut.uLen;
  return DM_OK;
}
