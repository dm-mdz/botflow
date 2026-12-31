/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_core.c
 * @brief   L4 Local RPC 敏感帧（全 10 项 SENSITIVE RPC）与核心服务分发器：
 *          覆盖 dm.* / proc.* / sec.* / acct.* / catalog.* / mcp.* / agent.* / proxy.*。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.core"

#include "bf_rpc_priv.h"
#include "bf_rpc_proxy_catalog.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_global_rules.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_wire_gen.h"
#include "svc/usage/bf_svc_catalog.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static bool_t bf__env_get_str(dm_in const char *pcName, dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uSz = uCap;
  if ((NULL == pcName) || (NULL == pcOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  if ((0 == dm_os_getenv(pcName, pcOut, &uSz)) && ('\0' != pcOut[0]))
  {
    return DM_TRUE;
  }
  pcOut[0] = '\0';
  return DM_FALSE;
}

static void bf__env_redact_proxy(dm_in const char *pcVal, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcSep = NULL;
  const char *pcAt = NULL;
  if ((NULL == pcVal) || ('\0' == pcVal[0]))
  {
    bf_str_copy(pcOut, uCap, "");
    return;
  }
  pcSep = strstr(pcVal, "://");
  pcAt = (NULL != pcSep) ? strchr(pcSep + 3, '@') : strchr(pcVal, '@');
  if (NULL == pcAt)
  {
    bf_str_copy(pcOut, uCap, pcVal);
    return;
  }
  if (NULL != pcSep)
  {
    size_t uPre = (size_t)((pcSep + 3) - pcVal);
    size_t uTail = strlen(pcAt);
    if ((uPre + 3u + uTail + 1u) <= uCap)
    {
      memcpy(pcOut, pcVal, uPre);
      memcpy(pcOut + uPre, "***", 3u);
      memcpy(pcOut + uPre + 3u, pcAt, uTail);
      pcOut[uPre + 3u + uTail] = '\0';
      return;
    }
  }
  bf_str_copy(pcOut, uCap, "***");
}

static bool_t bf__str_contains_ci(dm_in const char *pcHay, dm_in const char *pcNeedle)
{
  size_t uNLen = 0u;
  size_t uI = 0u;
  if ((NULL == pcHay) || (NULL == pcNeedle) || ('\0' == pcNeedle[0]))
  {
    return DM_FALSE;
  }
  uNLen = strlen(pcNeedle);
  for (uI = 0u; '\0' != pcHay[uI]; uI++)
  {
    size_t uJ = 0u;
    while ((uJ < uNLen) && ('\0' != pcHay[uI + uJ]) &&
           (tolower((unsigned char)pcHay[uI + uJ]) == tolower((unsigned char)pcNeedle[uJ])))
    {
      uJ++;
    }
    if (uJ == uNLen)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf__env_add_conflict(dm_io bf_jbuf_st *pstB, dm_io uint32 *pu32Cnt,
                                 dm_in const char *pcCode, dm_in const char *pcVars,
                                 dm_in const char *pcMsg)
{
  if (*pu32Cnt > 0u)
  {
    bf__jbuf_append_n(pstB, ",", 1u);
  }
  bf__jbuf_append(pstB, "{");
  bf__jbuf_kv_str(pstB, DM_FALSE, "code", pcCode);
  bf__jbuf_kv_str(pstB, DM_TRUE, "vars", pcVars);
  bf__jbuf_kv_str(pstB, DM_TRUE, "message", pcMsg);
  bf__jbuf_append(pstB, "}");
  (*pu32Cnt)++;
}

int bf__rpc_handle_acct_env_check(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  static const struct
  {
    const char *pcName;
    bool_t bSecret;
  } s_astVars[12] = {
      {"HTTP_PROXY", DM_FALSE},    {"http_proxy", DM_FALSE},    {"HTTPS_PROXY", DM_FALSE},
      {"https_proxy", DM_FALSE},   {"ALL_PROXY", DM_FALSE},     {"all_proxy", DM_FALSE},
      {"NO_PROXY", DM_FALSE},      {"no_proxy", DM_FALSE},      {"ANTHROPIC_API_KEY", DM_TRUE},
      {"OPENAI_API_KEY", DM_TRUE}, {"GEMINI_API_KEY", DM_TRUE}, {"CLAUDECODE", DM_FALSE}};
  char aacVals[12][256];
  bool_t abSet[12];
  bool_t bProxyDetected = DM_FALSE;
  uint32 u32I = 0u;
  uint32 u32ConfCnt = 0u;
  bf_jbuf_st stB;

  memset(aacVals, 0, sizeof(aacVals));
  memset(abSet, 0, sizeof(abSet));
  for (u32I = 0u; u32I < 12u; u32I++)
  {
    abSet[u32I] = bf__env_get_str(s_astVars[u32I].pcName, aacVals[u32I], sizeof(aacVals[u32I]));
    if ((u32I < 6u) && (DM_TRUE == abSet[u32I]))
    {
      bProxyDetected = DM_TRUE;
    }
  }

  bf__jbuf_init(&stB, 1024u);
  bf__jbuf_append(&stB, "{\"conflicts\":[");
  if ((DM_TRUE == abSet[0]) && (DM_TRUE == abSet[1]) && (0 != strcmp(aacVals[0], aacVals[1])))
  {
    bf__env_add_conflict(&stB, &u32ConfCnt, "proxy_case_mismatch", "HTTP_PROXY,http_proxy",
                         "HTTP_PROXY and http_proxy have different values");
  }
  if ((DM_TRUE == abSet[2]) && (DM_TRUE == abSet[3]) && (0 != strcmp(aacVals[2], aacVals[3])))
  {
    bf__env_add_conflict(&stB, &u32ConfCnt, "proxy_case_mismatch", "HTTPS_PROXY,https_proxy",
                         "HTTPS_PROXY and https_proxy have different values");
  }
  if ((DM_TRUE == abSet[4]) && (DM_TRUE == abSet[5]) && (0 != strcmp(aacVals[4], aacVals[5])))
  {
    bf__env_add_conflict(&stB, &u32ConfCnt, "proxy_case_mismatch", "ALL_PROXY,all_proxy",
                         "ALL_PROXY and all_proxy have different values");
  }
  {
    const char *pcAll =
        (DM_TRUE == abSet[4]) ? aacVals[4] : ((DM_TRUE == abSet[5]) ? aacVals[5] : NULL);
    const char *pcHttps =
        (DM_TRUE == abSet[2]) ? aacVals[2] : ((DM_TRUE == abSet[3]) ? aacVals[3] : NULL);
    if ((NULL != pcAll) && (NULL != pcHttps) && (0 != strcmp(pcAll, pcHttps)))
    {
      bf__env_add_conflict(&stB, &u32ConfCnt, "all_proxy_conflict", "ALL_PROXY,HTTPS_PROXY",
                           "ALL_PROXY differs from HTTPS_PROXY");
    }
  }
  if (DM_TRUE == bProxyDetected)
  {
    bool_t bHasLoopback = DM_FALSE;
    if ((DM_TRUE == abSet[6]) && ((DM_TRUE == bf__str_contains_ci(aacVals[6], "127.0.0.1")) ||
                                  (DM_TRUE == bf__str_contains_ci(aacVals[6], "localhost"))))
    {
      bHasLoopback = DM_TRUE;
    }
    if ((DM_TRUE == abSet[7]) && ((DM_TRUE == bf__str_contains_ci(aacVals[7], "127.0.0.1")) ||
                                  (DM_TRUE == bf__str_contains_ci(aacVals[7], "localhost"))))
    {
      bHasLoopback = DM_TRUE;
    }
    if (DM_FALSE == bHasLoopback)
    {
      bf__env_add_conflict(&stB, &u32ConfCnt, "loopback_not_bypassed", "NO_PROXY",
                           "Proxy is configured but NO_PROXY does not bypass 127.0.0.1/localhost");
    }
  }
  if (DM_TRUE == abSet[11])
  {
    bf__env_add_conflict(&stB, &u32ConfCnt, "nested_claudecode_env", "CLAUDECODE",
                         "Nested CLAUDECODE environment variable detected");
  }

  bf__jbuf_append(&stB, "],\"checked\":[");
  for (u32I = 0u; u32I < 12u; u32I++)
  {
    char acSummary[256];
    memset(acSummary, 0, sizeof(acSummary));
    if (DM_TRUE == abSet[u32I])
    {
      if (DM_TRUE == s_astVars[u32I].bSecret)
      {
        bf_str_copy(acSummary, sizeof(acSummary), "<redacted>");
      }
      else if (u32I < 6u)
      {
        bf__env_redact_proxy(aacVals[u32I], acSummary, sizeof(acSummary));
      }
      else
      {
        bf_str_copy(acSummary, sizeof(acSummary), aacVals[u32I]);
      }
    }
    if (u32I > 0u)
    {
      bf__jbuf_append_n(&stB, ",", 1u);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "name", s_astVars[u32I].pcName);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "set", abSet[u32I]);
    bf__jbuf_kv_str(&stB, DM_TRUE, "summary", acSummary);
    bf__jbuf_append(&stB, "}");
  }
  bf__jbuf_append(&stB, "]");
  bf__jbuf_kv_bool(&stB, DM_TRUE, "proxy_detected", bProxyDetected);
  bf__jbuf_append(&stB, "}");

  /* 立即擦零临时环境变量缓冲，避免密钥残留在栈上 */
  dm_crypto_zero(aacVals, sizeof(aacVals));
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

/* ========================================================================== */
/* 非敏感核心服务分发（dm / proc / sec / acct / catalog / mcp / agent / proxy）*/
/* ========================================================================== */

static int bf__rpc_emit_dm_ping(dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  bf_cluster_status_st stSt;
  bf_cluster_node_st stNode;
  char acPubHex[65];

  bf__jbuf_init(&stB, 384u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "pong", DM_TRUE);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "ts_ms", bf_now_utc_ms());
  bf__jbuf_kv_i64(&stB, DM_TRUE, "rtt_ms", 0);

  /* BF-391 + D3 红线：附带非敏感公开节点发现字段，严禁未鉴权返回明文账号名/密钥/口令/token */
  memset(&stSt, 0, sizeof(stSt));
  if (DM_OK == bf_cluster_status_get(&stSt))
  {
    const char *pcName = stSt.acLocalDeviceID;
    if ('\0' != stSt.acLocalDeviceID[0])
    {
      bf__jbuf_kv_str(&stB, DM_TRUE, "device_id", stSt.acLocalDeviceID);
      memset(&stNode, 0, sizeof(stNode));
      if (DM_OK == bf_cluster_node_get(stSt.acLocalDeviceID, &stNode))
      {
        if ('\0' != stNode.acName[0])
        {
          pcName = stNode.acName;
        }
        if (stNode.u32RoleTier > 0u)
        {
          bf__jbuf_kv_u64(&stB, DM_TRUE, "role_tier", (uint64)stNode.u32RoleTier);
        }
      }
      if ('\0' != pcName[0])
      {
        bf__jbuf_kv_str(&stB, DM_TRUE, "device_name", pcName);
      }
    }
    bf__jbuf_kv_str(&stB, DM_TRUE, "role",
                    (BF_CROLE_PRIMARY == stSt.eRole) ? "primary" : "follower");
    if ('\0' != stSt.acPrimaryDeviceID[0])
    {
      bf__jbuf_kv_str(&stB, DM_TRUE, "primary_device_id", stSt.acPrimaryDeviceID);
    }
    if (stSt.u64ClusterEpoch > 0u)
    {
      bf__jbuf_kv_u64(&stB, DM_TRUE, "cluster_epoch", stSt.u64ClusterEpoch);
    }
  }
  else if ('\0' != g_stLocalRpc.acLocalDeviceID[0])
  {
    bf__jbuf_kv_str(&stB, DM_TRUE, "device_id", g_stLocalRpc.acLocalDeviceID);
  }

  memset(acPubHex, 0, sizeof(acPubHex));
  if ((DM_OK == bf_cluster_get_local_ed25519_pub_hex(acPubHex, sizeof(acPubHex))) &&
      ('\0' != acPubHex[0]))
  {
    bf__jbuf_kv_str(&stB, DM_TRUE, "spki_fingerprint", acPubHex);
  }

  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

static int bf__rpc_handle_dm(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                             dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  if (BF_RPC_DM_PING == u32LinkID)
  {
    return bf__rpc_emit_dm_ping(pfDone, pvUser);
  }
  if (BF_RPC_DM_STAT == u32LinkID)
  {
    dm_link_stats_st stLS;
    dm_db_stats_st stDS;
    memset(&stLS, 0, sizeof(stLS));
    memset(&stDS, 0, sizeof(stDS));
    dm_link_stats_get(&stLS);
    dm_db_stats_get(&stDS);
    bf__jbuf_init(&stB, 320u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_u64(&stB, DM_FALSE, "mem_leaked_bytes", (uint64)dm_mem_leaked_bytes());
    bf__jbuf_kv_u64(&stB, DM_TRUE, "conns_cur", stLS.u64ConnsCur);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "rx_frames", stLS.u64RxFrames);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "tx_frames", stLS.u64TxFrames);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "db_jobs_submitted", stDS.u64JobsSubmitted);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "db_jobs_completed", stDS.u64JobsCompleted);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "ws_push_send_fail", g_stLocalRpc.u64WsPushSendFail);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "ws_abnormal_close", g_stLocalRpc.u64WsAbnormalClose);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "ws_keepalive_drops", g_stLocalRpc.u64WsKeepaliveDrops);
    bf__jbuf_kv_str(&stB, DM_TRUE, "boot_id", g_stLocalRpc.acBootID);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_DM_IFACE_LIST == u32LinkID)
  {
    uint32 u32Cnt = bf_api_local_rpc_count();
    uint32 u32I = 0u;
    bf__jbuf_init(&stB, 4096u);
    bf__jbuf_append(&stB, "{\"count\":");
    bf__jbuf_append_u64(&stB, (uint64)u32Cnt);
    bf__jbuf_append(&stB, ",\"ifaces\":[");
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      const bf_rpc_meta_st *pstM = bf_api_local_rpc_at(u32I);
      if (u32I > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_u64(&stB, DM_FALSE, "id", (uint64)pstM->u32LinkID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "name", pstM->pcName);
      bf__jbuf_kv_u64(&stB, DM_TRUE, "roles", (uint64)pstM->u32RolesMask);
      bf__jbuf_kv_u64(&stB, DM_TRUE, "flags", (uint64)pstM->u32IfaceFlags);
      bf__jbuf_append(&stB, "}");
    }
    bf__jbuf_append(&stB, "]}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_DM_LOG_RECENT == u32LinkID)
  {
    return bf__rpc_handle_dm_log_recent(pstRoot, pfDone, pvUser);
  }
  if (BF_RPC_DM_LOG_LEVEL == u32LinkID)
  {
    const char *pcLvl = dm_json_str(pstRoot, "/level", "");
    dm_log_level_et eLvl = DM_LOG_LEVEL_INFO;
    if (0 == strcmp(pcLvl, "debug"))
    {
      eLvl = DM_LOG_LEVEL_DEBUG;
    }
    else if (0 == strcmp(pcLvl, "info"))
    {
      eLvl = DM_LOG_LEVEL_INFO;
    }
    else if (0 == strcmp(pcLvl, "warn"))
    {
      eLvl = DM_LOG_LEVEL_WARN;
    }
    else if (0 == strcmp(pcLvl, "error"))
    {
      eLvl = DM_LOG_LEVEL_ERROR;
    }
    else if (0 == strcmp(pcLvl, "none"))
    {
      eLvl = DM_LOG_LEVEL_NONE;
    }
    else
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid log level");
      return DM_INVALID;
    }
    dm_log_set_level(eLvl);
    bf__rpc_emit_ok(pfDone, pvUser);
    return DM_OK;
  }
  if (BF_RPC_DM_SHUTDOWN == u32LinkID)
  {
    bf__rpc_emit_ok(pfDone, pvUser);
    if (NULL != g_stLocalRpc.stOpt.pfOnShutdown)
    {
      g_stLocalRpc.stOpt.pfOnShutdown(g_stLocalRpc.stOpt.pvShutdownUser);
    }
    return DM_OK;
  }
  bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, NULL);
  return DM_LINK_ERR_NOT_FOUND;
}

static int bf__rpc_h_sec_interaction_request(dm_in const dm_json_val_t *pstRoot,
                                             dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcKind = dm_json_str(pstRoot, "/kind", "");
  const char *pcDeviceID = dm_json_str(pstRoot, "/device_id", "");
  const char *pcTarget = dm_json_str(pstRoot, "/target", "");
  const char *pcMode = dm_json_str(pstRoot, "/display_mode", "");
  const char *pcTitle = dm_json_str(pstRoot, "/title", "");
  const char *pcReason = dm_json_str(pstRoot, "/reason", "");
  const char *pcPayload = dm_json_str(pstRoot, "/payload_json", "");
  const char *pcScope = dm_json_str(pstRoot, "/scope", "");
  int64 i64Proj = dm_json_int(pstRoot, "/proj_id", 0);
  int64 i64Conv = dm_json_int(pstRoot, "/conv_id", 0);
  int64 i64Bot = dm_json_int(pstRoot, "/bot_id", 0);
  int64 i64Turn = dm_json_int(pstRoot, "/turn_id", 0);
  bool_t bNeedTicket = DM_FALSE;
  bf_sec_ticket_out_st stTicket;
  bf_sec_todo_req_st stTodo;
  char acTodoID[65];
  bf_jbuf_st stOpt;
  bf_jbuf_st stResp;
  int iRc = DM_OK;

  if ('\0' == pcKind[0])
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "kind required");
    return DM_INVALID;
  }
  if ('\0' == pcMode[0])
  {
    pcMode = (0 == strcmp(pcKind, "secure_input")) ? "modal" : "inline_card";
  }
  else if ((0 != strcmp(pcMode, "inline_card")) && (0 != strcmp(pcMode, "modal")))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "display_mode must be inline_card or modal");
    return DM_INVALID;
  }
  if ('\0' == pcTarget[0])
  {
    pcTarget = pcDeviceID;
  }
  if ('\0' == pcScope[0])
  {
    pcScope = ('\0' != pcTarget[0]) ? pcTarget : pcKind;
  }

  memset(&stTicket, 0, sizeof(stTicket));
  if (0 == strcmp(pcKind, "secure_input"))
  {
    iRc = gate_ticket_issue(i64Proj, i64Bot, pcScope, bf_now_utc_ms(), &stTicket);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bNeedTicket = DM_TRUE;
  }

  bf__jbuf_init(&stOpt, 384u);
  bf__jbuf_append(&stOpt, "{");
  bf__jbuf_kv_str(&stOpt, DM_FALSE, "display_mode", pcMode);
  if ('\0' != pcDeviceID[0])
  {
    bf__jbuf_kv_str(&stOpt, DM_TRUE, "device_id", pcDeviceID);
  }
  if ('\0' != pcTarget[0])
  {
    bf__jbuf_kv_str(&stOpt, DM_TRUE, "target", pcTarget);
  }
  if ('\0' != pcReason[0])
  {
    bf__jbuf_kv_str(&stOpt, DM_TRUE, "reason", pcReason);
  }
  if ('\0' != pcPayload[0])
  {
    bf__jbuf_kv_str(&stOpt, DM_TRUE, "payload_json", pcPayload);
  }
  if (DM_TRUE == bNeedTicket)
  {
    bf__jbuf_kv_str(&stOpt, DM_TRUE, "ticket_id", stTicket.acTicketID);
    bf__jbuf_kv_str(&stOpt, DM_TRUE, "target_pub_hex", stTicket.acTargetPubHex);
    bf__jbuf_kv_i64(&stOpt, DM_TRUE, "expires_ms", stTicket.i64ExpireMs);
  }
  bf__jbuf_append(&stOpt, "}");

  memset(&stTodo, 0, sizeof(stTodo));
  acTodoID[0] = '\0';
  stTodo.pcKindStr = pcKind;
  stTodo.i64ProjID = i64Proj;
  stTodo.i64ConvID = i64Conv;
  stTodo.i64BotID = i64Bot;
  stTodo.i64TurnID = i64Turn;
  stTodo.pcTitle = ('\0' != pcTitle[0]) ? pcTitle : (('\0' != pcReason[0]) ? pcReason : pcKind);
  stTodo.pcScopePattern = pcScope;
  stTodo.pcOptionsJson = (NULL != stOpt.pcBuf) ? stOpt.pcBuf : "{}";
  stTodo.pcOriginDeviceID = ('\0' != pcDeviceID[0]) ? pcDeviceID : NULL;
  iRc = gate_todo_open(&stTodo, acTodoID, sizeof(acTodoID));
  bf__jbuf_fini(&stOpt);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  if (i64Bot > 0)
  {
    bf__rpc_presence_enter_wait(i64Bot, i64Conv, i64Turn, pcKind, acTodoID);
  }

  bf__jbuf_init(&stResp, 384u);
  bf__jbuf_append(&stResp, "{");
  bf__jbuf_kv_bool(&stResp, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stResp, DM_TRUE, "todo_id", acTodoID);
  bf__jbuf_kv_str(&stResp, DM_TRUE, "kind", pcKind);
  bf__jbuf_kv_str(&stResp, DM_TRUE, "display_mode", pcMode);
  bf__jbuf_kv_str(&stResp, DM_TRUE, "device_id", pcDeviceID);
  bf__jbuf_kv_str(&stResp, DM_TRUE, "target", pcTarget);
  bf__jbuf_kv_str(&stResp, DM_TRUE, "status", "pending");
  if (DM_TRUE == bNeedTicket)
  {
    bf__jbuf_kv_str(&stResp, DM_TRUE, "ticket_id", stTicket.acTicketID);
    bf__jbuf_kv_str(&stResp, DM_TRUE, "target_x25519_pub_hex", stTicket.acTargetPubHex);
    bf__jbuf_kv_i64(&stResp, DM_TRUE, "expires_ms", stTicket.i64ExpireMs);
  }
  bf__jbuf_append(&stResp, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stResp);
  return DM_OK;
}

typedef struct bf_rpc_rules_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  bool_t bIsSet;
} bf_rpc_rules_ctx_st;

typedef struct bf_rpc_mounts_cap
{
  char *pcJson;
  size_t uLen;
  int iRc;
} bf_rpc_mounts_cap_st;

static void bf__rpc_on_mounts_tel_done(dm_in int iRc, dm_in const char *pcRespJson,
                                       dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf_rpc_mounts_cap_st *pstCap = (bf_rpc_mounts_cap_st *)pvUser;

  if (NULL == pstCap)
  {
    return;
  }
  pstCap->iRc = iRc;
  if ((DM_OK == iRc) && (NULL != pcRespJson) && (uRespLen > 0u))
  {
    pstCap->pcJson = (char *)dm_malloc_tag(uRespLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pstCap->pcJson)
    {
      memcpy(pstCap->pcJson, pcRespJson, uRespLen);
      pstCap->pcJson[uRespLen] = '\0';
      pstCap->uLen = uRespLen;
    }
  }
}

static void bf__rpc_append_rules_mounts(dm_io bf_jbuf_st *pstB)
{
  bf_chat_rules_mount_stat_st astMounts[BF_GLOBAL_RULES_MOUNT_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  /* BF-878 Option A: 若已挂载 ACP 分发器则优先拉取含宿主盘态遥测的 mounts JSON（0 宿主路径） */
  if (NULL != g_stLocalRpc.stOpt.pfAcpDispatch)
  {
    bf_rpc_mounts_cap_st stCap;
    memset(&stCap, 0, sizeof(stCap));
    stCap.iRc = DM_FAILD;
    (void)g_stLocalRpc.stOpt.pfAcpDispatch(DM_ROLE_DIAG, 0u, BF_RPC_AGENT_RULES_GET, "{}", 2u,
                                           bf__rpc_on_mounts_tel_done, &stCap,
                                           g_stLocalRpc.stOpt.pvAcpUser);
    if ((DM_OK == stCap.iRc) && (NULL != stCap.pcJson) && (stCap.uLen > 0u) &&
        ('[' == stCap.pcJson[0]))
    {
      bf__jbuf_append(pstB, ",\"mounts\":");
      bf__jbuf_append_n(pstB, stCap.pcJson, stCap.uLen);
      dm_free_tag(stCap.pcJson);
      return;
    }
    if (NULL != stCap.pcJson)
    {
      dm_free_tag(stCap.pcJson);
    }
  }

  u32Cnt = bf_chat_global_rules_get_mount_status(astMounts, BF_GLOBAL_RULES_MOUNT_MAX);
  bf__jbuf_append(pstB, ",\"mounts\":[");
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(pstB, ",", 1u);
    }
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_str(pstB, DM_FALSE, "vendor", astMounts[u32I].acVendor);
    bf__jbuf_kv_str(pstB, DM_TRUE, "status", astMounts[u32I].acStatus);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "rev", astMounts[u32I].i64Rev);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "]");
}

static void bf__rpc_on_rules_done(dm_in int iRc, dm_in const bf_chat_global_rules_st *pstRules,
                                  dm_io void *pvUser)
{
  bf_rpc_rules_ctx_st *pstC = (bf_rpc_rules_ctx_st *)pvUser;
  bf_jbuf_st stB;

  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    if ((BF_CHAT_E_RULES_CONFLICT == iRc) && (NULL != pstRules))
    {
      char acMsg[96];
      (void)snprintf(acMsg, sizeof(acMsg), "rules revision conflict (rev=%lld)",
                     (long long)pstRules->i64Rev);
      bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, acMsg);
    }
    else
    {
      bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    }
    dm_free_tag(pstC);
    return;
  }
  bf__jbuf_init(&stB, (DM_TRUE == pstC->bIsSet) ? 512u : 4096u);
  bf__jbuf_append(&stB, "{");
  if (DM_FALSE == pstC->bIsSet)
  {
    bf__jbuf_kv_str(&stB, DM_FALSE, "content",
                    ((NULL != pstRules) && (NULL != pstRules->pcContent)) ? pstRules->pcContent
                                                                          : "");
    bf__jbuf_kv_i64(&stB, DM_TRUE, "rev", (NULL != pstRules) ? pstRules->i64Rev : 0);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", (NULL != pstRules) ? pstRules->i64UpdatedMs : 0);
    bf__jbuf_kv_str(&stB, DM_TRUE, "updated_by", (NULL != pstRules) ? pstRules->acUpdatedBy : "");
    bf__jbuf_kv_u64(&stB, DM_TRUE, "max_bytes", (uint64)BF_GLOBAL_RULES_MAX_BYTES);
  }
  else
  {
    bf__jbuf_kv_i64(&stB, DM_FALSE, "rev", (NULL != pstRules) ? pstRules->i64Rev : 0);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", (NULL != pstRules) ? pstRules->i64UpdatedMs : 0);
    bf__jbuf_kv_str(&stB, DM_TRUE, "updated_by", (NULL != pstRules) ? pstRules->acUpdatedBy : "");
  }
  bf__rpc_append_rules_mounts(&stB);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  dm_free_tag(pstC);
}

static int bf__rpc_handle_agent_rules(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_rpc_rules_ctx_st *pstC = NULL;
  bf_chat_global_rules_st stTmp;
  int iRc = DM_OK;

  memset(&stTmp, 0, sizeof(stTmp));
  bf_chat_global_rules_free(&stTmp);

  if (BF_RPC_AGENT_RULES_GET == u32LinkID)
  {
    pstC = (bf_rpc_rules_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
    if (NULL == pstC)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, NULL);
      return DM_ALLOC;
    }
    pstC->pfDone = pfDone;
    pstC->pvUser = pvUser;
    pstC->bIsSet = DM_FALSE;
    iRc = bf_chat_global_rules_get_async(bf__rpc_on_rules_done, pstC);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstC);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    }
    return iRc;
  }

  /* 5383 agent.rules.set: strict primary_only fail-closed enforcement on Follower/non-Primary */
  {
    bf_cluster_status_st stCl;
    const char *pcContent = NULL;
    const char *pcUpdatedBy = NULL;
    int64 i64ExpRev = -1;

    memset(&stCl, 0, sizeof(stCl));
    if (DM_OK == bf_cluster_status_get(&stCl))
    {
      if ((BF_CROLE_STANDALONE != stCl.eRole) && (BF_CROLE_PRIMARY != stCl.eRole))
      {
        char acMsg[128];
        (void)snprintf(acMsg, sizeof(acMsg), "agent.rules.set requires primary (primary=%s)",
                       ('\0' != stCl.acPrimaryDeviceID[0]) ? stCl.acPrimaryDeviceID : "unknown");
        bf__rpc_emit_err(pfDone, pvUser, BF_SCHED_E_NOT_PRIMARY, acMsg);
        return BF_SCHED_E_NOT_PRIMARY;
      }
      if ('\0' != stCl.acLocalDeviceID[0])
      {
        pcUpdatedBy = stCl.acLocalDeviceID;
      }
    }
    pcContent = dm_json_str(pstRoot, "/content", NULL);
    if (NULL == pcContent)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "content required");
      return DM_INVALID;
    }
    if ((NULL == pcUpdatedBy) && ('\0' != g_stLocalRpc.acLocalDeviceID[0]))
    {
      pcUpdatedBy = g_stLocalRpc.acLocalDeviceID;
    }
    i64ExpRev = dm_json_int(pstRoot, "/expected_rev", -1);
    pstC = (bf_rpc_rules_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
    if (NULL == pstC)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, NULL);
      return DM_ALLOC;
    }
    pstC->pfDone = pfDone;
    pstC->pvUser = pvUser;
    pstC->bIsSet = DM_TRUE;
    iRc = bf_chat_global_rules_set_async(pcContent, strlen(pcContent), i64ExpRev, pcUpdatedBy,
                                         bf__rpc_on_rules_done, pstC);
    if (DM_OK != iRc)
    {
      dm_free_tag(pstC);
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    }
    return iRc;
  }
}

static int bf__rpc_vendor_list_local_cb(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                        dm_in uint32 u32LinkID, dm_in bf_api_rpc_done_cb pfDone,
                                        dm_io void *pvUser)
{
  if (NULL != g_stLocalRpc.stOpt.pfAcpDispatch)
  {
    return g_stLocalRpc.stOpt.pfAcpDispatch(u32Role, u8Flags, u32LinkID, "{}", 2u, pfDone, pvUser,
                                            g_stLocalRpc.stOpt.pvAcpUser);
  }
  bf__rpc_emit_err(pfDone, pvUser, DM_UNSUPPORTED, "acp dispatch not mounted");
  return DM_UNSUPPORTED;
}

static int bf__rpc_handle_ext_mods(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                   dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                   dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                   dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  if (BF_RPC_MCP_TOOLS_LIST == u32LinkID)
  {
    if (NULL != g_stLocalRpc.stOpt.pfMcpDispatch)
    {
      return g_stLocalRpc.stOpt.pfMcpDispatch(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen,
                                              pfDone, pvUser, g_stLocalRpc.stOpt.pvMcpUser);
    }
    bf__rpc_emit_err(pfDone, pvUser, DM_UNSUPPORTED, "mcp dispatch not mounted");
    return DM_UNSUPPORTED;
  }
  if ((BF_RPC_AGENT_RULES_GET == u32LinkID) || (BF_RPC_AGENT_RULES_SET == u32LinkID))
  {
    return bf__rpc_handle_agent_rules(u32LinkID, pstRoot, pfDone, pvUser);
  }
  if (((u32LinkID >= BF_RPC_AGENT_VENDOR_LIST) && (u32LinkID <= BF_RPC_AGENT_ACP_TRACE)) ||
      (BF_RPC_AGENT_SEMANTIC_JUDGE == u32LinkID))
  {
    if ((BF_RPC_AGENT_VENDOR_LIST == u32LinkID) &&
        ((DM_TRUE == bf__rpc_try_proxy_catalog_for_device(u32Role, u8Flags, u32LinkID, pstRoot,
                                                          bf__rpc_vendor_list_local_cb, pfDone,
                                                          pvUser)) ||
         (DM_TRUE == bf__rpc_try_proxy_catalog_from_primary(u32Role, u8Flags, u32LinkID, pstRoot,
                                                            bf__rpc_vendor_list_local_cb, pfDone,
                                                            pvUser))))
    {
      return DM_OK;
    }
    if (NULL != g_stLocalRpc.stOpt.pfAcpDispatch)
    {
      return g_stLocalRpc.stOpt.pfAcpDispatch(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen,
                                              pfDone, pvUser, g_stLocalRpc.stOpt.pvAcpUser);
    }
    bf__rpc_emit_err(pfDone, pvUser, DM_UNSUPPORTED, "acp dispatch not mounted");
    return DM_UNSUPPORTED;
  }
  if ((u32LinkID >= BF_RPC_PROXY_STATUS) && (u32LinkID <= BF_RPC_PROXY_UPSTREAM_TEST))
  {
    if (NULL != g_stLocalRpc.stOpt.pfProxyDispatch)
    {
      return g_stLocalRpc.stOpt.pfProxyDispatch(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen,
                                                pfDone, pvUser, g_stLocalRpc.stOpt.pvProxyUser);
    }
    bf__rpc_emit_err(pfDone, pvUser, DM_UNSUPPORTED, "proxy module not mounted");
    return DM_UNSUPPORTED;
  }
  bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, NULL);
  return DM_LINK_ERR_NOT_FOUND;
}

int bf__rpc_dispatch_core(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                          dm_in const char *pcReqJson, dm_in size_t uReqLen,
                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = bf__rpc_parse_json(pcReqJson, uReqLen, &iErr);
  const dm_json_val_t *pstRoot = NULL;
  int iRc = DM_OK;

  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  if (u32LinkID <= BF_RPC_DM_SHUTDOWN)
  {
    iRc = bf__rpc_handle_dm(u32LinkID, pstRoot, pfDone, pvUser);
  }
  else if (BF_RPC_SEC_INTERACTION_REQUEST == u32LinkID)
  {
    iRc = bf__rpc_h_sec_interaction_request(pstRoot, pfDone, pvUser);
  }
  else if ((u32LinkID >= BF_RPC_PROC_LIST) && (u32LinkID <= BF_RPC_SEC_VAULT_RUN))
  {
    if ((BF_RPC_SEC_TODO_ANSWER != u32LinkID) ||
        (DM_FALSE == bf__rpc_try_proxy_todo_answer(pstRoot, pfDone, pvUser, &iRc)))
    {
      iRc = bf__rpc_handle_proc_sec(u32Role, u32LinkID, pstRoot, pfDone, pvUser);
    }
  }
  else if (((u32LinkID >= BF_RPC_ACCT_PROVIDER_LIST) && (u32LinkID <= BF_RPC_ACCT_ASSET_DELETE)) ||
           (BF_RPC_CATALOG_LIST == u32LinkID))
  {
    iRc = bf__rpc_handle_acct_catalog(u32Role, u32LinkID, pstRoot, pfDone, pvUser);
  }
  else
  {
    iRc = bf__rpc_handle_ext_mods(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pstRoot, pfDone,
                                  pvUser);
  }

  dm_json_doc_free(pstDoc);
  return iRc;
}
