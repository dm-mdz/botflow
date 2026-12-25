/**
 ******************************************************************************
 * @file    bf_api_acp_proto.c
 * @brief   L4 ACP stdio JSON-RPC 2.0 线协议编解码、音频降级（BF-255）、
 *          轮中遥测事件解码（BF-256，size==0 零 NaN）、session/load 与 B2/M2/M6 分发。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.proto"

#include "bf_api_acp_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/catalog/bf_catalog_gen.h"
#include "svc/push/bf_svc_push.h"
#include "svc/usage/bf_svc_usage.h"

#include <dm/crypto.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stAcpSteerErrRlBkt;
static bf_dfx_rl_bucket_st s_stAcpSupersededRl;
static bf_dfx_rl_bucket_st s_stAcpCancelSettledRl;

/* ========================================================================== */
/* 基础时间、字符串、动态缓冲与脱敏追踪工具                                    */
/* ========================================================================== */

static bool_t bf_acp__proto_contains_secret_hint(dm_in const char *pcRaw, dm_in size_t uLen)
{
  static const char *const s_apcHints[] = {
      "api_key",       "apikey",    "token",  "password", "secret",
      "authorization", "x-api-key", "bearer", "bfprx_",
  };
  uint32 u32I = 0u;

  if ((NULL == pcRaw) || (0u == uLen))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcHints); u32I++)
  {
    if (DM_TRUE == bf_mem_contains_ci(pcRaw, uLen, s_apcHints[u32I]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

void bf_acp__trace_record(dm_in int64 i64TurnID, dm_in const char *pcDir, dm_in const char *pcRaw,
                          dm_in size_t uLen)
{
  bf_acp_trace_item_st *pstEnt = NULL;

  if ((DM_TRUE != g_stAcpMgr.bInited) || (NULL == pcRaw))
  {
    return;
  }
  pstEnt = &g_stAcpMgr.astTrace[g_stAcpMgr.u32TraceHead % BF_ACP_TRACE_RING_MAX];
  memset(pstEnt, 0, sizeof(*pstEnt));
  pstEnt->i64TurnID = i64TurnID;
  pstEnt->i64TsMs = bf_now_utc_ms();
  bf_acp__copy_str(pstEnt->acDir, sizeof(pstEnt->acDir), (NULL != pcDir) ? pcDir : "rx");
  if (DM_TRUE == bf_acp__proto_contains_secret_hint(pcRaw, uLen))
  {
    bf_acp__copy_str(pstEnt->acFrame, sizeof(pstEnt->acFrame), "[REDACTED_SENSITIVE_ACP_FRAME]");
  }
  else
  {
    size_t uCopy = (uLen < (sizeof(pstEnt->acFrame) - 1u)) ? uLen : (sizeof(pstEnt->acFrame) - 1u);
    if (uCopy > 0u)
    {
      memcpy(pstEnt->acFrame, pcRaw, uCopy);
    }
    pstEnt->acFrame[uCopy] = '\0';
  }
  g_stAcpMgr.u32TraceHead = (g_stAcpMgr.u32TraceHead + 1u) % BF_ACP_TRACE_RING_MAX;
  if (g_stAcpMgr.u32TraceCount < BF_ACP_TRACE_RING_MAX)
  {
    g_stAcpMgr.u32TraceCount++;
  }
}

void bf_acp__copy_str(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc)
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
    uLen = bf_utf8_slice_len(pcSrc, uLen, uCap - 1u);
  }
  if (uLen > 0u)
  {
    memcpy(pcDst, pcSrc, uLen);
  }
  pcDst[uLen] = '\0';
}

int bf_acp__sb_append(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                      dm_in const char *pcData, dm_in size_t uDataLen)
{
  size_t uNeed = 0u;
  size_t uNewCap = 0u;
  char *pcNew = NULL;

  if ((NULL == ppcBuf) || (NULL == puLen) || (NULL == puCap))
  {
    return DM_INVALID;
  }
  if (0u == uDataLen)
  {
    return DM_OK;
  }
  if (NULL == pcData)
  {
    return DM_INVALID;
  }
  uNeed = *puLen + uDataLen + 1u;
  if (uNeed > *puCap)
  {
    uNewCap = (*puCap > 0u) ? *puCap : 256u;
    while (uNewCap < uNeed)
    {
      if (uNewCap > (32u * 1024u * 1024u))
      {
        return DM_OVERFLOW;
      }
      uNewCap *= 2u;
    }
    pcNew = (NULL == *ppcBuf) ? (char *)dm_malloc_tag(uNewCap, DM_MEM_TAG_SCENARIO)
                              : (char *)dm_realloc_tag(*ppcBuf, uNewCap);
    if (NULL == pcNew)
    {
      return DM_ALLOC;
    }
    *ppcBuf = pcNew;
    *puCap = uNewCap;
  }
  memcpy(*ppcBuf + *puLen, pcData, uDataLen);
  *puLen += uDataLen;
  (*ppcBuf)[*puLen] = '\0';
  return DM_OK;
}

int bf_acp__sb_append_cstr(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                           dm_in const char *pcStr)
{
  if (NULL == pcStr)
  {
    return DM_OK;
  }
  return bf_acp__sb_append(ppcBuf, puLen, puCap, pcStr, strlen(pcStr));
}

int bf_acp__sb_append_json_str(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                               dm_in const char *pcStr)
{
  const unsigned char *puCur = (const unsigned char *)((NULL != pcStr) ? pcStr : "");
  int iRc = DM_OK;

  iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, "\"", 1u);
  while ((DM_OK == iRc) && ('\0' != *puCur))
  {
    unsigned char uc = *puCur++;
    char acEsc[8];
    if ('"' == uc)
      iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, "\\\"", 2u);
    else if ('\\' == uc)
      iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, "\\\\", 2u);
    else if ('\n' == uc)
      iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, "\\n", 2u);
    else if ('\r' == uc)
      iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, "\\r", 2u);
    else if ('\t' == uc)
      iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, "\\t", 2u);
    else if (uc < 0x20u)
    {
      int iN = snprintf(acEsc, sizeof(acEsc), "\\u%04x", (unsigned)uc);
      if (iN > 0)
        iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, acEsc, (size_t)iN);
    }
    else
    {
      char cCh = (char)uc;
      iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, &cCh, 1u);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, "\"", 1u);
  }
  return iRc;
}

/* ========================================================================== */
/* ACP JSON-RPC 2.0 发送（initialize / session/new / session/load）           */
/* ========================================================================== */

int bf_acp__send_line(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcJson, dm_in size_t uLen)
{
  bf_acp_proc_st *pstProc = NULL;
  char *pcFrame = NULL;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (NULL == pcJson) || (0u == uLen))
  {
    return DM_INVALID;
  }
  pstProc = bf_acp__slot_proc(pstSlot);
  if (NULL != pstProc)
  {
    return bf_acp__proc_send_line(pstProc, pstSlot->i64ActiveTurnID, pcJson, uLen);
  }
  if (BF_PROC_H_INVALID == pstSlot->hProc)
  {
    return BF_PROC_E_GONE;
  }
  pcFrame = (char *)dm_malloc_tag(uLen + 2u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcFrame)
  {
    return DM_ALLOC;
  }
  memcpy(pcFrame, pcJson, uLen);
  pcFrame[uLen] = '\n';
  pcFrame[uLen + 1u] = '\0';
  bf_acp__trace_record(pstSlot->i64ActiveTurnID, "tx", pcJson, uLen);
  iRc = proc_write(pstSlot->hProc, pcFrame, (uint32)(uLen + 1u));
  dm_free_tag(pcFrame);
  return iRc;
}

int bf_acp__send_initialize_proc(dm_io bf_acp_proc_st *pstProc)
{
  char acReq[320];
  int iN = 0;

  if (NULL == pstProc)
    return DM_INVALID;
  if (DM_TRUE == bf_acp__is_codex_vendor(pstProc->acVendor))
    return bf_acp__codex_send_initialize(pstProc);
  pstProc->u64InitReqID = g_stAcpMgr.u64NextRpcID++;
  iN = snprintf(acReq, sizeof(acReq),
                "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"initialize\",\"params\":{"
                "\"protocolVersion\":1,\"clientCapabilities\":{},"
                "\"clientInfo\":{\"name\":\"botflow\",\"version\":\"3.0.0\"}}}",
                (unsigned long long)pstProc->u64InitReqID);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acReq)))
  {
    return DM_OVERFLOW;
  }
  return bf_acp__proc_send_line(pstProc, 0, acReq, (size_t)iN);
}

int bf_acp__send_session_new(dm_io bf_acp_slot_st *pstSlot)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[160];
  uint16 u16McpPort = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;
  if (DM_TRUE == bf_acp__is_codex_vendor(pstSlot->acVendor))
    return bf_acp__codex_send_thread_start(pstSlot);
  u16McpPort = bf_acp__prepare_builtin_mcp(pstSlot);
  pstSlot->u64SessNewReqID = g_stAcpMgr.u64NextRpcID++;
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"session/new\",\"params\":{\"cwd\":",
                 (unsigned long long)pstSlot->u64SessNewReqID);
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->acCwd);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__append_mcp_servers(&pcBuf, &uLen, &uCap, pstSlot, u16McpPort);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(
        &pcBuf, &uLen, &uCap, bf_acp__map_perm_mode_to_acp(pstSlot->acVendor, pstSlot->acPermMode));
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"model\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->acModel);
  }
  if ((DM_OK == iRc) && ('\0' != pstSlot->acServiceTier[0]))
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"serviceTier\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->acServiceTier);
    }
  }
  if ((DM_OK == iRc) && (DM_TRUE == pstSlot->stCaps.bCapExtraDirs) &&
      (pstSlot->u32ExtraDirCount > 0u))
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"extraDirs\":[");
    for (u32I = 0u; (DM_OK == iRc) && (u32I < pstSlot->u32ExtraDirCount); u32I++)
    {
      if (u32I > 0u)
      {
        iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
      }
      if (DM_OK == iRc)
      {
        iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->aacExtraDirs[u32I]);
      }
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]");
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__guard_append_session_meta(&pcBuf, &uLen, &uCap, pstSlot);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
  }
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
    {
      dm_crypto_zero(pcBuf, uCap);
      dm_free_tag(pcBuf);
    }
    return iRc;
  }
  iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
  dm_crypto_zero(pcBuf, uCap);
  dm_free_tag(pcBuf);
  return iRc;
}

int bf_acp__send_session_load(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcResumeSessID)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[160];
  uint16 u16McpPort = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (NULL == pcResumeSessID) || ('\0' == pcResumeSessID[0]))
    return DM_INVALID;
  if (DM_TRUE == bf_acp__is_codex_vendor(pstSlot->acVendor))
    return bf_acp__codex_send_thread_resume(pstSlot, pcResumeSessID);
  u16McpPort = bf_acp__prepare_builtin_mcp(pstSlot);
  pstSlot->u64SessNewReqID = g_stAcpMgr.u64NextRpcID++;
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"session/load\",\"params\":{\"sessionId\":",
      (unsigned long long)pstSlot->u64SessNewReqID);
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcResumeSessID);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"cwd\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->acCwd);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__append_mcp_servers(&pcBuf, &uLen, &uCap, pstSlot, u16McpPort);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(
        &pcBuf, &uLen, &uCap, bf_acp__map_perm_mode_to_acp(pstSlot->acVendor, pstSlot->acPermMode));
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__guard_append_session_meta(&pcBuf, &uLen, &uCap, pstSlot);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
  }
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
    {
      dm_crypto_zero(pcBuf, uCap);
      dm_free_tag(pcBuf);
    }
    return iRc;
  }
  iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
  dm_crypto_zero(pcBuf, uCap);
  dm_free_tag(pcBuf);
  return iRc;
}

/* ========================================================================== */
/* 轮中遥测事件解码（BF-256 / BF-253 / BF-230）与 B2/M2/M6 联动               */
/* ========================================================================== */

static uint64 bf_acp__json_u64_pair(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr1,
                                    dm_in const char *pcPtr2, dm_in uint64 u64Def)
{
  int64 i64A = dm_json_int(pstRoot, pcPtr1, -1);
  if (i64A >= 0)
  {
    return (uint64)i64A;
  }
  if (NULL != pcPtr2)
  {
    int64 i64B = dm_json_int(pstRoot, pcPtr2, -1);
    if (i64B >= 0)
    {
      return (uint64)i64B;
    }
  }
  return u64Def;
}

static const char *bf_acp__json_str_pair(dm_in const dm_json_val_t *pstRoot,
                                         dm_in const char *pcPtr1, dm_in const char *pcPtr2,
                                         dm_in const char *pcDef)
{
  const char *pcV = dm_json_str(pstRoot, pcPtr1, NULL);
  if (NULL != pcV)
  {
    return pcV;
  }
  if (NULL != pcPtr2)
  {
    pcV = dm_json_str(pstRoot, pcPtr2, NULL);
    if (NULL != pcV)
    {
      return pcV;
    }
  }
  return pcDef;
}

static void bf_acp__on_compaction_start_cb(dm_in int iRc, dm_in int64 i64MsgID,
                                           dm_in const char *pcUid, dm_io void *pvUser)
{
  bf_acp_slot_st *pstSlot = (bf_acp_slot_st *)pvUser;
  (void)pcUid;
  if ((DM_OK == iRc) && (NULL != pstSlot) && (DM_TRUE == pstSlot->bUsed))
  {
    pstSlot->i64CompactionMsgID = i64MsgID;
  }
}

static bool_t bf_acp__is_skip_perms_downgrade(dm_in const bf_acp_slot_st *pstSlot,
                                              dm_in const char *pcMode)
{
  const bf_cat_perm_mode_st *pstPm = NULL;
  if ((NULL == pstSlot) || (DM_TRUE != pstSlot->bSkipPerms) || (NULL == pcMode) ||
      ('\0' == pcMode[0]))
  {
    return DM_FALSE;
  }
  pstPm = bf_cat_perm_mode_find(pstSlot->acVendor, pcMode);
  return ((NULL == pstPm) || (DM_TRUE != pstPm->bSkipPerms)) ? DM_TRUE : DM_FALSE;
}

static void bf_acp__apply_mode_update(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcMode,
                                      dm_io bf_acp_update_ev_st *pstOut)
{
  pstOut->eKind = BF_ACP_U_MODE;
  bf_acp__copy_str(pstOut->acPermMode, sizeof(pstOut->acPermMode), pcMode);
  if (DM_TRUE == bf_acp__is_skip_perms_downgrade(pstSlot, pcMode))
  {
    return;
  }
  if ((NULL != pstSlot) && ('\0' != pcMode[0]))
  {
    bf_acp__copy_str(pstSlot->acPermMode, sizeof(pstSlot->acPermMode), pcMode);
  }
}

void bf_acp__dispatch_update_to_biz(dm_io bf_acp_slot_st *pstSlot,
                                    dm_in const bf_acp_update_ev_st *pstEv)
{
  if ((NULL != pstSlot) && (DM_TRUE == pstSlot->bCancellingTurn) &&
      ((BF_ACP_U_TEXT_CHUNK == pstEv->eKind) || (BF_ACP_U_THOUGHT_CHUNK == pstEv->eKind) ||
       (BF_ACP_U_TOOL_CALL == pstEv->eKind)))
  {
    return;
  }
  bf_acp__stream_state_ingest_ev(pstSlot, pstEv);
  if (DM_TRUE != g_stAcpMgr.stHooks.bDispatchToBiz)
  {
    return;
  }
  switch (pstEv->eKind)
  {
  case BF_ACP_U_COMMANDS:
    if (pstEv->i64BotID > 0)
    {
      (void)bf_chat_slash_update_acp(pstEv->i64BotID, pstEv->acSessionID, pstEv->astCmds,
                                     pstEv->u32CmdCount);
    }
    break;
  case BF_ACP_U_MODE:
    if ((pstEv->i64BotID > 0) && ('\0' != pstEv->acPermMode[0]) &&
        (DM_TRUE != bf_acp__is_skip_perms_downgrade(pstSlot, pstEv->acPermMode)))
    {
      (void)bf_chat_acp_mode_update(pstEv->i64BotID, (NULL != pstSlot) ? pstSlot->acDeviceID : "",
                                    pstEv->acPermMode, NULL, NULL);
    }
    break;
  case BF_ACP_U_CONFIG:
    if (pstEv->i64BotID > 0)
    {
      const char *pcM = ('\0' != pstEv->acModel[0]) ? pstEv->acModel : NULL;
      const char *pcE = ('\0' != pstEv->acEffort[0]) ? pstEv->acEffort : NULL;
      const char *pcT = ('\0' != pstEv->acServiceTier[0]) ? pstEv->acServiceTier : NULL;
      if ((NULL != pcM) || (NULL != pcE) || (NULL != pcT))
      {
        (void)bf_chat_acp_config_update(pstEv->i64BotID,
                                        (NULL != pstSlot) ? pstSlot->acDeviceID : "", pcM, pcE, pcT,
                                        NULL, NULL);
      }
    }
    break;
  case BF_ACP_U_USAGE:
    bf_acp__telemetry_emit_turn_metric(pstSlot, pstEv, pstEv->bExplicitZeroWin);
    bf_acp__runner_on_usage_metric(pstSlot, pstEv);
    break;
  case BF_ACP_U_COMPACTION:
  {
    bf_chat_compaction_ev_st stCEv;
    memset(&stCEv, 0, sizeof(stCEv));
    stCEv.i64ConvID = pstEv->i64ConvID;
    stCEv.i64BotID = pstEv->i64BotID;
    stCEv.i64TurnID = pstEv->i64TurnID;
    stCEv.i64MsgID = (NULL != pstSlot) ? pstSlot->i64CompactionMsgID : 0;
    stCEv.u64BeforeTokens = pstEv->u64BeforeTokens;
    stCEv.u64AfterTokens = pstEv->u64AfterTokens;
    stCEv.pcMode = pstEv->acCompactionMode;
    stCEv.pcDeltaSummary = pstEv->acText;
    if (0 == strcmp(pstEv->acCompactionPhase, "done"))
    {
      bf_acp__watermark_on_compaction_done(pstSlot, pstEv->u64AfterTokens);
      bf_acp__telemetry_on_compaction_done(pstSlot, pstEv->u64AfterTokens);
    }
    if (pstEv->i64ConvID > 0)
    {
      if (0 == strcmp(pstEv->acCompactionPhase, "done"))
      {
        (void)bf_chat_on_compaction_done(&stCEv, NULL, NULL);
        if ((stCEv.i64MsgID <= 0) && (NULL != pstSlot) && (pstSlot->i64BotID > 0) &&
            (DM_TRUE == g_stAcpMgr.stHooks.bDispatchToBiz))
        {
          (void)bf_chat_handoff_compact_sync(pstSlot->i64BotID, pstSlot->i64ConvID,
                                             pstSlot->u32CompactCount);
        }
      }
      else
      {
        (void)bf_chat_on_compaction_start(&stCEv, bf_acp__on_compaction_start_cb, pstSlot);
      }
    }
    else if ((0 == strcmp(pstEv->acCompactionPhase, "done")) && (NULL != pstSlot) &&
             (pstSlot->i64BotID > 0) && (DM_TRUE == g_stAcpMgr.stHooks.bDispatchToBiz))
    {
      (void)bf_chat_handoff_compact_sync(pstSlot->i64BotID, 0, pstSlot->u32CompactCount);
    }
    break;
  }
  case BF_ACP_U_COMPACTION_CHUNK:
  {
    bf_chat_compaction_ev_st stCEv;
    memset(&stCEv, 0, sizeof(stCEv));
    stCEv.i64ConvID = pstEv->i64ConvID;
    stCEv.i64BotID = pstEv->i64BotID;
    stCEv.i64TurnID = pstEv->i64TurnID;
    stCEv.i64MsgID = (NULL != pstSlot) ? pstSlot->i64CompactionMsgID : 0;
    stCEv.pcDeltaSummary = pstEv->acText;
    if (pstEv->i64ConvID > 0)
    {
      (void)bf_chat_on_compaction_chunk(&stCEv, NULL, NULL);
    }
    break;
  }
  case BF_ACP_U_NOTICE:
  {
    bf_chat_notice_ev_st stNEv;
    memset(&stNEv, 0, sizeof(stNEv));
    stNEv.i64ConvID = pstEv->i64ConvID;
    stNEv.i64BotID = pstEv->i64BotID;
    stNEv.pcLevel = pstEv->acLevel;
    stNEv.pcCode = pstEv->acCode;
    stNEv.pcMessage = pstEv->acText;
    (void)bf_chat_on_notice(&stNEv);
    break;
  }
  case BF_ACP_U_PLAN:
    if ((pstEv->i64TurnID > 0) && ('\0' != pstEv->acPlanJson[0]))
    {
      (void)bf_chat_on_plan(pstEv->i64TurnID, pstEv->acPlanJson, NULL, NULL);
    }
    break;
  case BF_ACP_U_TEXT_CHUNK:
    bf_acp__telemetry_emit_chunk_push(pstSlot, pstEv, DM_FALSE);
    break;
  case BF_ACP_U_THOUGHT_CHUNK:
    bf_acp__telemetry_emit_chunk_push(pstSlot, pstEv, DM_TRUE);
    break;
  case BF_ACP_U_TOOL_CALL:
    bf_acp__stream_state_emit_tool_push(pstSlot, pstEv);
    break;
  default:
    break;
  }
}

static void bf_acp__parse_commands(dm_in const dm_json_val_t *pstRoot,
                                   dm_io bf_acp_slot_st *pstSlot, dm_io bf_acp_update_ev_st *pstEv)
{
  uint32 u32I = 0u;
  char acPtrName[96];
  char acPtrDesc[96];
  char acPtrHint[96];

  for (u32I = 0u; u32I < BF_ACP_UPDATE_CMD_MAX; u32I++)
  {
    const char *pcName = NULL;
    const char *pcDesc = NULL;
    const char *pcHint = NULL;

    (void)snprintf(acPtrName, sizeof(acPtrName), "/params/update/availableCommands/%u/name", u32I);
    pcName = dm_json_str(pstRoot, acPtrName, NULL);
    if (NULL == pcName)
    {
      (void)snprintf(acPtrName, sizeof(acPtrName), "/params/availableCommands/%u/name", u32I);
      pcName = dm_json_str(pstRoot, acPtrName, NULL);
    }
    if ((NULL == pcName) || ('\0' == pcName[0]))
    {
      break;
    }
    (void)snprintf(acPtrDesc, sizeof(acPtrDesc), "/params/update/availableCommands/%u/description",
                   u32I);
    pcDesc = dm_json_str(pstRoot, acPtrDesc, "");
    (void)snprintf(acPtrHint, sizeof(acPtrHint), "/params/update/availableCommands/%u/input/hint",
                   u32I);
    pcHint = dm_json_str(pstRoot, acPtrHint, "");

    pstEv->astCmds[pstEv->u32CmdCount].eLayer = BF_SLASH_L2_ACP;
    bf_acp__copy_str(pstEv->astCmds[pstEv->u32CmdCount].acName, sizeof(pstEv->astCmds[0].acName),
                     pcName);
    bf_acp__copy_str(pstEv->astCmds[pstEv->u32CmdCount].acDesc, sizeof(pstEv->astCmds[0].acDesc),
                     pcDesc);
    bf_acp__copy_str(pstEv->astCmds[pstEv->u32CmdCount].acArgHint,
                     sizeof(pstEv->astCmds[0].acArgHint), pcHint);
    bf_acp__copy_str(pstEv->astCmds[pstEv->u32CmdCount].acSource,
                     sizeof(pstEv->astCmds[0].acSource),
                     ('\0' != pstEv->acVendor[0]) ? pstEv->acVendor : "acp");
    if ((NULL != pstSlot) && (0 == strcmp(pcName, "compact")))
    {
      pstSlot->stCaps.bCapNativeCompact = DM_TRUE;
    }
    pstEv->u32CmdCount++;
  }
}

static void bf_acp__parse_plan_json(dm_in const dm_json_val_t *pstRoot,
                                    dm_io bf_acp_update_ev_st *pstEv)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < 32u); u32I++)
  {
    char acPtrContent[96];
    char acPtrStatus[96];
    const char *pcContent = NULL;
    const char *pcStatus = NULL;

    (void)snprintf(acPtrContent, sizeof(acPtrContent), "/params/update/entries/%u/content", u32I);
    pcContent = dm_json_str(pstRoot, acPtrContent, NULL);
    if (NULL == pcContent)
    {
      (void)snprintf(acPtrContent, sizeof(acPtrContent), "/params/update/steps/%u/title", u32I);
      pcContent = dm_json_str(pstRoot, acPtrContent, NULL);
    }
    if (NULL == pcContent)
    {
      break;
    }
    (void)snprintf(acPtrStatus, sizeof(acPtrStatus), "/params/update/entries/%u/status", u32I);
    pcStatus = dm_json_str(pstRoot, acPtrStatus, NULL);
    if (NULL == pcStatus)
    {
      (void)snprintf(acPtrStatus, sizeof(acPtrStatus), "/params/update/steps/%u/status", u32I);
      pcStatus = dm_json_str(pstRoot, acPtrStatus, "pending");
    }
    if (u32I > 0u)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"content\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcContent);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"status\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcStatus);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    bf_acp__copy_str(pstEv->acPlanJson, sizeof(pstEv->acPlanJson), pcBuf);
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
}

void bf_acp__fill_ev_slot_ctx(dm_in const bf_acp_slot_st *pstSlot,
                              dm_out bf_acp_update_ev_st *pstOut)
{
  const bf_acp_turn_runner_st *pstRun = NULL;

  memset(pstOut, 0, sizeof(*pstOut));
  if (NULL == pstSlot)
  {
    return;
  }
  pstOut->u32SlotID = pstSlot->u32SlotID;
  pstOut->i64ProjID = pstSlot->i64ProjID;
  pstOut->i64BotID = pstSlot->i64BotID;
  if (pstSlot->u32PromptRouteCount > 0u)
  {
    pstOut->i64ConvID = pstSlot->astPromptRoutes[0].i64ConvID;
    pstOut->i64TurnID = pstSlot->astPromptRoutes[0].i64TurnID;
    pstOut->i64MsgID = pstSlot->astPromptRoutes[0].i64MsgID;
    pstOut->i64ConvSeq = pstSlot->astPromptRoutes[0].i64ConvSeq;
  }
  else
  {
    pstOut->i64ConvID = pstSlot->i64ConvID;
    pstOut->i64TurnID = pstSlot->i64ActiveTurnID;
  }
  pstRun = bf_acp__runner_find_by_slot(pstSlot->u32SlotID);
  if ((NULL != pstRun) && (pstRun->i64StreamingMsgID > 0) && (0 == pstOut->i64MsgID))
  {
    pstOut->i64MsgID = pstRun->i64StreamingMsgID;
    pstOut->i64ConvSeq = pstRun->i64StreamingConvSeq;
  }
  bf_acp__copy_str(pstOut->acVendor, sizeof(pstOut->acVendor), pstSlot->acVendor);
  bf_acp__copy_str(pstOut->acModel, sizeof(pstOut->acModel), pstSlot->acModel);
  bf_acp__copy_str(pstOut->acSessionID, sizeof(pstOut->acSessionID), pstSlot->acNativeSessID);
}

static void bf_acp__extract_prompt_result_usage(dm_io bf_acp_slot_st *pstSlot,
                                                dm_in const dm_json_val_t *pstRoot,
                                                dm_io bf_acp_update_ev_st *pstOut)
{
  int64 i64ResIn = dm_json_int(pstRoot, "/result/usage/inputTokens", -1);
  int64 i64ResOut = dm_json_int(pstRoot, "/result/usage/outputTokens", -1);
  int64 i64ResTotal = dm_json_int(pstRoot, "/result/usage/totalTokens", -1);
  uint64 u64ResCache = 0u;
  uint64 u64ResCreate = 0u;
  uint64 u64ResReas = 0u;

  if (i64ResIn < 0)
  {
    i64ResIn = dm_json_int(pstRoot, "/result/usage/input_tokens", -1);
  }
  if (i64ResOut < 0)
  {
    i64ResOut = dm_json_int(pstRoot, "/result/usage/output_tokens", -1);
  }
  if ((i64ResIn < 0) && (i64ResOut < 0) && (i64ResTotal < 0))
  {
    return;
  }
  u64ResCache = bf_acp__json_u64_pair(pstRoot, "/result/usage/cachedReadTokens",
                                      "/result/usage/cacheReadTokens", 0u);
  if (0u == u64ResCache)
    u64ResCache = bf_acp__json_u64_pair(pstRoot, "/result/usage/cachedInputTokens",
                                        "/result/usage/cached_input_tokens", 0u);
  if (0u == u64ResCache)
    u64ResCache = bf_acp__json_u64_pair(pstRoot, "/result/usage/cache_read_tokens",
                                        "/result/usage/cache_read_input_tokens", 0u);
  u64ResCreate = bf_acp__json_u64_pair(pstRoot, "/result/usage/cachedWriteTokens",
                                       "/result/usage/cacheCreateTokens", 0u);
  if (0u == u64ResCreate)
    u64ResCreate = bf_acp__json_u64_pair(pstRoot, "/result/usage/cache_creation_input_tokens",
                                         "/result/usage/cache_create_tokens", 0u);
  if (0u == u64ResCreate)
    u64ResCreate = bf_acp__json_u64_pair(pstRoot, "/result/usage/cache_creation_tokens", NULL, 0u);
  u64ResReas = bf_acp__json_u64_pair(pstRoot, "/result/usage/thoughtTokens",
                                     "/result/usage/reasoningTokens", 0u);
  if (0u == u64ResReas)
    u64ResReas = bf_acp__json_u64_pair(pstRoot, "/result/usage/reasoning_tokens",
                                       "/result/usage/thought_tokens", 0u);
  if (i64ResIn > 0)
    pstSlot->u64LastRawIn = (uint64)i64ResIn;
  if (i64ResOut > 0)
    pstSlot->u64LastRawOut = (uint64)i64ResOut;
  if (u64ResCache > 0u)
    pstSlot->u64LastRawCacheRead = u64ResCache;
  if (u64ResCreate > 0u)
    pstSlot->u64LastRawCacheCreate = u64ResCreate;
  if (u64ResReas > 0u)
    pstSlot->u64LastRawReasoning = u64ResReas;
  pstSlot->bHasUsageThisTurn = DM_TRUE;
  pstOut->u64InputTokens = pstSlot->u64LastRawIn;
  pstOut->u64OutputTokens = pstSlot->u64LastRawOut;
  pstOut->u64CacheReadTokens = pstSlot->u64LastRawCacheRead;
  pstOut->u64CacheCreateTokens = pstSlot->u64LastRawCacheCreate;
  pstOut->u64ReasoningTokens = pstSlot->u64LastRawReasoning;
}

static void bf_acp__reap_stale_and_sync_turns(dm_io bf_acp_slot_st *pstSlot,
                                              dm_io bf_acp_proc_st *pstProc, dm_in uint64 u64ID,
                                              dm_in bool_t bHasErr, dm_in bool_t bWasCancelling)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();

  if ((DM_FALSE == bHasErr) && (DM_FALSE == bWasCancelling) && (0u != u64ID))
  {
    uint32 u32Reaped = bf_acp__slot_reap_stale_prompt_reqs_before(pstSlot, u64ID, u64Now);
    if (u32Reaped > 0u)
    {
      uint32 u32SlotSub =
          (pstSlot->u32ActiveTurns >= u32Reaped) ? u32Reaped : pstSlot->u32ActiveTurns;
      bf_dfx_ctx_st stDfx = {
          .pcOp = "ACP_STALE_PROMPT_REAPED",
          .i64ConvID = pstSlot->i64ConvID,
          .i64BotID = pstSlot->i64BotID,
          .i64TurnID = pstSlot->i64ActiveTurnID,
          .u32SlotID = pstSlot->u32SlotID,
      };
      pstSlot->u32ActiveTurns -= u32SlotSub;
      if (NULL != pstProc)
      {
        pstProc->u32ActiveTurns =
            (pstProc->u32ActiveTurns >= u32SlotSub) ? (pstProc->u32ActiveTurns - u32SlotSub) : 0u;
      }
      BF_DFX_WARN_RL(&s_stAcpSupersededRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "reaped=%u",
                     (unsigned)u32Reaped);
    }
  }
  (void)bf_acp__slot_remove_prompt_req(pstSlot, u64ID);
  if (pstSlot->u32ActiveTurns > 0u)
  {
    pstSlot->u32ActiveTurns--;
  }
  pstSlot->u64LastActiveMonoMs = u64Now;
  if (NULL != pstProc)
  {
    if (pstProc->u32ActiveTurns > 0u)
    {
      pstProc->u32ActiveTurns--;
    }
    pstProc->u64LastActiveMonoMs = u64Now;
  }
  if ((0u == pstSlot->u32PromptRouteCount) &&
      (DM_FALSE == bf_acp__is_codex_vendor(pstSlot->acVendor)) && (pstSlot->u32ActiveTurns > 0u))
  {
    uint32 u32Excess = pstSlot->u32ActiveTurns;
    pstSlot->u32ActiveTurns = 0u;
    if (NULL != pstProc)
    {
      pstProc->u32ActiveTurns =
          (pstProc->u32ActiveTurns >= u32Excess) ? (pstProc->u32ActiveTurns - u32Excess) : 0u;
    }
  }
}

void bf_acp__handle_prompt_resp_id(dm_io bf_acp_slot_st *pstSlot, dm_in uint64 u64ID,
                                   dm_in const dm_json_val_t *pstRoot, dm_in bool_t bHasErr,
                                   dm_in const char *pcErrMsg, dm_io bf_acp_update_ev_st *pstOut)
{
  const char *pcStopReason = dm_json_str(pstRoot, "/result/stopReason", NULL);
  bool_t bWasCancelling = pstSlot->bCancellingTurn;
  bf_acp_proc_st *pstProc = bf_acp__slot_proc(pstSlot);
  if (NULL == pcStopReason)
    pcStopReason = (0 == strcmp(dm_json_str(pstRoot, "/params/turn/status", ""), "interrupted"))
                       ? "cancelled"
                       : "end_turn";

  bf_acp__reap_stale_and_sync_turns(pstSlot, pstProc, u64ID, bHasErr, bWasCancelling);
  /* BF-475: AGY/Claude 并发 prompt 或 Codex/OpenCode 在途 steer 未决时，暂缓结单以保活 runner */
  if ((pstSlot->u32PromptRouteCount > 0u) ||
      ((DM_FALSE == bWasCancelling) && (0u != pstSlot->u64SteerReqID)))
  {
    if ((DM_FALSE == bWasCancelling) && (DM_FALSE == bHasErr))
    {
      bf_acp__extract_prompt_result_usage(pstSlot, pstRoot, pstOut);
      bf_acp__merge_handoff_usage(pstSlot, pstOut, DM_TRUE);
      if ((pstSlot->u32PromptRouteCount > 0u) || (0u != pstSlot->u64SteerReqID))
        bf_acp__flush_segment_on_prompt_done(pstSlot);
    }
    else if (DM_TRUE == bHasErr)
    {
      bf_dfx_ctx_st stDfx;
      memset(&stDfx, 0, sizeof(stDfx));
      stDfx.pcOp = "STEER_ERR";
      stDfx.i64ConvID = pstSlot->i64ConvID;
      stDfx.i64BotID = pstSlot->i64BotID;
      stDfx.i64TurnID = pstSlot->i64ActiveTurnID;
      stDfx.u32SlotID = pstSlot->u32SlotID;
      BF_DFX_WARN_RL(&g_stAcpSteerErrRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                     "req=%llu inflight=%u", (unsigned long long)u64ID,
                     (unsigned)pstSlot->u32PromptRouteCount);
    }
    if ((0u == pstSlot->u32PromptRouteCount) && (DM_FALSE == bWasCancelling) &&
        (0u != pstSlot->u64SteerReqID))
    {
      pstSlot->bSteerDeferredTurnDone = DM_TRUE;
      pstSlot->bSteerDeferredErr = bHasErr;
      bf_acp__copy_str(pstSlot->acSteerDeferredStopReason,
                       sizeof(pstSlot->acSteerDeferredStopReason), pcStopReason);
      bf_acp__copy_str(pstSlot->acSteerDeferredErr, sizeof(pstSlot->acSteerDeferredErr),
                       (NULL != pcErrMsg) ? pcErrMsg : "");
    }
    pstOut->eKind = BF_ACP_U_UNKNOWN;
    return;
  }

  bf_acp__slot_stop_timer(pstSlot);
  pstSlot->bCancellingTurn = DM_FALSE;
  pstSlot->u32SteerChainCount = 0u;
  if (DM_TRUE == bWasCancelling)
  {
    int64 i64CBot = pstSlot->i64BotID;
    int64 i64CConv = pstSlot->i64ConvID;
    uint32 u32Sid = pstSlot->u32SlotID;
    bf_dfx_ctx_st stDfx = {
        .pcOp = "ACP_CANCEL_SETTLED",
        .i64ConvID = i64CConv,
        .i64BotID = i64CBot,
        .i64TurnID = pstSlot->i64ActiveTurnID,
        .u32SlotID = u32Sid,
    };
    BF_DFX_WARN_RL(&s_stAcpCancelSettledRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "state=%d active=%u", (int)pstSlot->eState, (unsigned)pstSlot->u32ActiveTurns);
    pstSlot->i64ActiveTurnID = 0;
    pstSlot->acTurnUID[0] = '\0';
    bf_acp__finish_turn_if_draining(pstSlot);
    if (DM_TRUE == pstSlot->bLastCancelWasPreempt)
    {
      pstSlot->bAsyncFenced = DM_TRUE;
      pstSlot->bAsyncStreamActive = DM_FALSE;
    }
    bf_acp__runner_on_cancel_settled(i64CBot, i64CConv);
    if ((DM_TRUE == pstSlot->bUsed) && (BF_ACP_ST_READY == pstSlot->eState) &&
        (0u == pstSlot->u32ActiveTurns) && (DM_FALSE == pstSlot->bCancellingTurn))
      bf_acp__runner_on_slot_ready(u32Sid);
    return;
  }
  if (DM_TRUE == bHasErr)
  {
    uint32 u32Sid = pstSlot->u32SlotID;
    pstOut->eKind = BF_ACP_U_TURN_DONE;
    bf_acp__copy_str(pstOut->acStopReason, sizeof(pstOut->acStopReason), "error");
    bf_acp__copy_str(pstOut->acText, sizeof(pstOut->acText), pcErrMsg);
    if (NULL != g_stAcpMgr.stHooks.pfOnUpdate)
    {
      g_stAcpMgr.stHooks.pfOnUpdate(pstOut, g_stAcpMgr.stHooks.pvUser);
    }
    bf_acp__runner_on_turn_done(pstSlot, pstOut, DM_TRUE, pcErrMsg);
    pstSlot->acTurnUID[0] = '\0';
    bf_acp__finish_turn_if_draining(pstSlot);
    if ((DM_TRUE == pstSlot->bUsed) && (BF_ACP_ST_READY == pstSlot->eState) &&
        (0u == pstSlot->u32ActiveTurns) && (DM_FALSE == pstSlot->bCancellingTurn))
      bf_acp__runner_on_slot_ready(u32Sid);
    return;
  }

  if (DM_FALSE == pstSlot->bSilentRetireTurn)
  {
    bf_acp__extract_prompt_result_usage(pstSlot, pstRoot, pstOut);
    bf_acp__merge_handoff_usage(pstSlot, pstOut, DM_FALSE);
    if ((DM_TRUE == g_stAcpMgr.stHooks.bRecordUsageToM6) &&
        (DM_TRUE == pstSlot->bHasUsageThisTurn) && (DM_TRUE != pstSlot->bViaApiRelay))
    {
      bf_usage_turn_in_st stU;
      memset(&stU, 0, sizeof(stU));
      stU.i64TurnID = pstSlot->i64ActiveTurnID;
      stU.i64ProjID = pstSlot->i64ProjID;
      stU.i64ConvID = pstSlot->i64ConvID;
      stU.i64BotID = pstSlot->i64BotID;
      stU.pcDeviceID = pstSlot->acDeviceID;
      stU.pcVendor = pstSlot->acVendor;
      stU.pcModel = pstSlot->acModel;
      stU.pcSessionKey = pstSlot->acNativeSessID;
      stU.i64RawInputTokens = (int64)pstSlot->u64LastRawIn;
      stU.i64RawOutputTokens = (int64)pstSlot->u64LastRawOut;
      stU.i64RawCacheReadTokens = (int64)pstSlot->u64LastRawCacheRead;
      stU.i64RawCacheCreateTokens = (int64)pstSlot->u64LastRawCacheCreate;
      stU.i64RawReasoningTokens = (int64)pstSlot->u64LastRawReasoning;
      stU.dUpstreamCostUsd = pstSlot->dLastCostUsd;
      stU.i64StartMs = pstSlot->i64TurnStartMs;
      stU.i64FirstChunkMs = pstSlot->i64FirstChunkMs;
      stU.i64EndMs = bf_now_utc_ms();
      stU.pcDataSource = "acp";
      (void)usage_record_turn(&stU);
    }
  }
  bf_acp__complete_turn_done_ok(pstSlot, pstOut, pcStopReason);
  if ((DM_TRUE == pstSlot->bUsed) && (BF_ACP_ST_READY == pstSlot->eState) &&
      (0u == pstSlot->u32ActiveTurns) && (DM_FALSE == pstSlot->bCancellingTurn) &&
      (DM_FALSE == pstSlot->bSilentRetireTurn))
    bf_acp__runner_on_slot_ready(pstSlot->u32SlotID);
}

void bf_acp__handle_prompt_resp(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot,
                                dm_in bool_t bHasErr, dm_in const char *pcErrMsg,
                                dm_io bf_acp_update_ev_st *pstOut)
{
  bf_acp__handle_prompt_resp_id(pstSlot, (NULL != pstSlot) ? pstSlot->u64PromptReqID : 0u, pstRoot,
                                bHasErr, pcErrMsg, pstOut);
}

void bf_acp__handle_slot_rpc_response(dm_io bf_acp_slot_st *pstSlot,
                                      dm_in const dm_json_val_t *pstRoot, dm_in uint64 u64ID,
                                      dm_out bf_acp_update_ev_st *pstOut)
{
  const char *pcErrMsg = NULL;
  int64 i64ErrCode = 0;
  bool_t bHasErr = DM_FALSE;

  if (NULL == pstSlot)
  {
    return;
  }
  pstSlot->u64LastRxMonoMs = (uint64)bf_now_mono_ms();
  bf_acp__fill_ev_slot_ctx(pstSlot, pstOut);
  pcErrMsg = dm_json_str(pstRoot, "/error/message", NULL);
  i64ErrCode = dm_json_int(pstRoot, "/error/code", -999999);
  if ((NULL != pcErrMsg) || (-999999 != i64ErrCode))
  {
    bHasErr = DM_TRUE;
    if ((NULL == pcErrMsg) || ('\0' == pcErrMsg[0]))
    {
      pcErrMsg = "ACP JSON-RPC error";
    }
  }

  if ((u64ID == pstSlot->u64SessNewReqID) && (0u != u64ID))
  {
    bf_acp__handle_sess_open_resp(pstSlot, pstRoot, bHasErr, pcErrMsg);
  }
  else if (DM_TRUE ==
           bf_acp__async_try_consume_held_resp(
               pstSlot, u64ID, bHasErr, dm_json_str(pstRoot, "/result/stopReason", "end_turn")))
  {
    return;
  }
  else if ((u64ID == pstSlot->u64SteerReqID) && (0u != u64ID))
  {
    bf_acp__handle_steer_resp(pstSlot, pstRoot, bHasErr, pcErrMsg, pstOut);
  }
  else if (DM_TRUE == bf_acp__slot_has_prompt_req(pstSlot, u64ID))
  {
    if (DM_TRUE == bf_acp__is_codex_vendor(pstSlot->acVendor))
      bf_acp__codex_handle_turn_start_resp(pstSlot, pstRoot, bHasErr, pcErrMsg, pstOut);
    else
      bf_acp__handle_prompt_resp_id(pstSlot, u64ID, pstRoot, bHasErr, pcErrMsg, pstOut);
  }
}

static void bf_acp__parse_tool_call_update(dm_in const dm_json_val_t *pstRoot,
                                           dm_in const char *pcUpdateType,
                                           dm_io bf_acp_update_ev_st *pstOut)
{
  const char *pcSt = dm_json_str(pstRoot, "/params/update/status", "");
  const char *pcNormSt = (0 == strcmp(pcUpdateType, "tool_call")) ? "running" : "done";

  if ((0 == strcmp(pcSt, "completed")) || (0 == strcmp(pcSt, "done")) ||
      (0 == strcmp(pcSt, "success")))
  {
    pcNormSt = "done";
  }
  else if ((0 == strcmp(pcSt, "failed")) || (0 == strcmp(pcSt, "error")) ||
           (0 == strcmp(pcSt, "cancelled")))
  {
    pcNormSt = "error";
  }
  else if ((0 == strcmp(pcSt, "in_progress")) || (0 == strcmp(pcSt, "running")) ||
           (0 == strcmp(pcSt, "pending")))
  {
    pcNormSt = "running";
  }
  pstOut->eKind = BF_ACP_U_TOOL_CALL;
  bf_acp__copy_str(
      pstOut->acToolID, sizeof(pstOut->acToolID),
      bf_acp__json_str_pair(pstRoot, "/params/update/toolCallId", "/params/update/id", ""));
  bf_acp__copy_str(pstOut->acToolName, sizeof(pstOut->acToolName),
                   bf_acp__json_str_pair(pstRoot, "/params/update/title", "/params/update/name",
                                         dm_json_str(pstRoot, "/params/update/kind", "tool")));
  bf_acp__copy_str(pstOut->acToolStatus, sizeof(pstOut->acToolStatus), pcNormSt);
  bf_acp__copy_str(pstOut->acToolDetail, sizeof(pstOut->acToolDetail),
                   bf_acp__json_str_pair(
                       pstRoot, "/params/update/detail", "/params/update/content/0/content/text",
                       dm_json_str(pstRoot, "/params/update/locations/0/path", "")));
}

static bool_t bf_acp__is_handshake_replay_update(dm_in const char *pcType)
{
  if ((NULL == pcType) || ('\0' == pcType[0]))
  {
    return DM_FALSE;
  }
  if ((0 == strcmp(pcType, "agent_message_chunk")) ||
      (0 == strcmp(pcType, "agent_thought_chunk")) || (0 == strcmp(pcType, "user_message_chunk")) ||
      (0 == strcmp(pcType, "tool_call")) || (0 == strcmp(pcType, "tool_call_update")) ||
      (0 == strcmp(pcType, "usage_update")) || (0 == strcmp(pcType, "ACP_U_USAGE")) ||
      (0 == strcmp(pcType, "plan")) || (0 == strcmp(pcType, "plan_update")) ||
      (0 == strcmp(pcType, "ACP_U_PLAN")) || (0 == strcmp(pcType, "compaction_update")) ||
      (0 == strcmp(pcType, "ACP_U_COMPACTION")) || (0 == strcmp(pcType, "compaction_chunk")) ||
      (0 == strcmp(pcType, "ACP_U_COMPACTION_CHUNK")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf_acp__parse_config_option_update(dm_io bf_acp_slot_st *pstSlot,
                                               dm_in const dm_json_val_t *pstRoot,
                                               dm_out bf_acp_update_ev_st *pstOut)
{
  const char *pcM = dm_json_str(pstRoot, "/params/update/model", "");
  const char *pcE = dm_json_str(pstRoot, "/params/update/effort", "");
  const char *pcT = bf_acp__json_str_pair(pstRoot, "/params/update/serviceTier",
                                          "/params/update/service_tier", "");
  pstOut->eKind = BF_ACP_U_CONFIG;
  bf_acp__copy_str(pstOut->acModel, sizeof(pstOut->acModel), pcM);
  bf_acp__copy_str(pstOut->acEffort, sizeof(pstOut->acEffort), pcE);
  bf_acp__copy_str(pstOut->acServiceTier, sizeof(pstOut->acServiceTier), pcT);
  if (NULL != pstSlot)
  {
    if ('\0' != pcM[0])
      bf_acp__copy_str(pstSlot->acModel, sizeof(pstSlot->acModel), pcM);
    if ('\0' != pcE[0])
      bf_acp__copy_str(pstSlot->acEffort, sizeof(pstSlot->acEffort), pcE);
    if ('\0' != pcT[0])
      bf_acp__copy_str(pstSlot->acServiceTier, sizeof(pstSlot->acServiceTier), pcT);
  }
}

static void bf_acp__parse_compaction_update(dm_in const dm_json_val_t *pstRoot,
                                            dm_out bf_acp_update_ev_st *pstOut)
{
  const char *pcRawPhase =
      bf_acp__json_str_pair(pstRoot, "/params/update/phase", "/params/update/status", "start");
  const char *pcNormPhase = pcRawPhase;

  if ((0 == strcmp(pcRawPhase, "completed")) || (0 == strcmp(pcRawPhase, "end")) ||
      (0 == strcmp(pcRawPhase, "finished")) || (0 == strcmp(pcRawPhase, "success")))
  {
    pcNormPhase = "done";
  }
  pstOut->eKind = BF_ACP_U_COMPACTION;
  bf_acp__copy_str(pstOut->acCompactionPhase, sizeof(pstOut->acCompactionPhase), pcNormPhase);
  bf_acp__copy_str(pstOut->acCompactionMode, sizeof(pstOut->acCompactionMode),
                   dm_json_str(pstRoot, "/params/update/mode", "native"));
  pstOut->u64BeforeTokens = bf_acp__json_u64_pair(pstRoot, "/params/update/beforeTokens",
                                                  "/params/update/before_tokens", 0u);
  pstOut->u64AfterTokens = bf_acp__json_u64_pair(pstRoot, "/params/update/afterTokens",
                                                 "/params/update/after_tokens", 0u);
  bf_acp__copy_str(
      pstOut->acText, sizeof(pstOut->acText),
      bf_acp__json_str_pair(pstRoot, "/params/update/summary", "/params/update/text", ""));
}

static void bf_acp__emit_chunked_text_update(dm_io bf_acp_slot_st *pstSlot,
                                             dm_io bf_acp_update_ev_st *pstOut,
                                             dm_in const char *pcFull, dm_in bool_t bIsThought)
{
  const char *pcCur = (NULL != pcFull) ? pcFull : "";
  size_t uRem = strlen(pcCur);
  size_t uMaxSlice = sizeof(pstOut->acText) - 1u;
  bool_t bEmittedAny = DM_FALSE;

  if ((DM_FALSE == bIsThought) && (uRem > 0u) &&
      (DM_TRUE == bf_acp__steer_try_absorb_tail_chunk(pstSlot, pcCur)))
  {
    pstOut->acText[0] = '\0';
    pstOut->eKind = BF_ACP_U_UNKNOWN;
    return;
  }
  if ((DM_TRUE == bIsThought) && (uRem > 0u))
  {
    (void)bf_acp__steer_disarm_tail_absorb(pstSlot);
    bf_acp__steer_maybe_split_before_thought(pstSlot, pstOut);
  }
  if ((DM_FALSE == bIsThought) && (uRem > 0u))
    bf_acp__telemetry_stop_thinking(pstSlot);
  if ((DM_TRUE == bIsThought) && (NULL != pstSlot) && (pstSlot->uThinkingLen >= 8u) &&
      (NULL != pstSlot->pcThinkingBuf) && (uRem >= pstSlot->uThinkingLen) &&
      (0 == memcmp(pcCur, pstSlot->pcThinkingBuf, pstSlot->uThinkingLen)))
  {
    pcCur += pstSlot->uThinkingLen;
    uRem -= pstSlot->uThinkingLen;
    if (0u == uRem)
    {
      pstOut->acText[0] = '\0';
      pstOut->eKind = BF_ACP_U_UNKNOWN;
      return;
    }
  }
  if (0u == uRem)
  {
    pstOut->acText[0] = '\0';
    pstOut->eKind = (DM_FALSE == bIsThought)
                        ? BF_ACP_U_TEXT_CHUNK
                        : ((NULL == pstSlot) ? BF_ACP_U_THOUGHT_CHUNK : BF_ACP_U_UNKNOWN);
    if (BF_ACP_U_UNKNOWN != pstOut->eKind)
    {
      bf_acp__telemetry_on_stream_chunk(pstSlot, pstOut, pstOut->acText, bIsThought);
      bf_acp__dispatch_update_to_biz(pstSlot, pstOut);
      if (NULL != g_stAcpMgr.stHooks.pfOnUpdate)
        g_stAcpMgr.stHooks.pfOnUpdate(pstOut, g_stAcpMgr.stHooks.pvUser);
    }
    return;
  }
  while (uRem > 0u)
  {
    size_t uTake = bf_utf8_slice_len(pcCur, uRem, uMaxSlice);
    memcpy(pstOut->acText, pcCur, uTake);
    pstOut->acText[uTake] = '\0';
    pcCur += uTake;
    uRem -= uTake;
    if ((DM_TRUE == bIsThought) && (NULL != pstSlot) &&
        (DM_FALSE ==
         bf_acp__telemetry_ingest_thought(pstSlot, pstOut->acText, sizeof(pstOut->acText))))
      continue;
    pstOut->eKind = (DM_TRUE == bIsThought) ? BF_ACP_U_THOUGHT_CHUNK : BF_ACP_U_TEXT_CHUNK;
    if ((NULL != pstSlot) && (DM_FALSE == pstSlot->bSilentRetireTurn) &&
        (DM_TRUE == bf_acp__async_on_unsolicited_ev(pstSlot, pstOut)))
    {
      bEmittedAny = DM_TRUE;
      continue;
    }
    bf_acp__telemetry_on_stream_chunk(pstSlot, pstOut, pstOut->acText, bIsThought);
    bf_acp__dispatch_update_to_biz(pstSlot, pstOut);
    if (DM_TRUE == bIsThought)
      bf_acp__runner_on_thought_chunk(pstSlot, pstOut->acText);
    else
      bf_acp__runner_on_text_chunk(pstSlot, pstOut->acText);
    if (NULL != g_stAcpMgr.stHooks.pfOnUpdate)
      g_stAcpMgr.stHooks.pfOnUpdate(pstOut, g_stAcpMgr.stHooks.pvUser);
    bEmittedAny = DM_TRUE;
  }
  if (DM_FALSE == bEmittedAny)
    pstOut->eKind = BF_ACP_U_UNKNOWN;
}

static bool_t bf_acp__is_idle_turn_replay_update(dm_in const char *pcType)
{
  if ((NULL == pcType) || ('\0' == pcType[0]))
  {
    return DM_FALSE;
  }
  if ((0 == strcmp(pcType, "agent_message_chunk")) ||
      (0 == strcmp(pcType, "agent_thought_chunk")) || (0 == strcmp(pcType, "user_message_chunk")) ||
      (0 == strcmp(pcType, "tool_call")) || (0 == strcmp(pcType, "tool_call_update")) ||
      (0 == strcmp(pcType, "plan")) || (0 == strcmp(pcType, "plan_update")) ||
      (0 == strcmp(pcType, "ACP_U_PLAN")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_acp__proto_proc_is_sess_loading(dm_in const bf_acp_slot_st *pstSlot,
                                                 dm_in const char *pcSessID)
{
  const bf_acp_proc_st *pstProc = NULL;
  uint32 u32I = 0u;
  const char *pcCheck = NULL;

  if (NULL == pstSlot)
  {
    return DM_FALSE;
  }
  if (DM_TRUE == pstSlot->bSessionLoading)
  {
    return DM_TRUE;
  }
  pstProc = bf_acp__slot_proc(pstSlot);
  if (NULL == pstProc)
  {
    return DM_FALSE;
  }
  pcCheck = ((NULL != pcSessID) && ('\0' != pcSessID[0])) ? pcSessID : pstSlot->acNativeSessID;
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstO = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE != pstO->bUsed) || (DM_TRUE != pstO->bSessionLoading) ||
        (pstO->u32ProcID != pstProc->u32ProcID) || (pstO->u32ProcGen != pstProc->u32Gen))
    {
      continue;
    }
    if ((NULL == pcCheck) || ('\0' == pcCheck[0]) ||
        (0 == strcmp(pstO->acWantedResumeSessID, pcCheck)) ||
        (0 == strcmp(pstO->acNativeSessID, pcCheck)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

int bf_acp__decode_parsed_update(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot,
                                 dm_out bf_acp_update_ev_st *pstOut)
{
  const char *pcUpdateType = NULL;
  const char *pcSid = NULL;
  bool_t bLoadingFence = DM_FALSE;

  bf_acp__fill_ev_slot_ctx(pstSlot, pstOut);
  if (NULL != pstSlot)
    pstSlot->u64LastRxMonoMs = (uint64)bf_now_mono_ms();
  pcUpdateType =
      bf_acp__json_str_pair(pstRoot, "/params/update/sessionUpdate", "/params/update/type", NULL);
  if (NULL == pcUpdateType)
  {
    pcUpdateType = dm_json_str(pstRoot, "/params/type", "");
  }
  pcSid = bf_acp__json_str_pair(pstRoot, "/params/sessionId", "/params/update/sessionId", "");
  if ('\0' != pcSid[0])
  {
    bf_acp__copy_str(pstOut->acSessionID, sizeof(pstOut->acSessionID), pcSid);
  }
  bLoadingFence = bf_acp__proto_proc_is_sess_loading(pstSlot, pcSid);
  /* BF-639 Layer 2+3: 槽位加载中/非 READY 或进程级同 sessionId 加载中 -> 除 usage_update 外严格丢弃
   */
  if ((NULL != pstSlot) && ((DM_TRUE == bLoadingFence) || (BF_ACP_ST_READY != pstSlot->eState)) &&
      (DM_TRUE == bf_acp__is_handshake_replay_update(pcUpdateType)))
  {
    if ((0 == strcmp(pcUpdateType, "usage_update")) || (0 == strcmp(pcUpdateType, "ACP_U_USAGE")))
      bf_acp__telemetry_on_handshake_usage(pstSlot, pstRoot);
    pstOut->eKind = BF_ACP_U_UNKNOWN;
    return DM_OK;
  }
  /* BF-639 Layer 3: READY 但无活跃轮次（且非异步子体/静默退休）时丢弃迟到/回放正文与工具块 */
  if ((NULL != pstSlot) && (0u == pstSlot->u32ActiveTurns) && (pstSlot->i64ActiveTurnID <= 0) &&
      (DM_FALSE == pstSlot->bAsyncSubagentArmed) && (DM_FALSE == pstSlot->bAsyncStreamActive) &&
      (DM_FALSE == pstSlot->bSilentRetireTurn) &&
      (DM_TRUE == bf_acp__is_idle_turn_replay_update(pcUpdateType)))
  {
    pstOut->eKind = BF_ACP_U_UNKNOWN;
    return DM_OK;
  }

  if ((0 == strcmp(pcUpdateType, "usage_update")) || (0 == strcmp(pcUpdateType, "ACP_U_USAGE")))
  {
    bf_acp__parse_usage_update(pstSlot, pstRoot, pstOut);
  }
  else if ((0 == strcmp(pcUpdateType, "compaction_update")) ||
           (0 == strcmp(pcUpdateType, "ACP_U_COMPACTION")))
  {
    bf_acp__parse_compaction_update(pstRoot, pstOut);
  }
  else if ((0 == strcmp(pcUpdateType, "compaction_chunk")) ||
           (0 == strcmp(pcUpdateType, "ACP_U_COMPACTION_CHUNK")))
  {
    pstOut->eKind = BF_ACP_U_COMPACTION_CHUNK;
    bf_acp__copy_str(pstOut->acCompactionPhase, sizeof(pstOut->acCompactionPhase), "chunk");
    bf_acp__copy_str(
        pstOut->acText, sizeof(pstOut->acText),
        bf_acp__json_str_pair(pstRoot, "/params/update/delta", "/params/update/text", ""));
  }
  else if ((0 == strcmp(pcUpdateType, "notice")) || (0 == strcmp(pcUpdateType, "ACP_U_NOTICE")))
  {
    pstOut->eKind = BF_ACP_U_NOTICE;
    bf_acp__copy_str(pstOut->acLevel, sizeof(pstOut->acLevel),
                     dm_json_str(pstRoot, "/params/update/level", "warn"));
    bf_acp__copy_str(pstOut->acCode, sizeof(pstOut->acCode),
                     dm_json_str(pstRoot, "/params/update/code", ""));
    bf_acp__copy_str(
        pstOut->acText, sizeof(pstOut->acText),
        bf_acp__json_str_pair(pstRoot, "/params/update/message", "/params/update/text", ""));
  }
  else if ((0 == strcmp(pcUpdateType, "plan")) || (0 == strcmp(pcUpdateType, "plan_update")) ||
           (0 == strcmp(pcUpdateType, "ACP_U_PLAN")))
  {
    pstOut->eKind = BF_ACP_U_PLAN;
    bf_acp__parse_plan_json(pstRoot, pstOut);
  }
  else if ((0 == strcmp(pcUpdateType, "available_commands_update")) ||
           (0 == strcmp(pcUpdateType, "ACP_U_COMMANDS")))
  {
    pstOut->eKind = BF_ACP_U_COMMANDS;
    bf_acp__parse_commands(pstRoot, pstSlot, pstOut);
  }
  else if ((0 == strcmp(pcUpdateType, "current_mode_update")) ||
           (0 == strcmp(pcUpdateType, "ACP_U_MODE")))
  {
    const char *pcRawMode =
        bf_acp__json_str_pair(pstRoot, "/params/update/currentModeId", "/params/update/mode", "");
    bf_acp__apply_mode_update(pstSlot, bf_acp__map_perm_mode_from_acp(pstOut->acVendor, pcRawMode),
                              pstOut);
  }
  else if ((0 == strcmp(pcUpdateType, "config_option_update")) ||
           (0 == strcmp(pcUpdateType, "ACP_U_CONFIG")))
  {
    bf_acp__parse_config_option_update(pstSlot, pstRoot, pstOut);
  }
  else if (0 == strcmp(pcUpdateType, "agent_message_chunk"))
  {
    bf_acp__emit_chunked_text_update(
        pstSlot, pstOut,
        bf_acp__json_str_pair(pstRoot, "/params/update/content/text", "/params/update/text", ""),
        DM_FALSE);
    return DM_OK;
  }
  else if (0 == strcmp(pcUpdateType, "agent_thought_chunk"))
  {
    bf_acp__emit_chunked_text_update(
        pstSlot, pstOut,
        bf_acp__json_str_pair(pstRoot, "/params/update/content/text", "/params/update/text", ""),
        DM_TRUE);
    return DM_OK;
  }
  else if ((0 == strcmp(pcUpdateType, "tool_call")) ||
           (0 == strcmp(pcUpdateType, "tool_call_update")))
  {
    (void)bf_acp__steer_disarm_tail_absorb(pstSlot);
    if ((0 == strcmp(pcUpdateType, "tool_call")) && (NULL != pstSlot))
      pstSlot->u32ToolCallsThisTurn++;
    bf_acp__parse_tool_call_update(pstRoot, pcUpdateType, pstOut);
    bf_acp__async_on_tool_observe(pstSlot, pstOut->i64ConvID, pstOut->acToolName);
    if ((NULL != pstSlot) && (DM_FALSE == pstSlot->bSilentRetireTurn) &&
        (DM_TRUE == bf_acp__async_on_unsolicited_ev(pstSlot, pstOut)))
      return DM_OK;
    bf_acp__telemetry_on_tool_call(pstSlot, pstOut);
  }

  if (BF_ACP_U_UNKNOWN != pstOut->eKind)
  {
    bf_acp__dispatch_update_to_biz(pstSlot, pstOut);
    if (BF_ACP_U_TEXT_CHUNK == pstOut->eKind)
      bf_acp__runner_on_text_chunk(pstSlot, pstOut->acText);
    else if (BF_ACP_U_THOUGHT_CHUNK == pstOut->eKind)
      bf_acp__runner_on_thought_chunk(pstSlot, pstOut->acText);
    else if (BF_ACP_U_TOOL_CALL == pstOut->eKind)
      bf_acp__runner_on_tool_call(pstSlot, pstOut);
    if (NULL != g_stAcpMgr.stHooks.pfOnUpdate)
      g_stAcpMgr.stHooks.pfOnUpdate(pstOut, g_stAcpMgr.stHooks.pvUser);
    if ((BF_ACP_U_NOTICE == pstOut->eKind) &&
        ((0 == strcmp(pstOut->acLevel, "error")) || ('\0' != pstOut->acCode[0])))
      bf_acp__watchdog_on_slot_notice(pstSlot, pstOut->acCode, pstOut->acText);
  }
  return DM_OK;
}

int bf_acp_decode_update_line(dm_in uint32 u32SlotID, dm_in const char *pcLine, dm_in size_t uLen,
                              dm_out bf_acp_update_ev_st *pstOut)
{
  bf_acp_slot_st *pstSlot = NULL;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcMethod = NULL;
  uint64 u64ID = 0u;
  int iErr = DM_OK;

  if ((NULL == pcLine) || (0u == uLen) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  pstSlot = bf_acp__slot_by_id(u32SlotID);
  bf_acp__fill_ev_slot_ctx(pstSlot, pstOut);
  bf_acp__trace_record(pstOut->i64TurnID, "rx", pcLine, uLen);

  pstDoc = dm_json_read(pcLine, uLen, BF_ACP_RX_LINE_MAX, &iErr);
  if (NULL == pstDoc)
  {
    if (NULL != pstSlot)
      bf_acp__watchdog_on_proc_non_json(bf_acp__slot_proc(pstSlot), pcLine);
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  u64ID = dm_json_u64(pstRoot, "/id", 0u);
  pcMethod = dm_json_str(pstRoot, "/method", NULL);

  if ((NULL == pcMethod) && (u64ID > 0u))
  {
    bf_acp__handle_slot_rpc_response(pstSlot, pstRoot, u64ID, pstOut);
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  if (NULL != pcMethod)
  {
    int64 i64ReqID = dm_json_int(pstRoot, "/id", -1);
    const char *pcStrID = (i64ReqID < 0) ? dm_json_str(pstRoot, "/id", NULL) : NULL;
    if ((i64ReqID >= 0) || (NULL != pcStrID))
    {
      bf_acp__handle_agent_request(pstSlot, pstRoot, i64ReqID, pcStrID, pcMethod);
      dm_json_doc_free(pstDoc);
      return DM_OK;
    }
  }
  if ((NULL == pcMethod) ||
      (DM_FALSE == bf_acp__codex_handle_notification(pstSlot, pstRoot, pcMethod, pstOut)))
    (void)bf_acp__decode_parsed_update(pstSlot, pstRoot, pstOut);
  dm_json_doc_free(pstDoc);
  return DM_OK;
}
