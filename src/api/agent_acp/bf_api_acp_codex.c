/**
 ******************************************************************************
 * @file    bf_api_acp_codex.c
 * @brief   BF-400 OpenAI Codex 原生 `codex app-server` JSON-RPC v2 协议适配器：
 *          - 握手：initialize + initialized；
 *          - 模型探测：model/list → catalog_runtime_models_set + thoughts；
 *          - 会话管理：thread/start 与 thread/resume（透传内置 HTTP MCP 注入）；
 *          - 轮次执行与取消：turn/start 与 turn/interrupt；
 *          - 流式遥测与完结：item/agentMessage/delta、item/reasoning/summaryTextDelta、
 *            item/started|completed、thread/tokenUsage/updated、turn/plan/updated、
 *            turn/completed 与 error。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.codex"

#include "bf_api_acp_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/json.h>

#include <stdio.h>
#include <string.h>

bool_t bf_acp__is_codex_vendor(dm_in const char *pcVendor)
{
  return ((NULL != pcVendor) && (0 == strcmp(pcVendor, "codex"))) ? DM_TRUE : DM_FALSE;
}

bool_t bf_acp__codex_is_approval_method(dm_in const char *pcMethod)
{
  if ((NULL == pcMethod) || ('\0' == pcMethod[0]))
  {
    return DM_FALSE;
  }
  return ((0 == strcmp(pcMethod, "item/commandExecution/requestApproval")) ||
          (0 == strcmp(pcMethod, "item/fileChange/requestApproval")) ||
          (0 == strcmp(pcMethod, "item/permissions/requestApproval")))
             ? DM_TRUE
             : DM_FALSE;
}

static const char *bf_acp__codex_approval_policy(dm_in const bf_acp_slot_st *pstSlot)
{
  if ((NULL == pstSlot) || (DM_TRUE == pstSlot->bSkipPerms))
  {
    return "never";
  }
  if (0 == strcmp(pstSlot->acPermMode, "autoEdit"))
  {
    return "on-request";
  }
  return "untrusted";
}

static const char *bf_acp__codex_sandbox_mode(dm_in const bf_acp_slot_st *pstSlot)
{
  if ((NULL != pstSlot) && (DM_TRUE == pstSlot->bSkipPerms))
  {
    return "danger-full-access";
  }
  return "workspace-write";
}

/* ========================================================================== */
/* 握手（initialize + initialized）                                            */
/* ========================================================================== */

int bf_acp__codex_send_initialize(dm_io bf_acp_proc_st *pstProc)
{
  char acReq[320];
  int iN = 0;

  if (NULL == pstProc)
  {
    return DM_INVALID;
  }
  pstProc->u64InitReqID = g_stAcpMgr.u64NextRpcID++;
  iN = snprintf(acReq, sizeof(acReq),
                "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"initialize\",\"params\":{"
                "\"clientInfo\":{\"name\":\"botflow\",\"version\":\"3.1.0\"},"
                "\"capabilities\":{\"experimentalApi\":true}}}",
                (unsigned long long)pstProc->u64InitReqID);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acReq)))
  {
    return DM_OVERFLOW;
  }
  return bf_acp__proc_send_line(pstProc, 0, acReq, (size_t)iN);
}

void bf_acp__codex_send_initialized(dm_io bf_acp_proc_st *pstProc)
{
  static const char s_acNotif[] = "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\"}";

  if (NULL == pstProc)
  {
    return;
  }
  (void)bf_acp__proc_send_line(pstProc, 0, s_acNotif, sizeof(s_acNotif) - 1u);
}

/* ========================================================================== */
/* 会话开启与恢复（thread/start / thread/resume）                              */
/* ========================================================================== */

static int bf_acp__codex_append_mcp_config(dm_io char **ppcBuf, dm_io size_t *puLen,
                                           dm_io size_t *puCap, dm_in const bf_acp_slot_st *pstSlot,
                                           dm_in uint16 u16McpPort)
{
  char acUrl[96];
  char acBearer[160];
  char *pcInner = NULL;
  size_t uInnerLen = 0u;
  size_t uInnerCap = 0u;
  uint32 u32Emitted = 0u;
  int iRc = DM_OK;

  if (NULL == pstSlot)
  {
    return DM_OK;
  }
  if ((u16McpPort > 0u) && ('\0' != pstSlot->acMcpToken[0]))
  {
    (void)snprintf(acUrl, sizeof(acUrl), "http://127.0.0.1:%u/mcp", (unsigned)u16McpPort);
    (void)snprintf(acBearer, sizeof(acBearer), "Bearer %s", pstSlot->acMcpToken);
    iRc = bf_acp__sb_append_cstr(&pcInner, &uInnerLen, &uInnerCap, "\"botflow\":{\"url\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcInner, &uInnerLen, &uInnerCap, acUrl);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(&pcInner, &uInnerLen, &uInnerCap,
                                   ",\"http_headers\":{\"Authorization\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcInner, &uInnerLen, &uInnerCap, acBearer);
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcInner, &uInnerLen, &uInnerCap, "}}");
      u32Emitted = 1u;
    }
    dm_crypto_zero(acBearer, sizeof(acBearer));
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__append_ext_mcp_codex(&pcInner, &uInnerLen, &uInnerCap, pstSlot, &u32Emitted);
    if (DM_OK != iRc)
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "CODEX_MCP_BIND_DENIED",
                                    .i64BotID = pstSlot->i64BotID,
                                    .u32SlotID = pstSlot->u32SlotID}),
                  "role=%lld rc=%d", (long long)pstSlot->i64RoleID, iRc);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__mcp_profile_append_codex_thread_disables(&pcInner, &uInnerLen, &uInnerCap,
                                                           pstSlot, &u32Emitted);
  }
  if ((DM_OK == iRc) && (u32Emitted > 0u) && (NULL != pcInner))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"config\":{\"mcp_servers\":{");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, pcInner, uInnerLen);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}}");
  }
  if (NULL != pcInner)
  {
    dm_crypto_zero(pcInner, uInnerCap);
    dm_free_tag(pcInner);
  }
  return iRc;
}

static int bf_acp__codex_append_thread_params(dm_io char **ppcBuf, dm_io size_t *puLen,
                                              dm_io size_t *puCap, dm_io bf_acp_slot_st *pstSlot,
                                              dm_in uint16 u16McpPort, dm_in bool_t bNeedComma)
{
  int iRc = DM_OK;

  if (DM_TRUE == bNeedComma)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "\"cwd\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSlot->acCwd);
  }
  if ((DM_OK == iRc) && ('\0' != pstSlot->acModel[0]))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"model\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSlot->acModel);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"approvalPolicy\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, bf_acp__codex_approval_policy(pstSlot));
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"sandbox\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, bf_acp__codex_sandbox_mode(pstSlot));
  }
  if ((DM_OK == iRc) && ('\0' != pstSlot->acServiceTier[0]) &&
      (0 != strcmp(pstSlot->acServiceTier, "default")))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"serviceTier\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSlot->acServiceTier);
    }
  }
  if ((DM_OK == iRc) && (pstSlot->u32ExtraDirCount > 0u))
  {
    uint32 u32I = 0u;
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"extraDirs\":[");
    for (u32I = 0u;
         (DM_OK == iRc) && (u32I < pstSlot->u32ExtraDirCount) && (u32I < BF_ACP_EXTRA_DIRS_MAX);
         u32I++)
    {
      if (u32I > 0u)
      {
        iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
      }
      if (DM_OK == iRc)
      {
        iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSlot->aacExtraDirs[u32I]);
      }
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "]");
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__codex_append_mcp_config(ppcBuf, puLen, puCap, pstSlot, u16McpPort);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__guard_append_codex_dev_instructions(ppcBuf, puLen, puCap, pstSlot);
  }
  return iRc;
}

int bf_acp__codex_send_thread_start(dm_io bf_acp_slot_st *pstSlot)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[128];
  uint16 u16McpPort = 0u;
  int iRc = DM_OK;

  if (NULL == pstSlot)
  {
    return DM_INVALID;
  }
  u16McpPort = bf_acp__prepare_builtin_mcp(pstSlot);
  pstSlot->u64SessNewReqID = g_stAcpMgr.u64NextRpcID++;
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"thread/start\",\"params\":{",
                 (unsigned long long)pstSlot->u64SessNewReqID);
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iRc)
  {
    iRc = bf_acp__codex_append_thread_params(&pcBuf, &uLen, &uCap, pstSlot, u16McpPort, DM_FALSE);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
  }
  if (NULL != pcBuf)
  {
    dm_crypto_zero(pcBuf, uCap);
    dm_free_tag(pcBuf);
  }
  return iRc;
}

int bf_acp__codex_send_thread_resume(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcThreadID)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[160];
  uint16 u16McpPort = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (NULL == pcThreadID) || ('\0' == pcThreadID[0]))
  {
    return DM_INVALID;
  }
  u16McpPort = bf_acp__prepare_builtin_mcp(pstSlot);
  pstSlot->u64SessNewReqID = g_stAcpMgr.u64NextRpcID++;
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"thread/resume\",\"params\":{\"threadId\":",
      (unsigned long long)pstSlot->u64SessNewReqID);
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcThreadID);
  }
  if (DM_OK == iRc)
  {
    /* DEFECT-V1-CODEX-RESUME-HANG: 跳过已弃用的全历史 turns 内联回灌，避免超长单行爆帧与耗时卡死 */
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"excludeTurns\":true");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__codex_append_thread_params(&pcBuf, &uLen, &uCap, pstSlot, u16McpPort, DM_TRUE);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
  }
  if (NULL != pcBuf)
  {
    dm_crypto_zero(pcBuf, uCap);
    dm_free_tag(pcBuf);
  }
  return iRc;
}

int bf_acp__codex_send_thread_unsubscribe(dm_io bf_acp_proc_st *pstProc,
                                          dm_in const char *pcThreadID)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[160];
  uint64 u64ReqID = 0u;
  int iRc = DM_OK;

  if ((NULL == pstProc) || (NULL == pcThreadID) || ('\0' == pcThreadID[0]))
  {
    return DM_INVALID;
  }
  u64ReqID = g_stAcpMgr.u64NextRpcID++;
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"thread/"
                 "unsubscribe\",\"params\":{\"threadId\":",
                 (unsigned long long)u64ReqID);
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcThreadID);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf))
  {
    iRc = bf_acp__proc_send_line(pstProc, 0, pcBuf, uLen);
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
  return iRc;
}

/* ========================================================================== */
/* 轮次执行与中断（turn/start / turn/interrupt）                               */
/* ========================================================================== */

int bf_acp__codex_append_input_images(dm_in const bf_acp_attach_item_st *pastAtts,
                                      dm_in uint32 u32AttCount, dm_in bool_t bNeedLeadingComma,
                                      dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                      dm_out uint32 *pu32ImgSent)
{
  uint32 u32I = 0u;
  uint32 u32Emitted = 0u;
  int iRc = DM_OK;

  if (NULL != pu32ImgSent)
  {
    *pu32ImgSent = 0u;
  }
  if ((NULL == pastAtts) || (0u == u32AttCount))
  {
    return DM_OK;
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32AttCount); u32I++)
  {
    const bf_acp_attach_item_st *pstA = &pastAtts[u32I];
    dm_fs_st stFs;
    bool_t bRegular = DM_FALSE;
    if ((0 != strncmp(pstA->acMimeType, "image/", 6u)) || ('\0' == pstA->acPath[0]))
    {
      continue;
    }
    memset(&stFs, 0, sizeof(stFs));
    if (0 == dm_fs_stat(NULL, &stFs, pstA->acPath, NULL))
    {
      const dm_stat_st *pstSt = dm_fs_get_statbuf(&stFs);
      if ((NULL != pstSt) && (0100000u == ((uint64)pstSt->st_mode & 0170000u)))
      {
        bRegular = DM_TRUE;
      }
    }
    dm_fs_req_cleanup(&stFs);
    if (DM_TRUE != bRegular)
    {
      continue;
    }
    if ((DM_TRUE == bNeedLeadingComma) || (u32Emitted > 0u))
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "{\"type\":\"localImage\",\"path\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstA->acPath);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
      u32Emitted++;
    }
  }
  if (NULL != pu32ImgSent)
  {
    *pu32ImgSent = u32Emitted;
  }
  return iRc;
}

int bf_acp__codex_append_turn_tail(dm_in const bf_acp_slot_st *pstSlot, dm_io char **ppcBuf,
                                   dm_io size_t *puLen, dm_io size_t *puCap)
{
  int iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "]");

  if ((DM_OK == iRc) && ('\0' != pstSlot->acCwd[0]))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"cwd\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSlot->acCwd);
    }
  }
  if ((DM_OK == iRc) && ('\0' != pstSlot->acModel[0]))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"model\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSlot->acModel);
    }
  }
  if ((DM_OK == iRc) && ('\0' != pstSlot->acEffort[0]) &&
      (0 != strcmp(pstSlot->acEffort, "default")))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"effort\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSlot->acEffort);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"approvalPolicy\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, bf_acp__codex_approval_policy(pstSlot));
  }
  if ((DM_OK == iRc) && ('\0' != pstSlot->acServiceTier[0]) &&
      (0 != strcmp(pstSlot->acServiceTier, "default")))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"serviceTier\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pstSlot->acServiceTier);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}}");
  }
  return iRc;
}

int bf_acp__codex_send_turn_interrupt(dm_io bf_acp_slot_st *pstSlot)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[160];
  uint64 u64ReqID = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || ('\0' == pstSlot->acNativeSessID[0]))
  {
    return DM_INVALID;
  }
  if ('\0' == pstSlot->acActiveCodexTurnID[0])
  {
    /* turn/start 尚未回传 turnId，留待 turn/start 响应到达后补发 interrupt */
    return DM_OK;
  }
  u64ReqID = g_stAcpMgr.u64NextRpcID++;
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"turn/interrupt\",\"params\":{\"threadId\":",
      (unsigned long long)u64ReqID);
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->acNativeSessID);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"turnId\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstSlot->acActiveCodexTurnID);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__send_line(pstSlot, pcBuf, uLen);
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
  return iRc;
}

void bf_acp__codex_handle_turn_start_resp(dm_io bf_acp_slot_st *pstSlot,
                                          dm_in const dm_json_val_t *pstRoot, dm_in bool_t bHasErr,
                                          dm_in const char *pcErrMsg,
                                          dm_io bf_acp_update_ev_st *pstOut)
{
  const char *pcTurnID = NULL;

  if (NULL == pstSlot)
  {
    return;
  }
  if (DM_TRUE == bHasErr)
  {
    pstSlot->acActiveCodexTurnID[0] = '\0';
    bf_acp__handle_prompt_resp(pstSlot, pstRoot, DM_TRUE, pcErrMsg, pstOut);
    return;
  }
  pcTurnID = dm_json_str(pstRoot, "/result/turn/id", "");
  if (('\0' == pcTurnID[0]) && (NULL != dm_json_str(pstRoot, "/result/stopReason", NULL)))
  {
    bf_acp__handle_prompt_resp(pstSlot, pstRoot, DM_FALSE, pcErrMsg, pstOut);
    return;
  }
  bf_acp__copy_str(pstSlot->acActiveCodexTurnID, sizeof(pstSlot->acActiveCodexTurnID), pcTurnID);
  (void)bf_acp__slot_remove_prompt_req(pstSlot, pstSlot->u64PromptReqID);
  if ((DM_TRUE == pstSlot->bCancellingTurn) && ('\0' != pstSlot->acActiveCodexTurnID[0]))
  {
    (void)bf_acp__codex_send_turn_interrupt(pstSlot);
  }
  else if ('\0' != pstSlot->acActiveCodexTurnID[0])
  {
    bf_acp__codex_flush_pending_steer(pstSlot);
  }
}

/* ========================================================================== */
/* model/list 响应解析 → M6 运行时模型与思考档位目录                           */
/* ========================================================================== */

bool_t bf_acp__codex_ingest_model_list(dm_in const dm_json_val_t *pstRoot)
{
  bf_cat_runtime_model_st *pastModels = NULL;
  bf_cat_runtime_thoughts_st stTh;
  char acDefModel[128];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bGotTh = DM_FALSE;

  if (NULL == pstRoot)
  {
    return DM_FALSE;
  }
  pastModels = (bf_cat_runtime_model_st *)dm_calloc_tag(BF_CAT_RUNTIME_MODELS_MAX,
                                                        sizeof(*pastModels), DM_MEM_TAG_SCENARIO);
  if (NULL == pastModels)
  {
    return DM_FALSE;
  }
  memset(&stTh, 0, sizeof(stTh));
  acDefModel[0] = '\0';

  for (u32I = 0u; (u32I < 64u) && (u32Cnt < BF_CAT_RUNTIME_MODELS_MAX); u32I++)
  {
    char acPtr[128];
    const char *pcID = NULL;
    const char *pcDisp = NULL;
    bool_t bHidden = DM_FALSE;
    bool_t bDef = DM_FALSE;

    (void)snprintf(acPtr, sizeof(acPtr), "/result/data/%u/id", (unsigned)u32I);
    pcID = dm_json_str(pstRoot, acPtr, NULL);
    if ((NULL == pcID) || ('\0' == pcID[0]))
    {
      (void)snprintf(acPtr, sizeof(acPtr), "/result/data/%u/model", (unsigned)u32I);
      pcID = dm_json_str(pstRoot, acPtr, NULL);
    }
    if ((NULL == pcID) || ('\0' == pcID[0]))
    {
      break;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/result/data/%u/hidden", (unsigned)u32I);
    bHidden = dm_json_bool(pstRoot, acPtr, DM_FALSE);
    if (DM_TRUE == bHidden)
    {
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/result/data/%u/displayName", (unsigned)u32I);
    pcDisp = dm_json_str(pstRoot, acPtr, pcID);
    (void)snprintf(acPtr, sizeof(acPtr), "/result/data/%u/isDefault", (unsigned)u32I);
    bDef = dm_json_bool(pstRoot, acPtr, DM_FALSE);

    bf_acp__copy_str(pastModels[u32Cnt].acModelID, sizeof(pastModels[u32Cnt].acModelID), pcID);
    bf_acp__copy_str(pastModels[u32Cnt].acDisplayName, sizeof(pastModels[u32Cnt].acDisplayName),
                     pcDisp);
    {
      uint64 u64Win = 0u;
      (void)snprintf(acPtr, sizeof(acPtr), "/result/data/%u/contextWindow", (unsigned)u32I);
      u64Win = dm_json_u64(pstRoot, acPtr, 0u);
      if (0u == u64Win)
      {
        (void)snprintf(acPtr, sizeof(acPtr), "/result/data/%u/maxContextTokens", (unsigned)u32I);
        u64Win = dm_json_u64(pstRoot, acPtr, 0u);
      }
      if (0u == u64Win)
      {
        (void)snprintf(acPtr, sizeof(acPtr), "/result/data/%u/inputTokenLimit", (unsigned)u32I);
        u64Win = dm_json_u64(pstRoot, acPtr, 0u);
      }
      pastModels[u32Cnt].u32ContextWindow =
          (u64Win > 0u) ? (uint32)u64Win : catalog_resolve_context_window("codex", pcID);
    }
    if ((DM_TRUE == bDef) || ('\0' == acDefModel[0]))
    {
      bf_acp__copy_str(acDefModel, sizeof(acDefModel), pcID);
    }
    if ((DM_FALSE == bGotTh) || (DM_TRUE == bDef))
    {
      uint32 u32E = 0u;
      const char *pcDefEff = NULL;
      memset(&stTh, 0, sizeof(stTh));
      (void)snprintf(acPtr, sizeof(acPtr), "/result/data/%u/defaultReasoningEffort",
                     (unsigned)u32I);
      pcDefEff = dm_json_str(pstRoot, acPtr, "");
      bf_acp__copy_str(stTh.acCurrent, sizeof(stTh.acCurrent), pcDefEff);
      for (u32E = 0u; (u32E < 16u) && (stTh.u32Count < BF_CAT_RUNTIME_THOUGHTS_MAX); u32E++)
      {
        const char *pcEff = NULL;
        (void)snprintf(acPtr, sizeof(acPtr),
                       "/result/data/%u/supportedReasoningEfforts/%u/reasoningEffort",
                       (unsigned)u32I, (unsigned)u32E);
        pcEff = dm_json_str(pstRoot, acPtr, NULL);
        if ((NULL == pcEff) || ('\0' == pcEff[0]))
        {
          break;
        }
        bf_acp__copy_str(stTh.aacLevels[stTh.u32Count], sizeof(stTh.aacLevels[0]), pcEff);
        stTh.u32Count++;
      }
      if (stTh.u32Count > 0u)
      {
        bGotTh = DM_TRUE;
      }
    }
    u32Cnt++;
  }

  if (u32Cnt > 0u)
  {
    (void)catalog_runtime_models_set("codex", acDefModel, pastModels, u32Cnt);
    if (DM_TRUE == bGotTh)
    {
      (void)catalog_runtime_thoughts_set("codex", &stTh);
    }
  }
  dm_free_tag(pastModels);
  return (u32Cnt > 0u) ? DM_TRUE : DM_FALSE;
}

/* ========================================================================== */
/* Codex app-server 流式通知与完结解码                                         */
/* ========================================================================== */

static void bf_acp__codex_parse_item_ev(dm_in const dm_json_val_t *pstRoot, dm_in bool_t bCompleted,
                                        dm_io bf_acp_update_ev_st *pstOut)
{
  const char *pcType = dm_json_str(pstRoot, "/params/item/type", "");
  const char *pcID = dm_json_str(pstRoot, "/params/item/id", "");
  const char *pcRawSt = dm_json_str(pstRoot, "/params/item/status", "");
  const char *pcNormSt = (DM_TRUE == bCompleted) ? "done" : "running";

  if ((0 == strcmp(pcRawSt, "failed")) || (0 == strcmp(pcRawSt, "declined")))
  {
    pcNormSt = "error";
  }
  else if (0 == strcmp(pcRawSt, "inProgress"))
  {
    pcNormSt = "running";
  }

  if (0 == strcmp(pcType, "commandExecution"))
  {
    pstOut->eKind = BF_ACP_U_TOOL_CALL;
    bf_acp__copy_str(pstOut->acToolID, sizeof(pstOut->acToolID), pcID);
    bf_acp__copy_str(pstOut->acToolName, sizeof(pstOut->acToolName), "commandExecution");
    bf_acp__copy_str(pstOut->acToolStatus, sizeof(pstOut->acToolStatus), pcNormSt);
    bf_acp__copy_str(pstOut->acToolDetail, sizeof(pstOut->acToolDetail),
                     dm_json_str(pstRoot, "/params/item/command", ""));
  }
  else if (0 == strcmp(pcType, "fileChange"))
  {
    pstOut->eKind = BF_ACP_U_TOOL_CALL;
    bf_acp__copy_str(pstOut->acToolID, sizeof(pstOut->acToolID), pcID);
    bf_acp__copy_str(pstOut->acToolName, sizeof(pstOut->acToolName), "fileChange");
    bf_acp__copy_str(pstOut->acToolStatus, sizeof(pstOut->acToolStatus), pcNormSt);
    bf_acp__copy_str(pstOut->acToolDetail, sizeof(pstOut->acToolDetail),
                     dm_json_str(pstRoot, "/params/item/changes/0/path", "fileChange"));
  }
  else if (0 == strcmp(pcType, "mcpToolCall"))
  {
    pstOut->eKind = BF_ACP_U_TOOL_CALL;
    bf_acp__copy_str(pstOut->acToolID, sizeof(pstOut->acToolID), pcID);
    bf_acp__copy_str(pstOut->acToolName, sizeof(pstOut->acToolName),
                     dm_json_str(pstRoot, "/params/item/tool", "mcpToolCall"));
    bf_acp__copy_str(pstOut->acToolStatus, sizeof(pstOut->acToolStatus), pcNormSt);
    bf_acp__copy_str(pstOut->acToolDetail, sizeof(pstOut->acToolDetail),
                     dm_json_str(pstRoot, "/params/item/server", ""));
  }
  else if (0 == strcmp(pcType, "webSearch"))
  {
    pstOut->eKind = BF_ACP_U_TOOL_CALL;
    bf_acp__copy_str(pstOut->acToolID, sizeof(pstOut->acToolID), pcID);
    bf_acp__copy_str(pstOut->acToolName, sizeof(pstOut->acToolName), "webSearch");
    bf_acp__copy_str(pstOut->acToolStatus, sizeof(pstOut->acToolStatus), pcNormSt);
    bf_acp__copy_str(pstOut->acToolDetail, sizeof(pstOut->acToolDetail),
                     dm_json_str(pstRoot, "/params/item/query", ""));
  }
  else if (0 == strcmp(pcType, "contextCompaction"))
  {
    pstOut->eKind = BF_ACP_U_COMPACTION;
    bf_acp__copy_str(pstOut->acCompactionPhase, sizeof(pstOut->acCompactionPhase),
                     (DM_TRUE == bCompleted) ? "done" : "start");
    bf_acp__copy_str(pstOut->acCompactionMode, sizeof(pstOut->acCompactionMode), "native");
  }
}

static void bf_acp__codex_parse_token_usage(dm_io bf_acp_slot_st *pstSlot,
                                            dm_in const dm_json_val_t *pstRoot,
                                            dm_io bf_acp_update_ev_st *pstOut)
{
  int64 i64In = dm_json_int(pstRoot, "/params/tokenUsage/last/inputTokens", -1);
  int64 i64Out = dm_json_int(pstRoot, "/params/tokenUsage/last/outputTokens", -1);
  int64 i64LastTotal = dm_json_int(pstRoot, "/params/tokenUsage/last/totalTokens", -1);
  int64 i64Win = dm_json_int(pstRoot, "/params/tokenUsage/modelContextWindow", -1);
  int64 i64TotIn = dm_json_int(pstRoot, "/params/tokenUsage/total/inputTokens", -1);
  int64 i64TotOut = dm_json_int(pstRoot, "/params/tokenUsage/total/outputTokens", -1);
  int64 i64TotSum = dm_json_int(pstRoot, "/params/tokenUsage/total/totalTokens", -1);
  bool_t bHasLast = ((i64In >= 0) || (i64Out >= 0) || (i64LastTotal >= 0)) ? DM_TRUE : DM_FALSE;
  bool_t bHasTotal = ((i64TotIn >= 0) || (i64TotOut >= 0) || (i64TotSum >= 0)) ? DM_TRUE : DM_FALSE;
  bool_t bExplicitZeroWin = (0 == i64Win) ? DM_TRUE : DM_FALSE;
  uint64 u64CacheRead = 0u;
  uint64 u64CacheCreate = 0u;
  uint64 u64Reasoning = 0u;
  uint64 u64Used = 0u;
  uint32 u32Pct = 0u;

  /* BF-689: tokenUsage.last 专用于当前上下文窗口快照；tokenUsage.total 差分专用于轮次累计计费 */
  if (DM_TRUE == bHasLast)
  {
    u64CacheRead = dm_json_u64(pstRoot, "/params/tokenUsage/last/cachedInputTokens", 0u);
    u64CacheCreate = dm_json_u64(pstRoot, "/params/tokenUsage/last/cacheWriteInputTokens", 0u);
    u64Reasoning = dm_json_u64(pstRoot, "/params/tokenUsage/last/reasoningOutputTokens", 0u);
    u64Used = (i64LastTotal > 0)
                  ? (uint64)i64LastTotal
                  : (((i64In > 0) ? (uint64)i64In : 0u) + ((i64Out > 0) ? (uint64)i64Out : 0u));
  }
  if ((i64Win > 0) && (u64Used > 0u))
  {
    uint64 u64W = (uint64)i64Win;
    uint64 u64Calc = (u64Used >= u64W) ? 100u : ((u64Used * 100u) / u64W);
    u32Pct = (uint32)((u64Calc > 100u) ? 100u : u64Calc);
  }
  if ((DM_TRUE == bHasTotal) && (NULL != pstSlot))
  {
    bf_acp_billing_counters_st stCurTot;
    memset(&stCurTot, 0, sizeof(stCurTot));
    stCurTot.u64In = (i64TotIn > 0) ? (uint64)i64TotIn : 0u;
    stCurTot.u64Out = (i64TotOut > 0) ? (uint64)i64TotOut : 0u;
    stCurTot.u64CacheRead = dm_json_u64(pstRoot, "/params/tokenUsage/total/cachedInputTokens", 0u);
    stCurTot.u64CacheCreate =
        dm_json_u64(pstRoot, "/params/tokenUsage/total/cacheWriteInputTokens", 0u);
    stCurTot.u64Reasoning =
        dm_json_u64(pstRoot, "/params/tokenUsage/total/reasoningOutputTokens", 0u);
    stCurTot.u64Total = (i64TotSum > 0) ? (uint64)i64TotSum : (stCurTot.u64In + stCurTot.u64Out);
    bf_acp__billing_ingest_total(pstSlot, pstOut->acSessionID, &stCurTot);
  }

  pstOut->eKind = BF_ACP_U_USAGE;
  pstOut->u64InputTokens = (i64In > 0) ? (uint64)i64In : 0u;
  pstOut->u64OutputTokens = (i64Out > 0) ? (uint64)i64Out : 0u;
  pstOut->u64CacheReadTokens = u64CacheRead;
  pstOut->u64CacheCreateTokens = u64CacheCreate;
  pstOut->u64ReasoningTokens = u64Reasoning;
  pstOut->u64UsedTokens = u64Used;
  pstOut->u64ContextWindow = (i64Win > 0) ? (uint64)i64Win : 0u;
  pstOut->u32ContextPct = u32Pct;
  pstOut->bExplicitZeroWin = bExplicitZeroWin;
  bf_acp__telemetry_on_usage_update(pstSlot, pstOut, bExplicitZeroWin);
}

static void bf_acp__codex_parse_plan(dm_in const dm_json_val_t *pstRoot,
                                     dm_io bf_acp_update_ev_st *pstOut)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  int iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "[");

  for (u32I = 0u; (DM_OK == iRc) && (u32I < 32u); u32I++)
  {
    char acStepPtr[64];
    char acStPtr[64];
    const char *pcStep = NULL;
    const char *pcSt = NULL;

    (void)snprintf(acStepPtr, sizeof(acStepPtr), "/params/plan/%u/step", (unsigned)u32I);
    pcStep = dm_json_str(pstRoot, acStepPtr, NULL);
    if (NULL == pcStep)
    {
      break;
    }
    (void)snprintf(acStPtr, sizeof(acStPtr), "/params/plan/%u/status", (unsigned)u32I);
    pcSt = dm_json_str(pstRoot, acStPtr, "pending");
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
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcStep);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"status\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcSt);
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
    pstOut->eKind = BF_ACP_U_PLAN;
    bf_acp__copy_str(pstOut->acPlanJson, sizeof(pstOut->acPlanJson), pcBuf);
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
}

static void bf_acp__codex_handle_item_completed(dm_io bf_acp_slot_st *pstSlot,
                                                dm_in const dm_json_val_t *pstRoot,
                                                dm_io bf_acp_update_ev_st *pstOut)
{
  bf_acp__codex_parse_item_ev(pstRoot, DM_TRUE, pstOut);
  if ((BF_ACP_U_UNKNOWN == pstOut->eKind) && (NULL != pstSlot) && (pstSlot->u32ActiveTurns > 0u) &&
      (0 == strcmp(dm_json_str(pstRoot, "/params/item/type", ""), "agentMessage")))
  {
    const bf_acp_turn_runner_st *pstRun = bf_acp__runner_find_by_slot(pstSlot->u32SlotID);
    const char *pcFinalText = dm_json_str(pstRoot, "/params/item/text", "");
    if (((NULL == pstRun) || (0u == pstRun->uReplyLen)) && ('\0' != pcFinalText[0]))
    {
      pstOut->eKind = BF_ACP_U_TEXT_CHUNK;
      bf_acp__copy_str(pstOut->acText, sizeof(pstOut->acText), pcFinalText);
      bf_acp__telemetry_stop_thinking(pstSlot);
      bf_acp__telemetry_on_stream_chunk(pstSlot, pstOut, pstOut->acText, DM_FALSE);
    }
  }
  if ((BF_ACP_U_TOOL_CALL == pstOut->eKind) && (NULL != pstSlot))
  {
    bf_acp__telemetry_on_tool_call(pstSlot, pstOut);
  }
}

static bool_t bf_acp__codex_handle_error_ev(dm_io bf_acp_slot_st *pstSlot,
                                            dm_in const dm_json_val_t *pstRoot,
                                            dm_io bf_acp_update_ev_st *pstOut)
{
  const char *pcErr = dm_json_str(pstRoot, "/params/error/message", "Codex error");
  if (DM_FALSE == dm_json_bool(pstRoot, "/params/willRetry", DM_FALSE))
  {
    if ((NULL != pstSlot) && (pstSlot->u32ActiveTurns > 0u))
    {
      bf_acp__handle_prompt_resp(pstSlot, pstRoot, DM_TRUE, pcErr, pstOut);
      return DM_TRUE;
    }
    pstOut->eKind = BF_ACP_U_NOTICE;
    bf_acp__copy_str(pstOut->acLevel, sizeof(pstOut->acLevel), "error");
    bf_acp__copy_str(pstOut->acCode, sizeof(pstOut->acCode), "CODEX_ERROR");
    bf_acp__copy_str(pstOut->acText, sizeof(pstOut->acText), pcErr);
    return DM_FALSE;
  }
  {
    static bf_dfx_rl_bucket_st s_stCodexRetryRlBkt;
    BF_DFX_WARN_RL(&s_stCodexRetryRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u,
                   (&(bf_dfx_ctx_st){.pcOp = "CODEX_TRANSIENT_ERR",
                                     .u32SlotID = (NULL != pstSlot) ? pstSlot->u32SlotID : 0u}),
                   "msg=%s", pcErr);
  }
  pstOut->eKind = BF_ACP_U_NOTICE;
  bf_acp__copy_str(pstOut->acLevel, sizeof(pstOut->acLevel), "warn");
  bf_acp__copy_str(pstOut->acCode, sizeof(pstOut->acCode), "CODEX_RETRY");
  bf_acp__copy_str(pstOut->acText, sizeof(pstOut->acText), pcErr);
  return DM_FALSE;
}

static void bf_acp__codex_handle_turn_completed(dm_io bf_acp_slot_st *pstSlot,
                                                dm_in const dm_json_val_t *pstRoot,
                                                dm_io bf_acp_update_ev_st *pstOut)
{
  const char *pcSt = dm_json_str(pstRoot, "/params/turn/status", "completed");
  const char *pcErr = dm_json_str(pstRoot, "/params/turn/error/message", "Codex turn failed");
  bool_t bFailed = (0 == strcmp(pcSt, "failed")) ? DM_TRUE : DM_FALSE;

  if (NULL != pstSlot)
  {
    pstSlot->acActiveCodexTurnID[0] = '\0';
    bf_acp__handle_prompt_resp(pstSlot, pstRoot, bFailed, pcErr, pstOut);
    if ((0u == pstSlot->u32ActiveTurns) && (0u == pstSlot->u64SteerReqID))
    {
      pstSlot->u32SteerChainCount = 0u;
    }
    return;
  }
  pstOut->eKind = BF_ACP_U_TURN_DONE;
  bf_acp__copy_str(pstOut->acStopReason, sizeof(pstOut->acStopReason),
                   (DM_TRUE == bFailed)
                       ? "error"
                       : ((0 == strcmp(pcSt, "interrupted")) ? "cancelled" : "end_turn"));
  if (DM_TRUE == bFailed)
  {
    bf_acp__copy_str(pstOut->acText, sizeof(pstOut->acText), pcErr);
  }
}

bool_t bf_acp__codex_handle_notification(dm_io bf_acp_slot_st *pstSlot,
                                         dm_in const dm_json_val_t *pstRoot,
                                         dm_in const char *pcMethod,
                                         dm_out bf_acp_update_ev_st *pstOut)
{
  const char *pcTid = NULL;

  if ((NULL == pstRoot) || (NULL == pcMethod) || ('\0' == pcMethod[0]) || (NULL == pstOut))
  {
    return DM_FALSE;
  }
  if ((0 != strncmp(pcMethod, "item/", 5u)) && (0 != strncmp(pcMethod, "turn/", 5u)) &&
      (0 != strncmp(pcMethod, "thread/", 7u)) && (0 != strcmp(pcMethod, "error")) &&
      (0 != strncmp(pcMethod, "account/", 8u)))
  {
    return DM_FALSE;
  }

  bf_acp__fill_ev_slot_ctx(pstSlot, pstOut);
  if ((NULL != pstSlot) &&
      ((BF_ACP_ST_HANDSHAKING == pstSlot->eState) || (BF_ACP_ST_STARTING == pstSlot->eState)))
  {
    pstOut->eKind = BF_ACP_U_UNKNOWN;
    return DM_TRUE;
  }
  pcTid = dm_json_str(pstRoot, "/params/threadId", "");
  if ('\0' != pcTid[0])
  {
    bf_acp__copy_str(pstOut->acSessionID, sizeof(pstOut->acSessionID), pcTid);
  }

  if (0 == strcmp(pcMethod, "turn/started"))
  {
    const char *pcTurnID = dm_json_str(pstRoot, "/params/turn/id", "");
    if ((NULL != pstSlot) && ('\0' != pcTurnID[0]) && ('\0' == pstSlot->acActiveCodexTurnID[0]))
    {
      bf_acp__copy_str(pstSlot->acActiveCodexTurnID, sizeof(pstSlot->acActiveCodexTurnID),
                       pcTurnID);
    }
    return DM_TRUE;
  }

  if (0 == strcmp(pcMethod, "turn/completed"))
  {
    bf_acp__codex_handle_turn_completed(pstSlot, pstRoot, pstOut);
    return DM_TRUE;
  }

  if (0 == strcmp(pcMethod, "item/agentMessage/delta"))
  {
    const char *pcDelta = dm_json_str(pstRoot, "/params/delta", "");
    if (('\0' != pcDelta[0]) && (DM_TRUE == bf_acp__steer_try_absorb_tail_chunk(pstSlot, pcDelta)))
    {
      pstOut->acText[0] = '\0';
      pstOut->eKind = BF_ACP_U_UNKNOWN;
      return DM_TRUE;
    }
    pstOut->eKind = BF_ACP_U_TEXT_CHUNK;
    bf_acp__copy_str(pstOut->acText, sizeof(pstOut->acText), pcDelta);
    if ('\0' != pstOut->acText[0])
    {
      bf_acp__telemetry_stop_thinking(pstSlot);
    }
    bf_acp__telemetry_on_stream_chunk(pstSlot, pstOut, pstOut->acText, DM_FALSE);
  }
  else if ((0 == strcmp(pcMethod, "item/reasoning/summaryTextDelta")) ||
           (0 == strcmp(pcMethod, "item/reasoning/textDelta")))
  {
    bf_acp__copy_str(pstOut->acText, sizeof(pstOut->acText),
                     dm_json_str(pstRoot, "/params/delta", ""));
    if ('\0' != pstOut->acText[0])
    {
      (void)bf_acp__steer_disarm_tail_absorb(pstSlot);
      bf_acp__steer_maybe_split_before_thought(pstSlot, pstOut);
    }
    if ((NULL == pstSlot) || (DM_TRUE == bf_acp__telemetry_ingest_thought(pstSlot, pstOut->acText,
                                                                          sizeof(pstOut->acText))))
    {
      pstOut->eKind = BF_ACP_U_THOUGHT_CHUNK;
      bf_acp__telemetry_on_stream_chunk(pstSlot, pstOut, pstOut->acText, DM_TRUE);
    }
    else
    {
      pstOut->eKind = BF_ACP_U_UNKNOWN;
    }
  }
  else if (0 == strcmp(pcMethod, "item/started"))
  {
    bf_acp__codex_parse_item_ev(pstRoot, DM_FALSE, pstOut);
    if ((BF_ACP_U_TOOL_CALL == pstOut->eKind) && (NULL != pstSlot))
    {
      (void)bf_acp__steer_disarm_tail_absorb(pstSlot);
      pstSlot->u32ToolCallsThisTurn++;
      bf_acp__telemetry_on_tool_call(pstSlot, pstOut);
    }
  }
  else if (0 == strcmp(pcMethod, "item/completed"))
  {
    bf_acp__codex_handle_item_completed(pstSlot, pstRoot, pstOut);
  }
  else if (0 == strcmp(pcMethod, "thread/tokenUsage/updated"))
  {
    bf_acp__codex_parse_token_usage(pstSlot, pstRoot, pstOut);
  }
  else if (0 == strcmp(pcMethod, "turn/plan/updated"))
  {
    bf_acp__codex_parse_plan(pstRoot, pstOut);
  }
  else if (0 == strcmp(pcMethod, "error"))
  {
    if (DM_TRUE == bf_acp__codex_handle_error_ev(pstSlot, pstRoot, pstOut))
    {
      return DM_TRUE;
    }
  }

  if (BF_ACP_U_UNKNOWN != pstOut->eKind)
  {
    bf_acp__dispatch_update_to_biz(pstSlot, pstOut);
    if (BF_ACP_U_TEXT_CHUNK == pstOut->eKind)
    {
      bf_acp__runner_on_text_chunk(pstSlot, pstOut->acText);
    }
    else if (BF_ACP_U_THOUGHT_CHUNK == pstOut->eKind)
    {
      bf_acp__runner_on_thought_chunk(pstSlot, pstOut->acText);
    }
    else if (BF_ACP_U_TOOL_CALL == pstOut->eKind)
    {
      bf_acp__runner_on_tool_call(pstSlot, pstOut);
    }
    if (NULL != g_stAcpMgr.stHooks.pfOnUpdate)
    {
      g_stAcpMgr.stHooks.pfOnUpdate(pstOut, g_stAcpMgr.stHooks.pvUser);
    }
  }
  return DM_TRUE;
}
