/**
 ******************************************************************************
 * @file    bf_api_acp_mcp.c
 * @brief   L4 ACP session/new 阶段 BotFlow 内置 MCP 令牌签发/吊销与 mcpServers
 *          动态组装（遵循 D1/D2：内置 MCP + M6 acct_asset(kind=mcp) 外部 MCP）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.mcp"

#include "bf_api_acp_priv.h"
#include "common/bf_dfx_log.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/crypto.h>
#include <dm/json.h>

#include <stdio.h>
#include <string.h>

uint16 bf_acp__prepare_builtin_mcp(dm_io bf_acp_slot_st *pstSlot)
{
  char acTok[sizeof(pstSlot->acMcpToken)];
  const char *pcSessKey = NULL;
  uint16 u16Port = 0u;

  if ((NULL == pstSlot) || (NULL == g_stAcpMgr.stHooks.pfGetMcpPort))
  {
    return 0u;
  }
  u16Port = g_stAcpMgr.stHooks.pfGetMcpPort(g_stAcpMgr.stHooks.pvUser);
  if ((0u == u16Port) || (pstSlot->i64ProjID <= 0) || (pstSlot->i64BotID <= 0))
  {
    return 0u;
  }
  pcSessKey = ('\0' != pstSlot->acNativeSessID[0]) ? pstSlot->acNativeSessID
                                                   : pstSlot->acWantedResumeSessID;
  memset(acTok, 0, sizeof(acTok));
  if (('\0' != pcSessKey[0]) &&
      (DM_TRUE == bf_acp__sess_token_lookup(pstSlot->i64ProjID, pstSlot->i64BotID, pcSessKey, acTok,
                                            sizeof(acTok))) &&
      (DM_TRUE == gate_token_is_active(acTok, pstSlot->i64ProjID, pstSlot->i64BotID)))
  {
    if (('\0' != pstSlot->acMcpToken[0]) && (0 != strcmp(pstSlot->acMcpToken, acTok)) &&
        (DM_FALSE == bf_acp__sess_token_is_tracked(pstSlot->acMcpToken)))
    {
      bf_acp__slot_revoke_mcp_token(pstSlot);
    }
    bf_acp__copy_str(pstSlot->acMcpToken, sizeof(pstSlot->acMcpToken), acTok);
    bf_acp__sess_token_upsert(pstSlot->i64ProjID, pstSlot->i64BotID, pstSlot->i64ConvID, pcSessKey,
                              acTok);
    dm_crypto_zero(acTok, sizeof(acTok));
    return u16Port;
  }
  dm_crypto_zero(acTok, sizeof(acTok));
  if (DM_OK != gate_token_issue(pstSlot->i64ProjID, pstSlot->i64BotID, acTok, sizeof(acTok)))
  {
    dm_crypto_zero(acTok, sizeof(acTok));
    return 0u;
  }
  if (('\0' != pstSlot->acMcpToken[0]) &&
      (DM_FALSE == bf_acp__sess_token_is_tracked(pstSlot->acMcpToken)))
  {
    bf_acp__slot_revoke_mcp_token(pstSlot);
  }
  bf_acp__copy_str(pstSlot->acMcpToken, sizeof(pstSlot->acMcpToken), acTok);
  if ('\0' != pcSessKey[0])
  {
    bf_acp__sess_token_upsert(pstSlot->i64ProjID, pstSlot->i64BotID, pstSlot->i64ConvID, pcSessKey,
                              acTok);
  }
  dm_crypto_zero(acTok, sizeof(acTok));
  return u16Port;
}

int bf_acp__append_mcp_servers(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                               dm_in const bf_acp_slot_st *pstSlot, dm_in uint16 u16McpPort)
{
  char acUrl[96];
  char acBearer[160];
  uint32 u32Emitted = 0u;
  int iRc = DM_OK;

  iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"mcpServers\":[");
  if ((DM_OK == iRc) && (u16McpPort > 0u) && (NULL != pstSlot) && ('\0' != pstSlot->acMcpToken[0]))
  {
    (void)snprintf(acUrl, sizeof(acUrl), "http://127.0.0.1:%u/mcp", (unsigned)u16McpPort);
    (void)snprintf(acBearer, sizeof(acBearer), "Bearer %s", pstSlot->acMcpToken);
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap,
                                 "{\"name\":\"botflow\",\"type\":\"http\",\"url\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, acUrl);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap,
                                   ",\"headers\":[{\"name\":\"Authorization\",\"value\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, acBearer);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "}]}");
      u32Emitted = 1u;
    }
    dm_crypto_zero(acBearer, sizeof(acBearer));
  }

  if (DM_OK == iRc)
  {
    iRc = bf_acp__append_ext_mcp_acp(ppcBuf, puLen, puCap, pstSlot, &u32Emitted);
  }

  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "],\"mode\":");
  }
  return iRc;
}

#define BF_ACP_PERM_WAIT_MAX 128u
#define BF_ACP_PERM_MODE_ACP 0u
#define BF_ACP_PERM_MODE_CODEX_DECISION 1u
#define BF_ACP_PERM_MODE_CODEX_PERMS 2u

typedef struct bf_acp_perm_wait
{
  bool_t bUsed;
  uint8 u8ReplyMode;
  char acTodoID[65];
  uint32 u32SlotID;
  uint32 u32SlotGen;
  int64 i64ReqID;
  char acStrID[64];
  char acAllowOnceOpt[64];
  char acAllowAlwaysOpt[64];
  char acRejectOpt[64];
  char acCodexPermsJson[512];
} bf_acp_perm_wait_st;

static bf_acp_perm_wait_st g_astAcpPermWaits[BF_ACP_PERM_WAIT_MAX];

static void bf_acp__send_codex_approval_resp(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64ReqID,
                                             dm_in const char *pcStrID, dm_in uint8 u8ReplyMode,
                                             dm_in const char *pcAction,
                                             dm_in const char *pcPermsJson)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iRc = DM_OK;

  if (NULL == pstSlot)
  {
    return;
  }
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
  if ((DM_OK == iRc) && (BF_ACP_PERM_MODE_CODEX_PERMS == u8ReplyMode))
  {
    bool_t bAlways =
        ((NULL != pcAction) && (0 == strcmp(pcAction, "allow_always"))) ? DM_TRUE : DM_FALSE;
    bool_t bAllow =
        ((DM_TRUE == bAlways) || ((NULL != pcAction) && ((0 == strcmp(pcAction, "allow_once")) ||
                                                         (0 == strcmp(pcAction, "approve")))))
            ? DM_TRUE
            : DM_FALSE;
    if (DM_TRUE == bAllow)
    {
      const char *pcGrant =
          ((NULL != pcPermsJson) && ('\0' != pcPermsJson[0])) ? pcPermsJson : "{}";
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"result\":{\"permissions\":");
      if (DM_OK == iRc)
      {
        iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, pcGrant);
      }
      if (DM_OK == iRc)
      {
        iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap,
                                     (DM_TRUE == bAlways) ? ",\"scope\":\"session\"}}"
                                                          : ",\"scope\":\"turn\"}}");
      }
    }
    else
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"result\":{\"permissions\":{}}}");
    }
  }
  else if (DM_OK == iRc)
  {
    const char *pcDecision = "decline";
    if ((NULL != pcAction) && (0 == strcmp(pcAction, "allow_always")))
    {
      pcDecision = "acceptForSession";
    }
    else if ((NULL != pcAction) &&
             ((0 == strcmp(pcAction, "allow_once")) || (0 == strcmp(pcAction, "approve"))))
    {
      pcDecision = "accept";
    }
    else if ((NULL == pcAction) || (0 == strcmp(pcAction, "cancel")) ||
             (0 == strcmp(pcAction, "expired")))
    {
      pcDecision = "cancel";
    }
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"result\":{\"decision\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcDecision);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}");
    }
  }
  if ((DM_OK == iRc) && (NULL != pcBuf) && (uLen > 0u))
  {
    (void)bf_acp__send_line(pstSlot, pcBuf, uLen);
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
}

static void bf_acp__send_perm_outcome(dm_io bf_acp_slot_st *pstSlot, dm_in int64 i64ReqID,
                                      dm_in const char *pcStrID, dm_in const char *pcChosenOpt)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  int iRc = DM_OK;

  if (NULL == pstSlot)
  {
    return;
  }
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
  if ((DM_OK == iRc) && (NULL != pcChosenOpt) && ('\0' != pcChosenOpt[0]))
  {
    iRc = bf_acp__sb_append_cstr(
        &pcBuf, &uLen, &uCap, ",\"result\":{\"outcome\":{\"outcome\":\"selected\",\"optionId\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcChosenOpt);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}}");
    }
  }
  else if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap,
                                 ",\"result\":{\"outcome\":{\"outcome\":\"cancelled\"}}}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf) && (uLen > 0u))
  {
    (void)bf_acp__send_line(pstSlot, pcBuf, uLen);
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
}

static bool_t bf_acp__extract_perm_options(dm_in const dm_json_val_t *pstRoot,
                                           dm_out bf_acp_perm_wait_st *pstOut)
{
  bool_t bHasAny = DM_FALSE;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < 16u; u32I++)
  {
    char acPtrId[64];
    char acPtrKind[64];
    const char *pcOptID = NULL;
    const char *pcKind = NULL;

    (void)snprintf(acPtrId, sizeof(acPtrId), "/params/options/%u/optionId", u32I);
    pcOptID = dm_json_str(pstRoot, acPtrId, NULL);
    if ((NULL == pcOptID) || ('\0' == pcOptID[0]))
    {
      (void)snprintf(acPtrId, sizeof(acPtrId), "/params/options/%u/id", u32I);
      pcOptID = dm_json_str(pstRoot, acPtrId, NULL);
    }
    if ((NULL == pcOptID) || ('\0' == pcOptID[0]))
    {
      break;
    }
    bHasAny = DM_TRUE;
    (void)snprintf(acPtrKind, sizeof(acPtrKind), "/params/options/%u/kind", u32I);
    pcKind = dm_json_str(pstRoot, acPtrKind, "");
    if (('\0' == pstOut->acAllowOnceOpt[0]) && (0 == strcmp(pcKind, "allow_once")))
    {
      bf_acp__copy_str(pstOut->acAllowOnceOpt, sizeof(pstOut->acAllowOnceOpt), pcOptID);
    }
    else if (('\0' == pstOut->acAllowAlwaysOpt[0]) && (0 == strcmp(pcKind, "allow_always")))
    {
      bf_acp__copy_str(pstOut->acAllowAlwaysOpt, sizeof(pstOut->acAllowAlwaysOpt), pcOptID);
    }
    else if (('\0' == pstOut->acRejectOpt[0]) &&
             ((0 == strcmp(pcKind, "reject_once")) || (0 == strcmp(pcKind, "reject_always")) ||
              (0 == strcmp(pcKind, "reject")) || (0 == strcmp(pcKind, "deny"))))
    {
      bf_acp__copy_str(pstOut->acRejectOpt, sizeof(pstOut->acRejectOpt), pcOptID);
    }
  }
  return bHasAny;
}

typedef struct bf_acp_perm_meta
{
  char acKind[32];
  char acTool[96];
  char acCmd[256];
  char acPath[512];
  char acScope[256];
  char acTitle[192];
  char acSummary[224];
} bf_acp_perm_meta_st;

static bool_t bf_acp__perm_ascii_ieq(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t uI = 0u;

  if ((NULL == pcA) || (NULL == pcB))
  {
    return DM_FALSE;
  }
  while (('\0' != pcA[uI]) && ('\0' != pcB[uI]))
  {
    char cA = pcA[uI];
    char cB = pcB[uI];
    if ((cA >= 'A') && (cA <= 'Z'))
    {
      cA = (char)(cA + ('a' - 'A'));
    }
    if ((cB >= 'A') && (cB <= 'Z'))
    {
      cB = (char)(cB + ('a' - 'A'));
    }
    if (cA != cB)
    {
      return DM_FALSE;
    }
    uI++;
  }
  return (pcA[uI] == pcB[uI]) ? DM_TRUE : DM_FALSE;
}

static void bf_acp__perm_utf8_trunc(dm_in const char *pcSrc, dm_in size_t uMaxBytes,
                                    dm_out char *pcDst, dm_in size_t uCap)
{
  size_t uLim = 0u;
  size_t uLen = 0u;

  if ((NULL == pcDst) || (0u == uCap))
  {
    return;
  }
  pcDst[0] = '\0';
  if ((NULL == pcSrc) || ('\0' == pcSrc[0]))
  {
    return;
  }
  uLim = (uMaxBytes < (uCap - 1u)) ? uMaxBytes : (uCap - 1u);
  uLen = strlen(pcSrc);
  if (uLen <= uLim)
  {
    memcpy(pcDst, pcSrc, uLen);
    pcDst[uLen] = '\0';
    return;
  }
  while ((uLim > 0u) && (0x80u == (((uint8)pcSrc[uLim]) & 0xC0u)))
  {
    uLim--;
  }
  if (uLim > 0u)
  {
    memcpy(pcDst, pcSrc, uLim);
  }
  pcDst[uLim] = '\0';
}

static const char *bf_acp__perm_first_str(dm_in const dm_json_val_t *pstRoot,
                                          dm_in const char *const *ppcPtrs, dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    const char *pcVal = dm_json_str(pstRoot, ppcPtrs[u32I], NULL);
    if ((NULL != pcVal) && ('\0' != pcVal[0]))
    {
      return pcVal;
    }
  }
  return NULL;
}

static bool_t bf_acp__is_ascii_alpha(dm_in char cCh)
{
  return (((cCh >= 'A') && (cCh <= 'Z')) || ((cCh >= 'a') && (cCh <= 'z'))) ? DM_TRUE : DM_FALSE;
}

static void bf_acp__perm_normalize_path(dm_in const char *pcRaw, dm_out char *pcOut,
                                        dm_in size_t uCap)
{
  const char *pcUse = pcRaw;
  size_t uI = 0u;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if ((NULL == pcUse) || ('\0' == pcUse[0]))
  {
    return;
  }
  if (0 == strncmp(pcUse, "file://", 7u))
  {
    pcUse += 7u;
    if ((0 == strncmp(pcUse, "localhost/", 10u)))
    {
      pcUse += 9u;
    }
    if (('/' == pcUse[0]) && (DM_TRUE == bf_acp__is_ascii_alpha(pcUse[1])) && (':' == pcUse[2]) &&
        (('/' == pcUse[3]) || ('\\' == pcUse[3])))
    {
      pcUse += 1u;
    }
  }
  bf_acp__copy_str(pcOut, uCap, pcUse);
  if ((DM_TRUE == bf_acp__is_ascii_alpha(pcOut[0])) && (':' == pcOut[1]) &&
      (('\\' == pcOut[2]) || ('/' == pcOut[2])))
  {
    for (uI = 2u; '\0' != pcOut[uI]; uI++)
    {
      if ('\\' == pcOut[uI])
      {
        pcOut[uI] = '/';
      }
    }
  }
}

static const char *bf_acp__perm_path_basename(dm_in const char *pcPath)
{
  const char *pcS1 = NULL;
  const char *pcS2 = NULL;
  const char *pcLast = NULL;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return "";
  }
  pcS1 = strrchr(pcPath, '/');
  pcS2 = strrchr(pcPath, '\\');
  pcLast = pcS1;
  if ((NULL != pcS2) && ((NULL == pcLast) || (pcS2 > pcLast)))
  {
    pcLast = pcS2;
  }
  return ((NULL != pcLast) && ('\0' != pcLast[1])) ? (pcLast + 1) : pcPath;
}

static bool_t bf_acp__perm_is_readonly_file_op(dm_in const bf_acp_perm_meta_st *pstMeta)
{
  if ((NULL == pstMeta) || ('\0' != pstMeta->acCmd[0]) || ('\0' == pstMeta->acPath[0]))
  {
    return DM_FALSE;
  }
  if ('\0' != pstMeta->acKind[0])
  {
    return bf_acp__perm_ascii_ieq(pstMeta->acKind, "read");
  }
  if ((DM_TRUE == bf_acp__perm_ascii_ieq(pstMeta->acTool, "read")) ||
      (DM_TRUE == bf_acp__perm_ascii_ieq(pstMeta->acTool, "read_file")) ||
      (DM_TRUE == bf_acp__perm_ascii_ieq(pstMeta->acTool, "view_file")) ||
      (DM_TRUE == bf_acp__perm_ascii_ieq(pstMeta->acTool, "read_text_file")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_acp__perm_is_managed_attach_read(dm_in const bf_acp_perm_meta_st *pstMeta,
                                                  dm_in bool_t bDangerous)
{
  char acAttachDir[896];
  char acResolved[1024];

  if ((DM_TRUE == bDangerous) || (DM_FALSE == bf_acp__perm_is_readonly_file_op(pstMeta)))
  {
    return DM_FALSE;
  }
  memset(acAttachDir, 0, sizeof(acAttachDir));
  memset(acResolved, 0, sizeof(acResolved));
  if (DM_FALSE == bf_biz_tool_get_managed_attach_dir(acAttachDir, sizeof(acAttachDir)))
  {
    return DM_FALSE;
  }
  if (DM_OK == bf_biz_tool_check_workspace_path(acAttachDir, pstMeta->acPath, acResolved,
                                                sizeof(acResolved)))
  {
    BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "MCP_ATTACH_AUTO_READ"}), "path=%s", acResolved);
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf_acp__extract_perm_meta(dm_in const dm_json_val_t *pstRoot,
                                      dm_out bf_acp_perm_meta_st *pstOut)
{
  static const char *const s_apcCmdPtrs[] = {"/params/toolCall/rawInput/command",
                                             "/params/toolCall/rawInput/cmd"};
  static const char *const s_apcPathPtrs[] = {
      "/params/toolCall/rawInput/file_path",    "/params/toolCall/rawInput/path",
      "/params/toolCall/rawInput/filePath",     "/params/toolCall/rawInput/target_file",
      "/params/toolCall/rawInput/AbsolutePath", "/params/toolCall/rawInput/absolute_path",
      "/params/toolCall/locations/0/path",      "/params/toolCall/rawInput/uri",
      "/params/toolCall/locations/0/uri"};
  static const char *const s_apcTitlePtrs[] = {"/params/toolCall/title", "/params/title",
                                               "/params/toolCall/name", "/params/toolCall/kind"};
  static const char *const s_apcToolPtrs[] = {"/params/toolCall/name", "/params/toolCall/title",
                                              "/params/toolCall/kind"};
  const char *pcKind = dm_json_str(pstRoot, "/params/toolCall/kind", "");
  const char *pcCmd =
      bf_acp__perm_first_str(pstRoot, s_apcCmdPtrs, (uint32)ARRAY_SIZE(s_apcCmdPtrs));
  const char *pcPath =
      bf_acp__perm_first_str(pstRoot, s_apcPathPtrs, (uint32)ARRAY_SIZE(s_apcPathPtrs));
  const char *pcTitle =
      bf_acp__perm_first_str(pstRoot, s_apcTitlePtrs, (uint32)ARRAY_SIZE(s_apcTitlePtrs));
  const char *pcTool =
      bf_acp__perm_first_str(pstRoot, s_apcToolPtrs, (uint32)ARRAY_SIZE(s_apcToolPtrs));
  char acPrev[160];

  memset(pstOut, 0, sizeof(*pstOut));
  bf_acp__copy_str(pstOut->acKind, sizeof(pstOut->acKind), (NULL != pcKind) ? pcKind : "");
  bf_acp__copy_str(pstOut->acTool, sizeof(pstOut->acTool), (NULL != pcTool) ? pcTool : "acp_perm");
  if (NULL != pcCmd)
  {
    bf_acp__copy_str(pstOut->acCmd, sizeof(pstOut->acCmd), pcCmd);
  }
  if (NULL != pcPath)
  {
    bf_acp__perm_normalize_path(pcPath, pstOut->acPath, sizeof(pstOut->acPath));
  }
  bf_acp__copy_str(pstOut->acTitle, sizeof(pstOut->acTitle),
                   (NULL != pcTitle) ? pcTitle : "ACP permission request");

  if ('\0' != pstOut->acCmd[0])
  {
    bf_acp__copy_str(pstOut->acScope, sizeof(pstOut->acScope), pstOut->acCmd);
    bf_acp__perm_utf8_trunc(pstOut->acCmd, 120u, acPrev, sizeof(acPrev));
    (void)snprintf(pstOut->acSummary, sizeof(pstOut->acSummary), "执行命令: %s", acPrev);
    if (('\0' == pstOut->acKind[0]))
    {
      bf_acp__copy_str(pstOut->acKind, sizeof(pstOut->acKind), "execute");
    }
  }
  else if ('\0' != pstOut->acPath[0])
  {
    const char *pcActVerb = "访问文件";
    const char *pcScopeVerb = ('\0' != pstOut->acKind[0]) ? pstOut->acKind : "file";
    if (DM_TRUE == bf_acp__perm_is_readonly_file_op(pstOut))
    {
      pcActVerb = "读取文件";
    }
    else if ((DM_TRUE == bf_acp__perm_ascii_ieq(pstOut->acKind, "edit")) ||
             (DM_TRUE == bf_acp__perm_ascii_ieq(pstOut->acKind, "write")))
    {
      pcActVerb = "修改文件";
    }
    else if (DM_TRUE == bf_acp__perm_ascii_ieq(pstOut->acKind, "delete"))
    {
      pcActVerb = "删除文件";
    }
    (void)snprintf(pstOut->acScope, sizeof(pstOut->acScope), "%s %s", pcScopeVerb, pstOut->acPath);
    bf_acp__perm_utf8_trunc(pstOut->acPath, 140u, acPrev, sizeof(acPrev));
    (void)snprintf(pstOut->acSummary, sizeof(pstOut->acSummary), "%s: %s", pcActVerb, acPrev);
    if ((DM_TRUE == bf_acp__perm_ascii_ieq(pstOut->acTitle, "read")) ||
        (DM_TRUE == bf_acp__perm_ascii_ieq(pstOut->acTitle, "ACP permission request")))
    {
      (void)snprintf(pstOut->acTitle, sizeof(pstOut->acTitle), "%s: %s", pcActVerb,
                     bf_acp__perm_path_basename(pstOut->acPath));
    }
  }
  else
  {
    bf_acp__copy_str(pstOut->acScope, sizeof(pstOut->acScope), pstOut->acTitle);
    bf_acp__perm_utf8_trunc(pstOut->acTitle, 140u, acPrev, sizeof(acPrev));
    (void)snprintf(pstOut->acSummary, sizeof(pstOut->acSummary), "请求权限: %s", acPrev);
  }
  if ('\0' == pstOut->acKind[0])
  {
    bf_acp__copy_str(pstOut->acKind, sizeof(pstOut->acKind), "other");
  }
}

static void bf_acp__build_perm_options_json(dm_in const bf_acp_perm_meta_st *pstMeta,
                                            dm_in bool_t bDangerous, dm_out char *pcOut,
                                            dm_in size_t uCap)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uBufCap = 0u;
  char acDet[128];
  char acTool[48];
  char acCmd[96];
  char acPath[128];
  char acScope[96];
  int iRc = DM_OK;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  bf_acp__perm_utf8_trunc(pstMeta->acSummary, 108u, acDet, sizeof(acDet));
  bf_acp__perm_utf8_trunc(pstMeta->acTool, 40u, acTool, sizeof(acTool));
  bf_acp__perm_utf8_trunc(pstMeta->acCmd, 88u, acCmd, sizeof(acCmd));
  bf_acp__perm_utf8_trunc(pstMeta->acPath, 108u, acPath, sizeof(acPath));
  bf_acp__perm_utf8_trunc(pstMeta->acScope, 88u, acScope, sizeof(acScope));

  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uBufCap, "{\"summary\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uBufCap, acDet);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uBufCap, ",\"detail\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uBufCap, acDet);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uBufCap, ",\"action\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uBufCap, pstMeta->acKind);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uBufCap, ",\"tool\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uBufCap, acTool);
  if ((DM_OK == iRc) && ('\0' != acCmd[0]))
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uBufCap, ",\"command\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uBufCap, acCmd);
  }
  if ((DM_OK == iRc) && ('\0' != acPath[0]))
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uBufCap, ",\"path\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uBufCap, acPath);
  }
  if ((DM_OK == iRc) && ('\0' != acScope[0]))
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uBufCap, ",\"scope_pattern\":");
    if (DM_OK == iRc)
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uBufCap, acScope);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uBufCap,
                                 (DM_TRUE == bDangerous) ? ",\"dangerous\":true}"
                                                         : ",\"dangerous\":false}");
  }

  if ((DM_OK == iRc) && (NULL != pcBuf) && (uLen < uCap))
  {
    memcpy(pcOut, pcBuf, uLen + 1u);
    dm_free_tag(pcBuf);
    return;
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
    pcBuf = NULL;
  }
  /* 兜底紧凑格式：绝不产出裸 "{}"，且严格保证合法 JSON 不截断 */
  uLen = 0u;
  uBufCap = 0u;
  bf_acp__perm_utf8_trunc(pstMeta->acSummary, 64u, acDet, sizeof(acDet));
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uBufCap, "{\"detail\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uBufCap, acDet);
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uBufCap, ",\"action\":");
  if (DM_OK == iRc)
    iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uBufCap, pstMeta->acKind);
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uBufCap,
                                 (DM_TRUE == bDangerous) ? ",\"dangerous\":true}"
                                                         : ",\"dangerous\":false}");
  }
  if ((DM_OK == iRc) && (NULL != pcBuf) && (uLen < uCap))
  {
    memcpy(pcOut, pcBuf, uLen + 1u);
  }
  else
  {
    bf_acp__copy_str(pcOut, uCap, "{\"detail\":\"ACP permission request\",\"dangerous\":false}");
  }
  if (NULL != pcBuf)
  {
    dm_free_tag(pcBuf);
  }
}

static void bf_acp__perm_presence_wait(dm_in const bf_acp_slot_st *pstSlot,
                                       dm_in const char *pcTodoID)
{
  bf_push_presence_set_st stPres;

  if ((NULL == pstSlot) || (pstSlot->i64BotID <= 0) || (NULL == pcTodoID) || ('\0' == pcTodoID[0]))
  {
    return;
  }
  memset(&stPres, 0, sizeof(stPres));
  stPres.i64BotID = pstSlot->i64BotID;
  stPres.eState = BF_BOT_ST_WAITING_USER;
  stPres.i64ActiveTurnID = pstSlot->i64ActiveTurnID;
  stPres.i64ActiveConvID = pstSlot->i64ConvID;
  stPres.pcWaitKind = "approval";
  stPres.pcWaitRefID = pcTodoID;
  (void)push_presence_set(&stPres);
}

static void bf_acp__perm_presence_resume(dm_in const bf_acp_slot_st *pstSlot,
                                         dm_in const char *pcTodoID)
{
  bf_push_presence_st stCur;
  bf_push_presence_set_st stNext;

  if ((NULL == pstSlot) || (pstSlot->i64BotID <= 0))
  {
    return;
  }
  memset(&stCur, 0, sizeof(stCur));
  if ((DM_OK != push_presence_get(pstSlot->i64BotID, &stCur)) ||
      (BF_BOT_ST_WAITING_USER != stCur.eState))
  {
    return;
  }
  if ((NULL != pcTodoID) && ('\0' != pcTodoID[0]) && ('\0' != stCur.acWaitRefID[0]) &&
      (0 != strcmp(stCur.acWaitRefID, pcTodoID)))
  {
    return;
  }
  memset(&stNext, 0, sizeof(stNext));
  stNext.i64BotID = pstSlot->i64BotID;
  stNext.eState = BF_BOT_ST_THINKING;
  stNext.i64ActiveTurnID =
      (pstSlot->i64ActiveTurnID > 0) ? pstSlot->i64ActiveTurnID : stCur.i64ActiveTurnID;
  stNext.i64ActiveConvID = (pstSlot->i64ConvID > 0) ? pstSlot->i64ConvID : stCur.i64ActiveConvID;
  stNext.pcExecDeviceID = stCur.acExecDeviceID;
  (void)push_presence_set(&stNext);
}

void bf_acp__perm_waits_clear_slot(dm_in uint32 u32SlotID)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_PERM_WAIT_MAX; u32I++)
  {
    if ((DM_TRUE == g_astAcpPermWaits[u32I].bUsed) &&
        ((0u == u32SlotID) || (g_astAcpPermWaits[u32I].u32SlotID == u32SlotID)))
    {
      memset(&g_astAcpPermWaits[u32I], 0, sizeof(g_astAcpPermWaits[u32I]));
    }
  }
}

bool_t bf_acp__perm_waits_has_slot(dm_in uint32 u32SlotID)
{
  uint32 u32I = 0u;

  if (0u == u32SlotID)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_PERM_WAIT_MAX; u32I++)
  {
    if ((DM_TRUE == g_astAcpPermWaits[u32I].bUsed) &&
        (g_astAcpPermWaits[u32I].u32SlotID == u32SlotID))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf_acp__perm_wait_cancel_notify_slot(dm_in const bf_acp_perm_wait_st *pstW)
{
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_proc_st *pstProc = NULL;

  if ((NULL == pstW) || (0u == pstW->u32SlotID) || (pstW->u32SlotID > BF_ACP_SLOT_MAX))
  {
    return;
  }
  pstSlot = &g_stAcpMgr.astSlots[pstW->u32SlotID - 1u];
  if ((DM_TRUE != pstSlot->bUsed) || (pstSlot->u32Gen != pstW->u32SlotGen))
  {
    return;
  }
  pstProc = bf_acp__slot_proc(pstSlot);
  if ((NULL == pstProc) || (DM_TRUE != pstProc->bUsed) || (BF_ACP_ST_READY != pstProc->eState) ||
      (BF_PROC_H_INVALID == pstProc->hProc))
  {
    return;
  }
  if (BF_ACP_PERM_MODE_ACP != pstW->u8ReplyMode)
  {
    bf_acp__send_codex_approval_resp(pstSlot, pstW->i64ReqID, pstW->acStrID, pstW->u8ReplyMode,
                                     "cancel", NULL);
  }
  else
  {
    bf_acp__send_perm_outcome(pstSlot, pstW->i64ReqID, pstW->acStrID, NULL);
  }
}

void bf_acp__perm_waits_cancel_slot(dm_in uint32 u32SlotID, dm_in const char *pcReason)
{
  uint32 u32I = 0u;
  const char *pcNote = ((NULL != pcReason) && ('\0' != pcReason[0])) ? pcReason : "turn_cancelled";

  for (u32I = 0u; u32I < BF_ACP_PERM_WAIT_MAX; u32I++)
  {
    bf_acp_perm_wait_st stW;

    if ((DM_TRUE != g_astAcpPermWaits[u32I].bUsed) ||
        ((0u != u32SlotID) && (g_astAcpPermWaits[u32I].u32SlotID != u32SlotID)))
    {
      continue;
    }
    stW = g_astAcpPermWaits[u32I];
    memset(&g_astAcpPermWaits[u32I], 0, sizeof(g_astAcpPermWaits[u32I]));
    bf_acp__perm_wait_cancel_notify_slot(&stW);
    if ('\0' != stW.acTodoID[0])
    {
      (void)gate_todo_cancel(stW.acTodoID, pcNote);
    }
  }
}

void bf_acp__handle_perm_request(dm_io bf_acp_slot_st *pstSlot, dm_in const dm_json_val_t *pstRoot,
                                 dm_in int64 i64ReqID, dm_in const char *pcStrID)
{
  bf_acp_perm_wait_st stWait;
  bf_acp_perm_meta_st stMeta;
  bf_sec_scope_norm_st stNorm;
  bf_sec_todo_req_st stTodo;
  char acOptionsJson[512];
  char acTodoID[65];
  uint32 u32FreeIdx = BF_ACP_PERM_WAIT_MAX;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (NULL == pstRoot))
  {
    return;
  }
  memset(&stWait, 0, sizeof(stWait));
  if (DM_FALSE == bf_acp__extract_perm_options(pstRoot, &stWait))
  {
    bf_acp__send_perm_outcome(pstSlot, i64ReqID, pcStrID, NULL);
    return;
  }
  if (DM_TRUE == pstSlot->bCancellingTurn)
  {
    bf_acp__send_perm_outcome(pstSlot, i64ReqID, pcStrID, NULL);
    return;
  }
  bf_acp__extract_perm_meta(pstRoot, &stMeta);
  if ((DM_TRUE == pstSlot->bRestrictSubagents) &&
      (DM_TRUE == bf_acp__guard_is_blocked_subagent_tool(stMeta.acTool)))
  {
    bf_acp__guard_send_perm_reject(pstSlot, i64ReqID, pcStrID,
                                   ('\0' != stWait.acRejectOpt[0]) ? stWait.acRejectOpt : NULL,
                                   stMeta.acTool);
    return;
  }
  memset(&stNorm, 0, sizeof(stNorm));
  (void)gate_scope_normalize(stMeta.acScope, &stNorm);

  if ((DM_FALSE == stNorm.bDangerous) &&
      ((DM_TRUE == pstSlot->bSkipPerms) ||
       (DM_TRUE == gate_grant_match(pstSlot->i64ProjID, pstSlot->i64BotID, stMeta.acScope)) ||
       (DM_TRUE == bf_acp__perm_is_managed_attach_read(&stMeta, stNorm.bDangerous))))
  {
    const char *pcAutoOpt =
        ('\0' != stWait.acAllowOnceOpt[0]) ? stWait.acAllowOnceOpt : stWait.acAllowAlwaysOpt;
    bf_acp__send_perm_outcome(pstSlot, i64ReqID, pcStrID, pcAutoOpt);
    return;
  }

  for (u32I = 0u; u32I < BF_ACP_PERM_WAIT_MAX; u32I++)
  {
    if (DM_FALSE == g_astAcpPermWaits[u32I].bUsed)
    {
      u32FreeIdx = u32I;
      break;
    }
  }
  if (BF_ACP_PERM_WAIT_MAX == u32FreeIdx)
  {
    bf_acp__send_perm_outcome(pstSlot, i64ReqID, pcStrID,
                              ('\0' != stWait.acRejectOpt[0]) ? stWait.acRejectOpt : NULL);
    return;
  }

  bf_acp__build_perm_options_json(&stMeta, stNorm.bDangerous, acOptionsJson, sizeof(acOptionsJson));
  memset(&stTodo, 0, sizeof(stTodo));
  acTodoID[0] = '\0';
  stTodo.eKind = BF_SEC_TODO_ACP_PERM;
  stTodo.i64ProjID = pstSlot->i64ProjID;
  stTodo.i64ConvID = pstSlot->i64ConvID;
  stTodo.i64BotID = pstSlot->i64BotID;
  stTodo.i64TurnID = pstSlot->i64ActiveTurnID;
  stTodo.u32ReplyLinkID = BF_SEC_REPLY_LINK_ACP_PERM;
  stTodo.pcTitle = stMeta.acTitle;
  stTodo.pcScopePattern = stMeta.acScope;
  stTodo.pcOptionsJson = acOptionsJson;
  iRc = gate_todo_open(&stTodo, acTodoID, sizeof(acTodoID));
  if (DM_OK != iRc)
  {
    bf_acp__send_perm_outcome(pstSlot, i64ReqID, pcStrID,
                              ('\0' != stWait.acRejectOpt[0]) ? stWait.acRejectOpt : NULL);
    return;
  }

  stWait.bUsed = DM_TRUE;
  bf_acp__copy_str(stWait.acTodoID, sizeof(stWait.acTodoID), acTodoID);
  stWait.u32SlotID = pstSlot->u32SlotID;
  stWait.u32SlotGen = pstSlot->u32Gen;
  stWait.i64ReqID = i64ReqID;
  bf_acp__copy_str(stWait.acStrID, sizeof(stWait.acStrID), (NULL != pcStrID) ? pcStrID : "");
  g_astAcpPermWaits[u32FreeIdx] = stWait;
  bf_acp__perm_presence_wait(pstSlot, acTodoID);
}

void bf_acp_on_todo_reply(dm_in const char *pcTodoID, dm_in const char *pcAction,
                          dm_in const char *pcAnswerJson)
{
  uint32 u32I = 0u;

  (void)pcAnswerJson;
  if ((NULL == pcTodoID) || ('\0' == pcTodoID[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_PERM_WAIT_MAX; u32I++)
  {
    bf_acp_perm_wait_st stW;
    bf_acp_slot_st *pstSlot = NULL;
    const char *pcOpt = NULL;

    if ((DM_TRUE != g_astAcpPermWaits[u32I].bUsed) ||
        (0 != strcmp(g_astAcpPermWaits[u32I].acTodoID, pcTodoID)))
    {
      continue;
    }
    stW = g_astAcpPermWaits[u32I];
    memset(&g_astAcpPermWaits[u32I], 0, sizeof(g_astAcpPermWaits[u32I]));
    if ((0u == stW.u32SlotID) || (stW.u32SlotID > BF_ACP_SLOT_MAX))
    {
      return;
    }
    pstSlot = &g_stAcpMgr.astSlots[stW.u32SlotID - 1u];
    if ((DM_TRUE != pstSlot->bUsed) || (pstSlot->u32Gen != stW.u32SlotGen))
    {
      return;
    }
    bf_acp__perm_presence_resume(pstSlot, pcTodoID);
    if (BF_ACP_PERM_MODE_ACP != stW.u8ReplyMode)
    {
      bf_acp__send_codex_approval_resp(pstSlot, stW.i64ReqID, stW.acStrID, stW.u8ReplyMode,
                                       pcAction, stW.acCodexPermsJson);
      return;
    }
    if ((NULL != pcAction) && (0 == strcmp(pcAction, "allow_always")))
    {
      pcOpt = ('\0' != stW.acAllowAlwaysOpt[0]) ? stW.acAllowAlwaysOpt : stW.acAllowOnceOpt;
    }
    else if ((NULL != pcAction) &&
             ((0 == strcmp(pcAction, "allow_once")) || (0 == strcmp(pcAction, "approve"))))
    {
      pcOpt = ('\0' != stW.acAllowOnceOpt[0]) ? stW.acAllowOnceOpt : stW.acAllowAlwaysOpt;
    }
    else
    {
      pcOpt = ('\0' != stW.acRejectOpt[0]) ? stW.acRejectOpt : NULL;
    }
    bf_acp__send_perm_outcome(pstSlot, stW.i64ReqID, stW.acStrID, pcOpt);
    return;
  }
}

static int bf_acp__append_codex_fs_arr(dm_in const dm_json_val_t *pstRoot,
                                       dm_in const char *pcField, dm_in bool_t bComma,
                                       dm_io char **ppcBuf, dm_io size_t *puLen,
                                       dm_io size_t *puCap)
{
  char acPtr[96];
  uint32 u32K = 0u;
  int iRc = DM_OK;

  if (DM_TRUE == bComma)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
  }
  if (DM_OK == iRc)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "\"%s\":[", pcField);
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, acPtr);
  }
  for (u32K = 0u; (DM_OK == iRc) && (u32K < 8u); u32K++)
  {
    const char *pcP = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/params/permissions/fileSystem/%s/%u", pcField,
                   (unsigned)u32K);
    pcP = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcP)
    {
      break;
    }
    if (u32K > 0u)
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, pcP);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "]");
  }
  return iRc;
}

static void bf_acp__extract_codex_perms_json(dm_in const dm_json_val_t *pstRoot, dm_out char *pcOut,
                                             dm_in size_t uCap)
{
  char *pcRaw = NULL;
  size_t uRawLen = 0u;
  size_t uRawCap = 0u;
  bool_t bNeedComma = DM_FALSE;
  bool_t bHasRead = (NULL != dm_json_str(pstRoot, "/params/permissions/fileSystem/read/0", NULL))
                        ? DM_TRUE
                        : DM_FALSE;
  bool_t bHasWrite = (NULL != dm_json_str(pstRoot, "/params/permissions/fileSystem/write/0", NULL))
                         ? DM_TRUE
                         : DM_FALSE;
  int iRc = bf_acp__sb_append_cstr(&pcRaw, &uRawLen, &uRawCap, "{");

  if ((DM_OK == iRc) &&
      (DM_TRUE == dm_json_bool(pstRoot, "/params/permissions/network/enabled", DM_FALSE)))
  {
    iRc = bf_acp__sb_append_cstr(&pcRaw, &uRawLen, &uRawCap, "\"network\":{\"enabled\":true}");
    bNeedComma = DM_TRUE;
  }
  if ((DM_OK == iRc) && ((DM_TRUE == bHasRead) || (DM_TRUE == bHasWrite)))
  {
    if (DM_TRUE == bNeedComma)
    {
      iRc = bf_acp__sb_append_cstr(&pcRaw, &uRawLen, &uRawCap, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcRaw, &uRawLen, &uRawCap, "\"fileSystem\":{");
    }
    if ((DM_OK == iRc) && (DM_TRUE == bHasRead))
    {
      iRc = bf_acp__append_codex_fs_arr(pstRoot, "read", DM_FALSE, &pcRaw, &uRawLen, &uRawCap);
    }
    if ((DM_OK == iRc) && (DM_TRUE == bHasWrite))
    {
      iRc = bf_acp__append_codex_fs_arr(pstRoot, "write", bHasRead, &pcRaw, &uRawLen, &uRawCap);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcRaw, &uRawLen, &uRawCap, "}");
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcRaw, &uRawLen, &uRawCap, "}");
  }
  bf_acp__copy_str(pcOut, uCap, ((DM_OK == iRc) && (NULL != pcRaw)) ? pcRaw : "{}");
  if (NULL != pcRaw)
  {
    dm_free_tag(pcRaw);
  }
}

void bf_acp__handle_codex_approval_req(dm_io bf_acp_slot_st *pstSlot,
                                       dm_in const dm_json_val_t *pstRoot, dm_in int64 i64ReqID,
                                       dm_in const char *pcStrID, dm_in const char *pcMethod)
{
  bf_acp_perm_meta_st stMeta;
  bf_sec_scope_norm_st stNorm;
  bf_sec_todo_req_st stTodo;
  bf_acp_perm_wait_st stWait;
  char acOptionsJson[512];
  char acTodoID[65];
  uint8 u8Mode = BF_ACP_PERM_MODE_CODEX_DECISION;
  uint32 u32FreeIdx = BF_ACP_PERM_WAIT_MAX;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pstSlot) || (NULL == pstRoot) || (NULL == pcMethod))
  {
    return;
  }
  memset(&stMeta, 0, sizeof(stMeta));
  memset(&stNorm, 0, sizeof(stNorm));
  memset(&stWait, 0, sizeof(stWait));

  if (0 == strcmp(pcMethod, "item/permissions/requestApproval"))
  {
    const char *pcCwd = dm_json_str(pstRoot, "/params/cwd", "");
    const char *pcReason = dm_json_str(pstRoot, "/params/reason", "Codex permissions request");
    u8Mode = BF_ACP_PERM_MODE_CODEX_PERMS;
    bf_acp__copy_str(stMeta.acKind, sizeof(stMeta.acKind), "permissions");
    bf_acp__copy_str(stMeta.acTool, sizeof(stMeta.acTool), "codex.permissions");
    bf_acp__copy_str(stMeta.acPath, sizeof(stMeta.acPath), pcCwd);
    bf_acp__copy_str(stMeta.acTitle, sizeof(stMeta.acTitle), pcReason);
    bf_acp__copy_str(stMeta.acScope, sizeof(stMeta.acScope), ('\0' != pcCwd[0]) ? pcCwd : pcReason);
    bf_acp__copy_str(stMeta.acSummary, sizeof(stMeta.acSummary), pcReason);
    bf_acp__extract_codex_perms_json(pstRoot, stWait.acCodexPermsJson,
                                     sizeof(stWait.acCodexPermsJson));
  }
  else if (0 == strcmp(pcMethod, "item/fileChange/requestApproval"))
  {
    const char *pcRoot = dm_json_str(pstRoot, "/params/grantRoot", "");
    const char *pcReason = dm_json_str(pstRoot, "/params/reason", "Codex file change approval");
    bf_acp__copy_str(stMeta.acKind, sizeof(stMeta.acKind), "edit");
    bf_acp__copy_str(stMeta.acTool, sizeof(stMeta.acTool), "fileChange");
    bf_acp__copy_str(stMeta.acPath, sizeof(stMeta.acPath), pcRoot);
    bf_acp__copy_str(stMeta.acTitle, sizeof(stMeta.acTitle), pcReason);
    bf_acp__copy_str(stMeta.acScope, sizeof(stMeta.acScope),
                     ('\0' != pcRoot[0]) ? pcRoot : "fileChange");
    bf_acp__copy_str(stMeta.acSummary, sizeof(stMeta.acSummary), pcReason);
  }
  else
  {
    const char *pcCmd = dm_json_str(pstRoot, "/params/command", "");
    const char *pcCwd = dm_json_str(pstRoot, "/params/cwd", "");
    const char *pcReason = dm_json_str(pstRoot, "/params/reason", "");
    bf_acp__copy_str(stMeta.acKind, sizeof(stMeta.acKind), "execute");
    bf_acp__copy_str(stMeta.acTool, sizeof(stMeta.acTool), "commandExecution");
    bf_acp__copy_str(stMeta.acCmd, sizeof(stMeta.acCmd), pcCmd);
    bf_acp__copy_str(stMeta.acPath, sizeof(stMeta.acPath), pcCwd);
    bf_acp__copy_str(stMeta.acTitle, sizeof(stMeta.acTitle),
                     ('\0' != pcReason[0]) ? pcReason
                                           : (('\0' != pcCmd[0]) ? pcCmd : "Codex command"));
    bf_acp__copy_str(stMeta.acScope, sizeof(stMeta.acScope),
                     ('\0' != pcCmd[0]) ? pcCmd : "commandExecution");
    bf_acp__copy_str(stMeta.acSummary, sizeof(stMeta.acSummary),
                     ('\0' != pcCmd[0]) ? pcCmd : stMeta.acTitle);
  }

  if (DM_TRUE == pstSlot->bCancellingTurn)
  {
    bf_acp__send_codex_approval_resp(pstSlot, i64ReqID, pcStrID, u8Mode, "cancel", NULL);
    return;
  }
  (void)gate_scope_normalize(stMeta.acScope, &stNorm);
  if ((DM_FALSE == stNorm.bDangerous) &&
      ((DM_TRUE == pstSlot->bSkipPerms) ||
       (DM_TRUE == gate_grant_match(pstSlot->i64ProjID, pstSlot->i64BotID, stMeta.acScope))))
  {
    bf_acp__send_codex_approval_resp(pstSlot, i64ReqID, pcStrID, u8Mode, "allow_once",
                                     stWait.acCodexPermsJson);
    return;
  }

  for (u32I = 0u; u32I < BF_ACP_PERM_WAIT_MAX; u32I++)
  {
    if (DM_FALSE == g_astAcpPermWaits[u32I].bUsed)
    {
      u32FreeIdx = u32I;
      break;
    }
  }
  if (BF_ACP_PERM_WAIT_MAX == u32FreeIdx)
  {
    bf_acp__send_codex_approval_resp(pstSlot, i64ReqID, pcStrID, u8Mode, "reject", NULL);
    return;
  }

  bf_acp__build_perm_options_json(&stMeta, stNorm.bDangerous, acOptionsJson, sizeof(acOptionsJson));
  memset(&stTodo, 0, sizeof(stTodo));
  acTodoID[0] = '\0';
  stTodo.eKind = BF_SEC_TODO_ACP_PERM;
  stTodo.i64ProjID = pstSlot->i64ProjID;
  stTodo.i64ConvID = pstSlot->i64ConvID;
  stTodo.i64BotID = pstSlot->i64BotID;
  stTodo.i64TurnID = pstSlot->i64ActiveTurnID;
  stTodo.u32ReplyLinkID = BF_SEC_REPLY_LINK_ACP_PERM;
  stTodo.pcTitle = stMeta.acTitle;
  stTodo.pcScopePattern = stMeta.acScope;
  stTodo.pcOptionsJson = acOptionsJson;
  iRc = gate_todo_open(&stTodo, acTodoID, sizeof(acTodoID));
  if (DM_OK != iRc)
  {
    bf_acp__send_codex_approval_resp(pstSlot, i64ReqID, pcStrID, u8Mode, "reject", NULL);
    return;
  }

  stWait.bUsed = DM_TRUE;
  stWait.u8ReplyMode = u8Mode;
  bf_acp__copy_str(stWait.acTodoID, sizeof(stWait.acTodoID), acTodoID);
  stWait.u32SlotID = pstSlot->u32SlotID;
  stWait.u32SlotGen = pstSlot->u32Gen;
  stWait.i64ReqID = i64ReqID;
  bf_acp__copy_str(stWait.acStrID, sizeof(stWait.acStrID), (NULL != pcStrID) ? pcStrID : "");
  g_astAcpPermWaits[u32FreeIdx] = stWait;
  bf_acp__perm_presence_wait(pstSlot, acTodoID);
}
