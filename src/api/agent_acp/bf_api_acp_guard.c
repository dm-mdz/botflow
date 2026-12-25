/**
 ******************************************************************************
 * @file    bf_api_acp_guard.c
 * @brief   BF-548 多 Bot 防绕开团队协同 + BF-552 记忆/岗位规范四边界注入 +
 *          BF-549 恢复胶囊物理双通道统一拼装（Channel 1 L0 原生系统提示 +
 *          Channel 2 Prompt 分区顺序拼接，严防预算碰撞与前缀缓存失效）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.guard"

#include "bf_api_acp_priv.h"
#include "common/bf_dfx_log.h"

#include <stdio.h>
#include <string.h>

#define BF_ACP_GUARD_ROLE_MAX 2560u
#define BF_ACP_GUARD_GLOBAL_MEM_MAX 1536u
#define BF_ACP_GUARD_BOT_MEM_MAX 2560u
#define BF_ACP_GUARD_L1_TOTAL_MAX 4096u

static const char g_acTeamPolicyText[] =
    "<botflow_team_policy>\n"
    "You are the Manager Bot of a multi-bot BotFlow project. "
    "You MUST NOT spawn, invoke, or delegate via built-in subagents, Agent/Task tools, or swarm. "
    "Always coordinate your project team using BotFlow MCP tools: "
    "botflow_bot_list, botflow_task_batch_create, botflow_task_create, "
    "botflow_chat_send (with target_bot_id to message a peer bot's dm_human directly), "
    "botflow_task_accept, "
    "botflow_task_reject, botflow_proj_set_stages.\n"
    "</botflow_team_policy>";

static const char g_acTruncSuffix[] =
    "\n[...\xE5\xB7\xB2\xE6\x88\xAA\xE6\x96\xAD\xEF\xBC\x8C\xE5\xAE\x8C\xE6\x95\xB4\xE5\x86\x85"
    "\xE5\xAE\xB9\xE8\xAF\xB7\xE6\x8C\x89\xE9\x9C\x80\xE8\xB0\x83\xE7\x94\xA8 "
    "botflow_chat_mem_get]";

static const char g_acPriorityNote[] = "Priority: Security redlines > Current user request > "
                                       "Role policy & global memory > Bot private experience.\n";

static const char g_acHostToolMapText[] =
    "<botflow_host_tool_map>\n"
    "- Handoff: botflow_chat_handoff_trigger(defer_after_turn=true) (idle boundary only).\n"
    "- Batch/tasks: botflow_task_batch_create (event-driven wake; no polling).\n"
    "- Collab: botflow_chat_send(target_bot_id=...) / botflow_task_{submit,accept,reject} "
    "(never host subagents/swarm).\n"
    "- Memory/approval: botflow_chat_mem_{get,set} / botflow_request_user_interaction.\n"
    "- Large logs/reads: redirect verbose cmake/ctest/flutter/vitest to tmp log & read "
    "tail/errors; "
    "read files by line slice.\n"
    "</botflow_host_tool_map>";

static size_t bf_acp__guard_utf8_safe_len(dm_in const char *pcStr, dm_in size_t uLen,
                                          dm_in size_t uMaxBytes)
{
  const uint8 *pu = (const uint8 *)pcStr;
  size_t uCut = (uLen < uMaxBytes) ? uLen : uMaxBytes;
  size_t uI = 0u;
  size_t uLastGood = 0u;

  if ((NULL == pcStr) || (0u == uCut))
  {
    return 0u;
  }
  while (uI < uCut)
  {
    uint8 b0 = pu[uI];
    size_t uNeed = 0u;
    if (0x00u == b0)
      break;
    if (b0 <= 0x7Fu)
      uNeed = 1u;
    else if ((b0 >= 0xC2u) && (b0 <= 0xDFu))
      uNeed = 2u;
    else if ((b0 >= 0xE0u) && (b0 <= 0xEFu))
      uNeed = 3u;
    else if ((b0 >= 0xF0u) && (b0 <= 0xF4u))
      uNeed = 4u;
    else
      break;
    if ((uI + uNeed) > uCut)
      break;
    if (((uNeed >= 2u) && ((pu[uI + 1u] & 0xC0u) != 0x80u)) ||
        ((uNeed >= 3u) && ((pu[uI + 2u] & 0xC0u) != 0x80u)) ||
        ((uNeed == 4u) && ((pu[uI + 3u] & 0xC0u) != 0x80u)))
    {
      break;
    }
    uI += uNeed;
    uLastGood = uI;
  }
  return uLastGood;
}

static int bf_acp__guard_append_bounded(dm_io char **ppcBuf, dm_io size_t *puLen,
                                        dm_io size_t *puCap, dm_in const char *pcTag,
                                        dm_in const char *pcBody, dm_in size_t uBudgetBytes,
                                        dm_in bool_t bAppendMemTruncNote, dm_out size_t *puBodyOut)
{
  size_t uRawLen = 0u;
  size_t uSufLen = strlen(g_acTruncSuffix);
  size_t uTake = 0u;
  bool_t bTrunc = DM_FALSE;
  char acOpen[64];
  char acClose[64];
  int iRc = DM_OK;

  if (NULL != puBodyOut)
    *puBodyOut = 0u;
  if ((NULL == pcBody) || ('\0' == pcBody[0]) || (0u == uBudgetBytes))
    return DM_OK;
  uRawLen = strlen(pcBody);
  if (uRawLen <= uBudgetBytes)
  {
    uTake = uRawLen;
  }
  else
  {
    size_t uAllow = (DM_TRUE == bAppendMemTruncNote && uBudgetBytes > uSufLen)
                        ? (uBudgetBytes - uSufLen)
                        : uBudgetBytes;
    uTake = bf_acp__guard_utf8_safe_len(pcBody, uRawLen, uAllow);
    bTrunc = DM_TRUE;
  }
  (void)snprintf(acOpen, sizeof(acOpen), "<%s>\n", pcTag);
  (void)snprintf(acClose, sizeof(acClose), "\n</%s>", pcTag);
  if (*puLen > 0u)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "\n");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acOpen);
  if ((DM_OK == iRc) && (uTake > 0u))
    iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, pcBody, uTake);
  if ((DM_OK == iRc) && (DM_TRUE == bTrunc) && (DM_TRUE == bAppendMemTruncNote))
    iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, g_acTruncSuffix, uSufLen);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acClose);
  if ((DM_OK == iRc) && (NULL != puBodyOut))
    *puBodyOut = uTake + ((DM_TRUE == bTrunc && DM_TRUE == bAppendMemTruncNote) ? uSufLen : 0u);
  return iRc;
}

static int bf_acp__guard_build_l0_text(dm_in bool_t bRestrictSubagents,
                                       dm_in const char *pcRolePrompt, dm_out char **ppcOut,
                                       dm_out size_t *puOutLen)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  size_t uRoleBytes = 0u;
  int iRc = DM_OK;

  *ppcOut = NULL;
  *puOutLen = 0u;
  if (DM_TRUE == bRestrictSubagents)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, g_acTeamPolicyText);
  }
  if ((DM_OK == iRc) && (NULL != pcRolePrompt) && ('\0' != pcRolePrompt[0]))
  {
    iRc = bf_acp__guard_append_bounded(&pcBuf, &uLen, &uCap, "botflow_role_policy", pcRolePrompt,
                                       BF_ACP_GUARD_ROLE_MAX, DM_FALSE, &uRoleBytes);
  }
  if (DM_OK == iRc)
  {
    if (uLen > 0u)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "\n");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, g_acHostToolMapText);
    }
  }
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
      dm_free_tag(pcBuf);
    return iRc;
  }
  *ppcOut = pcBuf;
  *puOutLen = uLen;
  return DM_OK;
}

bool_t bf_acp__guard_has_native_sys_channel(dm_in const char *pcVendor)
{
  if (NULL == pcVendor)
    return DM_FALSE;
  if ((0 == strcmp(pcVendor, "claude")) || (0 == strcmp(pcVendor, "agy")) ||
      (0 == strcmp(pcVendor, "codex")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_acp__guard_is_ws(dm_in char cCh)
{
  return ((' ' == cCh) || ('\t' == cCh) || ('\r' == cCh) || ('\n' == cCh)) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_acp__guard_is_codex_ma_assign(dm_in const char *pcTok, dm_in size_t uLen)
{
  if ((uLen >= 2u) && (('"' == pcTok[0]) || ('\'' == pcTok[0])))
  {
    pcTok++;
    uLen--;
  }
  if ((uLen >= 21u) && (0 == strncmp(pcTok, "features.multi_agent=", 21u)))
  {
    return DM_TRUE;
  }
  if ((uLen >= 24u) && (0 == strncmp(pcTok, "features.multi_agent_v2=", 24u)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_acp__guard_is_codex_cfg_flag(dm_in const char *pcTok, dm_in size_t uLen)
{
  return (((2u == uLen) && (0 == memcmp(pcTok, "-c", 2u))) ||
          ((8u == uLen) && (0 == memcmp(pcTok, "--config", 8u))))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_acp__guard_is_codex_inline_ma(dm_in const char *pcTok, dm_in size_t uLen)
{
  if ((uLen > 3u) && (0 == memcmp(pcTok, "-c=", 3u)))
  {
    return bf_acp__guard_is_codex_ma_assign(pcTok + 3u, uLen - 3u);
  }
  if ((uLen > 9u) && (0 == memcmp(pcTok, "--config=", 9u)))
  {
    return bf_acp__guard_is_codex_ma_assign(pcTok + 9u, uLen - 9u);
  }
  return DM_FALSE;
}

static const char *bf_acp__guard_next_tok(dm_in const char *pcP, dm_out const char **ppcTokOut,
                                          dm_out size_t *puLenOut)
{
  const char *pcStart = NULL;

  while ((NULL != pcP) && ('\0' != *pcP) && (DM_TRUE == bf_acp__guard_is_ws(*pcP)))
  {
    pcP++;
  }
  if ((NULL == pcP) || ('\0' == *pcP))
  {
    *ppcTokOut = NULL;
    *puLenOut = 0u;
    return pcP;
  }
  pcStart = pcP;
  while (('\0' != *pcP) && (DM_FALSE == bf_acp__guard_is_ws(*pcP)))
  {
    pcP++;
  }
  *ppcTokOut = pcStart;
  *puLenOut = (size_t)(pcP - pcStart);
  return pcP;
}

static void bf_acp__guard_build_codex_extra(dm_in const char *pcExtraFlagsIn,
                                            dm_out char *pcExtraOut, dm_in size_t uExtraCap)
{
  static const char s_acMand[] = "-c features.multi_agent=false -c features.multi_agent_v2=false";
  const size_t uMandLen = sizeof(s_acMand) - 1u;
  const uint32 u32OptTokCap = (BF_ACP_CMD_ARGS_MAX > 5u) ? (BF_ACP_CMD_ARGS_MAX - 5u) : 0u;
  const char *pcP = (NULL != pcExtraFlagsIn) ? pcExtraFlagsIn : "";
  size_t uOutLen = 0u;
  uint32 u32OptToks = 0u;

  if ((NULL == pcExtraOut) || (0u == uExtraCap))
  {
    return;
  }
  pcExtraOut[0] = '\0';
  if (uExtraCap <= uMandLen)
  {
    bf_acp__copy_str(pcExtraOut, uExtraCap, s_acMand);
    return;
  }
  /* Mandatory multi_agent=false flags go FIRST so argv capping at BF_ACP_CMD_ARGS_MAX never drops
   * them even when optional user extras supply >=28 tokens. */
  memcpy(pcExtraOut, s_acMand, uMandLen + 1u);
  uOutLen = uMandLen;

  while (('\0' != *pcP) && (u32OptToks < u32OptTokCap))
  {
    const char *pcTok = NULL;
    size_t uTokLen = 0u;
    pcP = bf_acp__guard_next_tok(pcP, &pcTok, &uTokLen);
    if (NULL == pcTok)
    {
      break;
    }
    if (DM_TRUE == bf_acp__guard_is_codex_inline_ma(pcTok, uTokLen))
    {
      continue;
    }
    if (DM_TRUE == bf_acp__guard_is_codex_cfg_flag(pcTok, uTokLen))
    {
      const char *pcNext = NULL;
      size_t uNextLen = 0u;
      const char *pcAfterNext = bf_acp__guard_next_tok(pcP, &pcNext, &uNextLen);
      if (NULL == pcNext)
      {
        break;
      }
      if (DM_TRUE == bf_acp__guard_is_codex_ma_assign(pcNext, uNextLen))
      {
        pcP = pcAfterNext;
        continue;
      }
      if (((u32OptToks + 2u) > u32OptTokCap) ||
          ((uOutLen + 1u + uTokLen + 1u + uNextLen) >= uExtraCap))
      {
        break;
      }
      pcExtraOut[uOutLen++] = ' ';
      memcpy(pcExtraOut + uOutLen, pcTok, uTokLen);
      uOutLen += uTokLen;
      pcExtraOut[uOutLen++] = ' ';
      memcpy(pcExtraOut + uOutLen, pcNext, uNextLen);
      uOutLen += uNextLen;
      pcExtraOut[uOutLen] = '\0';
      u32OptToks += 2u;
      pcP = pcAfterNext;
      continue;
    }
    if ((uOutLen + 1u + uTokLen) >= uExtraCap)
    {
      break;
    }
    pcExtraOut[uOutLen++] = ' ';
    memcpy(pcExtraOut + uOutLen, pcTok, uTokLen);
    uOutLen += uTokLen;
    pcExtraOut[uOutLen] = '\0';
    u32OptToks++;
  }
}

void bf_acp__guard_resolve_launch(dm_in const char *pcVendor, dm_in bool_t bRestrictSubagents,
                                  dm_in const char *pcExtraFlagsIn, dm_out char *pcExtraOut,
                                  dm_in size_t uExtraCap, dm_out char *pcEnvEntryOut,
                                  dm_in size_t uEnvCap)
{
  if ((NULL != pcExtraOut) && (uExtraCap > 0u))
  {
    bf_acp__copy_str(pcExtraOut, uExtraCap, (NULL != pcExtraFlagsIn) ? pcExtraFlagsIn : "");
  }
  if ((NULL != pcEnvEntryOut) && (uEnvCap > 0u))
  {
    pcEnvEntryOut[0] = '\0';
  }
  if (NULL == pcVendor)
  {
    return;
  }
  if ((0 == strcmp(pcVendor, "codex")) && (NULL != pcExtraOut) && (uExtraCap > 0u))
  {
    bf_acp__guard_build_codex_extra(pcExtraFlagsIn, pcExtraOut, uExtraCap);
    return;
  }
  if (DM_TRUE != bRestrictSubagents)
  {
    return;
  }
  if ((0 == strcmp(pcVendor, "opencode")) && (NULL != pcEnvEntryOut) && (uEnvCap > 0u))
  {
    bf_acp__copy_str(pcEnvEntryOut, uEnvCap,
                     "OPENCODE_CONFIG_CONTENT={\"permission\":{\"task\":\"deny\"}}");
  }
}

int bf_acp__guard_append_session_meta(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                      dm_io bf_acp_slot_st *pstSlot)
{
  char *pcL0 = NULL;
  size_t uL0Len = 0u;
  bool_t bIsClaude = DM_FALSE;
  bool_t bIsAgy = DM_FALSE;
  bool_t bNeedDisallowed = DM_FALSE;
  int iRc = DM_OK;

  if (NULL == pstSlot)
    return DM_OK;
  bIsClaude = (0 == strcmp(pstSlot->acVendor, "claude")) ? DM_TRUE : DM_FALSE;
  bIsAgy = (0 == strcmp(pstSlot->acVendor, "agy")) ? DM_TRUE : DM_FALSE;
  if ((DM_FALSE == bIsClaude) && (DM_FALSE == bIsAgy))
    return DM_OK;

  iRc = bf_acp__guard_build_l0_text(pstSlot->bRestrictSubagents, pstSlot->acRolePrompt, &pcL0,
                                    &uL0Len);
  if (DM_OK != iRc)
    return iRc;
  bNeedDisallowed =
      ((DM_TRUE == bIsClaude) && (DM_TRUE == pstSlot->bRestrictSubagents)) ? DM_TRUE : DM_FALSE;
  pstSlot->uL0MetaBytes = uL0Len;
  if ((DM_FALSE == bNeedDisallowed) && (0u == uL0Len))
  {
    if (NULL != pcL0)
      dm_free_tag(pcL0);
    return DM_OK;
  }

  iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"_meta\":{");
  if ((DM_OK == iRc) && (DM_TRUE == bIsClaude))
  {
    bool_t bHasField = DM_FALSE;
    if (DM_TRUE == bNeedDisallowed)
    {
      iRc = bf_acp__sb_append_cstr(
          ppcBuf, puLen, puCap,
          "\"claudeCode\":{\"options\":{\"disallowedTools\":[\"Agent\",\"Task\",\"TaskOutput\","
          "\"TeamCreate\",\"SendMessage\"]}}");
      bHasField = DM_TRUE;
    }
    if ((DM_OK == iRc) && (uL0Len > 0u))
    {
      if (DM_TRUE == bHasField)
        iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
      if (DM_OK == iRc)
        iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "\"systemPrompt\":{\"append\":");
      if (DM_OK == iRc)
        iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcL0);
      if (DM_OK == iRc)
        iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
    }
  }
  else if ((DM_OK == iRc) && (DM_TRUE == bIsAgy) && (uL0Len > 0u))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap,
                                 "\"antigravity\":{\"systemPrompt\":{\"append\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcL0);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}}");
  }
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
  if (NULL != pcL0)
    dm_free_tag(pcL0);
  return iRc;
}

int bf_acp__guard_append_codex_dev_instructions(dm_io char **ppcBuf, dm_io size_t *puLen,
                                                dm_io size_t *puCap, dm_io bf_acp_slot_st *pstSlot)
{
  char *pcL0 = NULL;
  size_t uL0Len = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (DM_FALSE == bf_acp__is_codex_vendor(pstSlot->acVendor)))
    return DM_OK;
  iRc = bf_acp__guard_build_l0_text(pstSlot->bRestrictSubagents, pstSlot->acRolePrompt, &pcL0,
                                    &uL0Len);
  if (DM_OK != iRc)
    return iRc;
  pstSlot->uL0MetaBytes = uL0Len;
  if (uL0Len > 0u)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"developerInstructions\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcL0);
  }
  if (NULL != pcL0)
    dm_free_tag(pcL0);
  return iRc;
}

static bool_t bf_acp__guard_ieq(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t uI = 0u;
  if ((NULL == pcA) || (NULL == pcB))
    return DM_FALSE;
  while (('\0' != pcA[uI]) && ('\0' != pcB[uI]))
  {
    char cA = pcA[uI];
    char cB = pcB[uI];
    if ((cA >= 'A') && (cA <= 'Z'))
      cA = (char)(cA + ('a' - 'A'));
    if ((cB >= 'A') && (cB <= 'Z'))
      cB = (char)(cB + ('a' - 'A'));
    if (cA != cB)
      return DM_FALSE;
    uI++;
  }
  return (('\0' == pcA[uI]) && ('\0' == pcB[uI])) ? DM_TRUE : DM_FALSE;
}

bool_t bf_acp__guard_is_blocked_subagent_tool(dm_in const char *pcToolName)
{
  static const char *const s_apcBlocked[] = {
      "Agent",
      "Task",
      "TaskOutput",
      "TeamCreate",
      "SendMessage",
      "spawn_agent",
      "invoke_subagent",
      "define_subagent",
      "manage_subagents",
      "swarm",
      "task",
      "subagent",
      "delegate",
  };
  uint32 u32I = 0u;
  const char *pcBase = pcToolName;

  if ((NULL == pcToolName) || ('\0' == pcToolName[0]))
    return DM_FALSE;
  /* 允许带命名空间前缀（如 default_api:invoke_subagent），但绝不误拦 botflow_* MCP 工具 */
  if (0 == strncmp(pcToolName, "botflow_", 8u))
    return DM_FALSE;
  {
    const char *pcCol = strrchr(pcToolName, ':');
    const char *pcDot = strrchr(pcToolName, '.');
    if (NULL != pcCol)
      pcBase = pcCol + 1;
    if ((NULL != pcDot) && (pcDot + 1 > pcBase))
      pcBase = pcDot + 1;
  }
  for (u32I = 0u; u32I < (uint32)(sizeof(s_apcBlocked) / sizeof(s_apcBlocked[0])); u32I++)
  {
    if (DM_TRUE == bf_acp__guard_ieq(pcBase, s_apcBlocked[u32I]))
      return DM_TRUE;
  }
  return DM_FALSE;
}

void bf_acp__guard_send_perm_reject(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64ReqID,
                                    dm_in const char *pcStrID, dm_in const char *pcRejectOpt,
                                    dm_in const char *pcToolName)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iRc = DM_OK;

  if (NULL == pstSlot)
    return;
  BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "GUARD_SUBAGENT_BLOCK", .u32SlotID = pstSlot->u32SlotID}),
              "tool=%s", (NULL != pcToolName) ? pcToolName : "");
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"jsonrpc\":\"2.0\",\"id\":");
  if (DM_OK == iRc)
  {
    if (i64ReqID >= 0)
    {
      char acNum[32];
      (void)snprintf(acNum, sizeof(acNum), "%lld", (long long)i64ReqID);
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
    }
    else
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, (NULL != pcStrID) ? pcStrID : "");
    }
  }
  if ((DM_OK == iRc) && (NULL != pcRejectOpt) && ('\0' != pcRejectOpt[0]))
  {
    iRc = bf_acp__sb_append_cstr(
        &pcBuf, &uLen, &uCap, ",\"result\":{\"outcome\":{\"outcome\":\"selected\",\"optionId\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcRejectOpt);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(
          &pcBuf, &uLen, &uCap,
          ",\"reason\":\"Multi-bot project forbids built-in subagents; use BotFlow MCP "
          "botflow_task_create / botflow_task_batch_create instead.\"}}}");
  }
  else if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(
        &pcBuf, &uLen, &uCap,
        ",\"result\":{\"outcome\":{\"outcome\":\"cancelled\","
        "\"reason\":\"Multi-bot project forbids built-in subagents; use BotFlow MCP "
        "botflow_task_create / botflow_task_batch_create instead.\"}}}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf) && (uLen > 0u))
    (void)bf_acp__send_line(pstSlot, pcBuf, uLen);
  if (NULL != pcBuf)
    dm_free_tag(pcBuf);
}

static uint64 bf_acp__fnv1a_64(dm_in const char *pcStr)
{
  uint64 u64H = 14695981039346656037ULL;
  const unsigned char *puS = (const unsigned char *)pcStr;
  size_t uEnd = 0u;
  size_t uI = 0u;

  if (NULL == pcStr)
    return 0u;
  while (('\0' != *puS) && ((' ' == *puS) || ('\t' == *puS) || ('\r' == *puS) || ('\n' == *puS)))
    puS++;
  uEnd = strlen((const char *)puS);
  while ((uEnd > 0u) && ((' ' == puS[uEnd - 1u]) || ('\t' == puS[uEnd - 1u]) ||
                         ('\r' == puS[uEnd - 1u]) || ('\n' == puS[uEnd - 1u])))
    uEnd--;
  for (uI = 0u; uI < uEnd; uI++)
  {
    u64H ^= (uint64)puS[uI];
    u64H *= 1099511628211ULL;
  }
  return u64H;
}

void bf_acp__guard_on_session_loaded(dm_io bf_acp_slot_st *pstSlot)
{
  if (NULL == pstSlot)
    return;
  /* P1-1: session/load 成功恢复老会话后以当前 DB 快照初始化基线，防止重启后误发 T4 */
  pstSlot->bL1MemInjected = DM_TRUE;
  pstSlot->i64InjectedRoleMs = pstSlot->i64CurRoleMs;
  pstSlot->i64InjectedGlobalMs = pstSlot->i64CurGlobalMs;
  pstSlot->i64InjectedBotMs = pstSlot->i64CurBotMs;
  pstSlot->u64InjectedRoleHash = bf_acp__fnv1a_64(pstSlot->acRolePrompt);
  pstSlot->i64LastChannelConvID = 0;
  pstSlot->acLastChannelKind[0] = '\0';
}

static void bf_acp__guard_record_trace(dm_in int64 i64TurnID, dm_in const char *pcTrigger,
                                       dm_in bool_t bBf548, dm_in size_t uL0Bytes,
                                       dm_in size_t uL1GlobalBytes, dm_in size_t uL1BotBytes,
                                       dm_in size_t uBf549Bytes, dm_in const char *pcChannel)
{
  char acMeta[320];
  int iN = snprintf(
      acMeta, sizeof(acMeta),
      "{\"event\":\"ctx_inject\",\"trigger\":\"%s\",\"bf548\":%s,\"l0_bytes\":%llu,"
      "\"l1_global_bytes\":%llu,\"l1_bot_bytes\":%llu,\"bf549_bytes\":%llu,\"channel\":\"%s\"}",
      pcTrigger, (DM_TRUE == bBf548) ? "true" : "false", (unsigned long long)uL0Bytes,
      (unsigned long long)uL1GlobalBytes, (unsigned long long)uL1BotBytes,
      (unsigned long long)uBf549Bytes, pcChannel);
  if (iN > 0)
  {
    bf_acp__trace_record(i64TurnID, "meta", acMeta, (size_t)iN);
  }
}

static int bf_acp__guard_append_l1_full(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcRole,
                                        dm_in const char *pcGlobal, dm_in const char *pcBot,
                                        dm_in int64 i64RoleMs, dm_in int64 i64GlobalMs,
                                        dm_in int64 i64BotMs, dm_io char **ppcFullText,
                                        dm_io size_t *puFullLen, dm_io size_t *puFullCap,
                                        dm_out size_t *puGOut, dm_out size_t *puBOut)
{
  bool_t bHasG = ((NULL != pcGlobal) && ('\0' != pcGlobal[0])) ? DM_TRUE : DM_FALSE;
  bool_t bHasB = ((NULL != pcBot) && ('\0' != pcBot[0])) ? DM_TRUE : DM_FALSE;
  int iRc = DM_OK;

  if ((DM_TRUE == bHasG) || (DM_TRUE == bHasB))
  {
    if (*puFullLen > 0u)
      iRc = bf_acp__sb_append_cstr(ppcFullText, puFullLen, puFullCap, "\n\n");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcFullText, puFullLen, puFullCap, g_acPriorityNote);
    if ((DM_OK == iRc) && (DM_TRUE == bHasG))
    {
      iRc = bf_acp__guard_append_bounded(ppcFullText, puFullLen, puFullCap, "botflow_global_memory",
                                         pcGlobal, BF_ACP_GUARD_GLOBAL_MEM_MAX, DM_TRUE, puGOut);
    }
    if ((DM_OK == iRc) && (DM_TRUE == bHasB))
    {
      size_t uRem =
          (BF_ACP_GUARD_L1_TOTAL_MAX > *puGOut) ? (BF_ACP_GUARD_L1_TOTAL_MAX - *puGOut) : 0u;
      size_t uBotCap = (uRem < BF_ACP_GUARD_BOT_MEM_MAX) ? uRem : BF_ACP_GUARD_BOT_MEM_MAX;
      iRc = bf_acp__guard_append_bounded(ppcFullText, puFullLen, puFullCap, "botflow_bot_memory",
                                         pcBot, uBotCap, DM_TRUE, puBOut);
    }
  }
  pstSlot->bL1MemInjected = DM_TRUE;
  pstSlot->i64InjectedRoleMs = i64RoleMs;
  pstSlot->i64InjectedGlobalMs = i64GlobalMs;
  pstSlot->i64InjectedBotMs = i64BotMs;
  pstSlot->u64InjectedRoleHash = bf_acp__fnv1a_64(pcRole);
  pstSlot->u64InjectedGlobalHash = bf_acp__fnv1a_64(pcGlobal);
  pstSlot->u64InjectedBotHash = bf_acp__fnv1a_64(pcBot);
  return iRc;
}

static int bf_acp__guard_append_l1_delta(dm_io bf_acp_slot_st *pstSlot, dm_in const char *pcRole,
                                         dm_in const char *pcGlobal, dm_in const char *pcBot,
                                         dm_in int64 i64RoleMs, dm_in int64 i64GlobalMs,
                                         dm_in int64 i64BotMs, dm_io char **ppcFullText,
                                         dm_io size_t *puFullLen, dm_io size_t *puFullCap,
                                         dm_out size_t *puL0Out, dm_out size_t *puGOut,
                                         dm_out size_t *puBOut)
{
  char *pcDelta = NULL;
  size_t uDLen = 0u;
  size_t uDCap = 0u;
  size_t uRoleBytes = 0u;
  uint64 u64RoleH = bf_acp__fnv1a_64(pcRole);
  uint64 u64GlobH = bf_acp__fnv1a_64(pcGlobal);
  uint64 u64BotH = bf_acp__fnv1a_64(pcBot);
  int iRc = DM_OK;

  /* BF-622 F-7: 时间戳增长但 trim 归一化内容指纹一致时跳过重灌，避免 0 变动浪费 Token */
  if ((i64RoleMs > pstSlot->i64InjectedRoleMs) && (NULL != pcRole) && ('\0' != pcRole[0]) &&
      (u64RoleH != pstSlot->u64InjectedRoleHash))
  {
    iRc = bf_acp__guard_append_bounded(&pcDelta, &uDLen, &uDCap, "botflow_role_policy", pcRole,
                                       BF_ACP_GUARD_ROLE_MAX, DM_FALSE, &uRoleBytes);
    *puL0Out = uRoleBytes;
  }
  if ((DM_OK == iRc) && (i64GlobalMs > pstSlot->i64InjectedGlobalMs) && (NULL != pcGlobal) &&
      ('\0' != pcGlobal[0]) && (u64GlobH != pstSlot->u64InjectedGlobalHash))
  {
    iRc = bf_acp__guard_append_bounded(&pcDelta, &uDLen, &uDCap, "botflow_global_memory", pcGlobal,
                                       BF_ACP_GUARD_GLOBAL_MEM_MAX, DM_TRUE, puGOut);
  }
  if ((DM_OK == iRc) && (i64BotMs > pstSlot->i64InjectedBotMs) && (NULL != pcBot) &&
      ('\0' != pcBot[0]) && (u64BotH != pstSlot->u64InjectedBotHash))
  {
    iRc = bf_acp__guard_append_bounded(&pcDelta, &uDLen, &uDCap, "botflow_bot_memory", pcBot,
                                       BF_ACP_GUARD_BOT_MEM_MAX, DM_TRUE, puBOut);
  }
  if ((DM_OK == iRc) && (uDLen > 0u))
  {
    if (*puFullLen > 0u)
      iRc = bf_acp__sb_append_cstr(ppcFullText, puFullLen, puFullCap, "\n\n");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcFullText, puFullLen, puFullCap, "<botflow_memory_delta>\n");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append(ppcFullText, puFullLen, puFullCap, pcDelta, uDLen);
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_cstr(ppcFullText, puFullLen, puFullCap, "\n</botflow_memory_delta>");
  }
  if (NULL != pcDelta)
    dm_free_tag(pcDelta);
  pstSlot->i64InjectedRoleMs = i64RoleMs;
  pstSlot->i64InjectedGlobalMs = i64GlobalMs;
  pstSlot->i64InjectedBotMs = i64BotMs;
  if ((NULL != pcRole) && ('\0' != pcRole[0]))
    pstSlot->u64InjectedRoleHash = u64RoleH;
  if ((NULL != pcGlobal) && ('\0' != pcGlobal[0]))
    pstSlot->u64InjectedGlobalHash = u64GlobH;
  if ((NULL != pcBot) && ('\0' != pcBot[0]))
    pstSlot->u64InjectedBotHash = u64BotH;
  return iRc;
}

static int bf_acp__guard_append_channel_env(dm_io bf_acp_slot_st *pstSlot,
                                            dm_in const bf_acp_prompt_req_st *pstReq,
                                            dm_in int64 i64ConvID, dm_io char **ppcFullText,
                                            dm_io size_t *puFullLen, dm_io size_t *puFullCap)
{
  char acEnv[160];
  const char *pcNormKind = "dm_human";
  int iRc = DM_OK;

  if ((i64ConvID <= 0) || (NULL == pstReq) || (NULL == pstReq->pcConvKindOpt) ||
      ('\0' == pstReq->pcConvKindOpt[0]))
  {
    return DM_OK;
  }
  if (0 == strcmp(pstReq->pcConvKindOpt, "dm_bot"))
  {
    pcNormKind = "dm_bot";
  }
  else if (0 == strcmp(pstReq->pcConvKindOpt, "named_group"))
  {
    pcNormKind = "named_group";
  }
  /* BF-639 P0-11C: omit duplicate [CHANNEL ...] header on consecutive same-conv turns */
  if ((NULL != pstSlot) && (pstSlot->i64LastChannelConvID == i64ConvID) &&
      (0 == strcmp(pstSlot->acLastChannelKind, pcNormKind)))
  {
    return DM_OK;
  }
  if (0 == strcmp(pcNormKind, "dm_bot"))
  {
    (void)snprintf(acEnv, sizeof(acEnv),
                   "[CHANNEL conv_id=%lld kind=dm_bot peer_bot_id=%lld "
                   "reply_mode=bot_telegraphic]",
                   (long long)i64ConvID, (long long)pstReq->i64PeerBotID);
  }
  else if (0 == strcmp(pcNormKind, "named_group"))
  {
    (void)snprintf(acEnv, sizeof(acEnv),
                   "[CHANNEL conv_id=%lld kind=named_group reply_mode=group_concise]",
                   (long long)i64ConvID);
  }
  else
  {
    (void)snprintf(acEnv, sizeof(acEnv),
                   "[CHANNEL conv_id=%lld kind=dm_human reply_mode=human_facing]",
                   (long long)i64ConvID);
  }
  if (*puFullLen > 0u)
  {
    iRc = bf_acp__sb_append_cstr(ppcFullText, puFullLen, puFullCap, "\n\n");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(ppcFullText, puFullLen, puFullCap, acEnv);
  }
  if ((DM_OK == iRc) && (NULL != pstSlot))
  {
    pstSlot->i64LastChannelConvID = i64ConvID;
    bf_acp__copy_str(pstSlot->acLastChannelKind, sizeof(pstSlot->acLastChannelKind), pcNormKind);
  }
  return iRc;
}

int bf_acp__guard_build_prompt_zones(dm_io bf_acp_slot_st *pstSlot,
                                     dm_in const bf_acp_prompt_req_st *pstReq, dm_in int64 i64BotID,
                                     dm_in int64 i64ConvID, dm_io char **ppcFullText,
                                     dm_io size_t *puFullLen, dm_io size_t *puFullCap)
{
  char *pcPreamble = NULL;
  size_t uPreLen = 0u;
  const char *pcRole = NULL;
  const char *pcGlobal = NULL;
  const char *pcBot = NULL;
  int64 i64RoleMs = 0;
  int64 i64GlobalMs = 0;
  int64 i64BotMs = 0;
  bool_t bNativeSys = DM_FALSE;
  const char *pcTrigger = NULL;
  bool_t bFullInject = DM_FALSE;
  bool_t bDeltaInject = DM_FALSE;
  size_t uL0Out = 0u;
  size_t uGOut = 0u;
  size_t uBOut = 0u;
  int iRc = DM_OK;

  if ((NULL != pstSlot) && ((i64BotID > 0) || (i64ConvID > 0)))
  {
    pcPreamble = (char *)dm_malloc_tag(BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pcPreamble)
      return DM_ALLOC;
    (void)bf_acp_handoff_take_preamble(i64BotID, i64ConvID, pcPreamble,
                                       BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u, &uPreLen);
  }
  if (NULL != pstSlot)
  {
    bNativeSys = bf_acp__guard_has_native_sys_channel(pstSlot->acVendor);
    pcRole = ((NULL != pstReq->pcRolePromptOpt) && ('\0' != pstReq->pcRolePromptOpt[0]))
                 ? pstReq->pcRolePromptOpt
                 : pstSlot->acRolePrompt;
    pcGlobal = pstReq->pcGlobalMemOpt;
    pcBot = pstReq->pcBotMemOpt;
    i64RoleMs = (pstReq->i64RoleUpdatedMs > 0) ? pstReq->i64RoleUpdatedMs : pstSlot->i64CurRoleMs;
    i64GlobalMs = (pstReq->i64GlobalMemUpdatedMs > 0) ? pstReq->i64GlobalMemUpdatedMs
                                                      : pstSlot->i64CurGlobalMs;
    i64BotMs = (pstReq->i64BotMemUpdatedMs > 0) ? pstReq->i64BotMemUpdatedMs : pstSlot->i64CurBotMs;
    if (uPreLen > 0u)
    {
      pcTrigger = "T2";
      bFullInject = DM_TRUE;
    }
    else if (DM_TRUE == pstSlot->bFallbackL1Pending)
    {
      pcTrigger = "T3";
      bFullInject = DM_TRUE;
      pstSlot->bFallbackL1Pending = DM_FALSE;
    }
    else if (DM_FALSE == pstSlot->bL1MemInjected)
    {
      pcTrigger = "T1";
      bFullInject = DM_TRUE;
    }
    else if ((i64RoleMs > pstSlot->i64InjectedRoleMs) ||
             (i64GlobalMs > pstSlot->i64InjectedGlobalMs) || (i64BotMs > pstSlot->i64InjectedBotMs))
    {
      pcTrigger = "T4";
      bDeltaInject = DM_TRUE;
    }
  }

  /* [Zone A] L0 回退块（仅非原生系统通道厂商在 T1/T2/T3） */
  if ((DM_OK == iRc) && (NULL != pstSlot) && (DM_TRUE == bFullInject) && (DM_FALSE == bNativeSys))
  {
    char *pcL0 = NULL;
    size_t uL0Len = 0u;
    iRc = bf_acp__guard_build_l0_text(pstSlot->bRestrictSubagents, pcRole, &pcL0, &uL0Len);
    if ((DM_OK == iRc) && (NULL != pcL0) && (uL0Len > 0u))
    {
      iRc = bf_acp__sb_append(ppcFullText, puFullLen, puFullCap, pcL0, uL0Len);
      uL0Out = uL0Len;
    }
    if (NULL != pcL0)
      dm_free_tag(pcL0);
  }
  else if ((NULL != pstSlot) && (DM_TRUE == bFullInject) && (DM_TRUE == bNativeSys))
  {
    uL0Out = pstSlot->uL0MetaBytes;
  }

  /* [Zone B] BF-552 L1 记忆块（独立 <= 4096B，绝不挤占 Zone C 3072B） */
  if ((DM_OK == iRc) && (NULL != pstSlot) && (DM_TRUE == bFullInject))
  {
    iRc = bf_acp__guard_append_l1_full(pstSlot, pcRole, pcGlobal, pcBot, i64RoleMs, i64GlobalMs,
                                       i64BotMs, ppcFullText, puFullLen, puFullCap, &uGOut, &uBOut);
  }
  else if ((DM_OK == iRc) && (NULL != pstSlot) && (DM_TRUE == bDeltaInject))
  {
    iRc = bf_acp__guard_append_l1_delta(pstSlot, pcRole, pcGlobal, pcBot, i64RoleMs, i64GlobalMs,
                                        i64BotMs, ppcFullText, puFullLen, puFullCap, &uL0Out,
                                        &uGOut, &uBOut);
  }

  /* [Zone C] BF-549 恢复胶囊（完整保留 <= 3072B，绝不被 L0/L1 挤占） */
  if ((DM_OK == iRc) && (NULL != pcPreamble) && (uPreLen > 0u))
  {
    if (*puFullLen > 0u)
      iRc = bf_acp__sb_append_cstr(ppcFullText, puFullLen, puFullCap, "\n\n");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append(ppcFullText, puFullLen, puFullCap, pcPreamble, uPreLen);
  }
  if (NULL != pcPreamble)
    dm_free_tag(pcPreamble);

  /* [Channel Envelope] BF-622 F-1a / BF-639 P0-11C 轻量信道信封（同窗连续去重） */
  if (DM_OK == iRc)
  {
    iRc = bf_acp__guard_append_channel_env(pstSlot, pstReq, i64ConvID, ppcFullText, puFullLen,
                                           puFullCap);
  }
  if ((DM_OK == iRc) && (NULL == *ppcFullText))
  {
    *ppcFullText = (char *)dm_calloc_tag(1u, 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == *ppcFullText)
    {
      iRc = DM_ALLOC;
    }
    else
    {
      *puFullCap = 1u;
    }
  }

  if ((DM_OK == iRc) && (NULL != pcTrigger) &&
      ((uL0Out > 0u) || (uGOut > 0u) || (uBOut > 0u) || (uPreLen > 0u)))
  {
    const char *pcChan = ((DM_TRUE == bNativeSys) && (0u == uGOut) && (0u == uBOut) &&
                          (0u == uPreLen) && (DM_FALSE == bDeltaInject))
                             ? "native_meta"
                             : "prompt_zone";
    bf_acp__guard_record_trace(pstReq->i64TurnID, pcTrigger,
                               (NULL != pstSlot) ? pstSlot->bRestrictSubagents : DM_FALSE, uL0Out,
                               uGOut, uBOut, uPreLen, pcChan);
  }
  return iRc;
}
