/**
 ******************************************************************************
 * @file    bf_api_mcp_chat_history.c
 * @brief   BF-724 全项目/全角色只读聊天与会话历史 MCP 工具实现：
 *          - botflow_chat_history_discover（跨项目发现会话/成员/本地 Session）
 *          - botflow_chat_history_read（按 conv_id / session_id / bot_id 分页读取）
 *          严格遵守 BF-ARCH-01/02/05：零 SQL，零写表，零唤醒，零 Vault 读取，
 *          统一复用 L1 bf_dfx_redact_text_inplace 脱敏并剥离附件宿主机路径。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.chat_history"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat_history_ro.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_dfx_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_MCP_HIST_BODY_MIN 128u
#define BF_MCP_HIST_BODY_DEF 2000u
#define BF_MCP_HIST_BODY_MAX 8000u
#define BF_MCP_HIST_TOTAL_MIN 2048u
#define BF_MCP_HIST_TOTAL_DEF 24000u
#define BF_MCP_HIST_TOTAL_MAX 65536u
#define BF_MCP_HIST_THINK_MAX 1000u
#define BF_MCP_HIST_ATT_MAX 32u

typedef struct bf_mcp_proj_name_ent
{
  int64 i64ProjID;
  char acName[128];
} bf_mcp_proj_name_ent_st;

typedef struct bf_mcp_hist_discover_ctx
{
  dm_conn_id_t u64ConnID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  char acSessionID[160];
  char acKind[32];
  bool_t bIncludeDissolved;
  bool_t bIncludeRetired;
  char acQuery[128];
  uint32 u32Limit;
  uint32 u32Offset;
  bf_mcp_proj_name_ent_st *pastProjs;
  uint32 u32ProjCount;
} bf_mcp_hist_discover_ctx_st;

typedef struct bf_mcp_hist_read_ctx
{
  dm_conn_id_t u64ConnID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  int64 i64ConvID;
  char acSessionID[160];
  int64 i64BotID;
  char acKind[32];
  int64 i64BeforeSeq;
  int64 i64AfterSeq;
  bool_t bForward;
  uint32 u32Limit;
  uint32 u32MaxBodyBytes;
  uint32 u32MaxTotalBytes;
  bool_t bIncludeThinking;
  bool_t bIncludeAttachments;
  bf_mcp_proj_name_ent_st *pastProjs;
  uint32 u32ProjCount;
} bf_mcp_hist_read_ctx_st;

typedef struct bf_mcp_hist_packed_row
{
  uint32 u32SrcIdx;
  size_t uBodyUse;
  size_t uFullBodyBytes;
  bool_t bTruncated;
  size_t uThinkUse;
} bf_mcp_hist_packed_row_st;

static bool_t bf_mcp__hist_kind_valid(dm_in const char *pcKind)
{
  if ((NULL == pcKind) || ('\0' == pcKind[0]))
  {
    return DM_TRUE;
  }
  return ((0 == strcmp(pcKind, "dm_human")) || (0 == strcmp(pcKind, "dm_bot")) ||
          (0 == strcmp(pcKind, "named_group")))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_mcp__hist_contains_ci(dm_in const char *pcHay, dm_in const char *pcNeedle)
{
  size_t uH = 0u;
  size_t uN = 0u;
  size_t uI = 0u;

  if ((NULL == pcNeedle) || ('\0' == pcNeedle[0]))
  {
    return DM_TRUE;
  }
  if ((NULL == pcHay) || ('\0' == pcHay[0]))
  {
    return DM_FALSE;
  }
  uH = strlen(pcHay);
  uN = strlen(pcNeedle);
  if (uN > uH)
  {
    return DM_FALSE;
  }
  for (uI = 0u; (uI + uN) <= uH; uI++)
  {
    size_t uK = 0u;
    for (uK = 0u; uK < uN; uK++)
    {
      if (bf_ascii_lower(pcHay[uI + uK]) != bf_ascii_lower(pcNeedle[uK]))
      {
        break;
      }
    }
    if (uK == uN)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static const char *bf_mcp__hist_find_proj_name(dm_in const bf_mcp_proj_name_ent_st *pastProjs,
                                               dm_in uint32 u32Count, dm_in int64 i64ProjID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (pastProjs[u32I].i64ProjID == i64ProjID)
    {
      return pastProjs[u32I].acName;
    }
  }
  return "";
}

static size_t bf_mcp__utf8_truncate_len(dm_in const char *pcStr, dm_in size_t uMaxBytes)
{
  size_t uLen = 0u;
  size_t uCut = 0u;

  if ((NULL == pcStr) || (0u == uMaxBytes))
  {
    return 0u;
  }
  uLen = strlen(pcStr);
  if (uLen <= uMaxBytes)
  {
    return uLen;
  }
  uCut = uMaxBytes;
  while ((uCut > 0u) && (0x80u == (((unsigned char)pcStr[uCut]) & 0xC0u)))
  {
    uCut--;
  }
  return uCut;
}

static int bf_mcp__sb_append_json_str_n(dm_io char **ppcBuf, dm_io size_t *puLen,
                                        dm_io size_t *puCap, dm_in const char *pcStr,
                                        dm_in size_t uStrLen)
{
  size_t uI = 0u;
  int iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\"", 1u);

  for (uI = 0u; (DM_OK == iRc) && (uI < uStrLen); uI++)
  {
    unsigned char uc = (unsigned char)pcStr[uI];
    char acEsc[8];
    if ('"' == uc)
    {
      iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\\\"", 2u);
    }
    else if ('\\' == uc)
    {
      iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\\\\", 2u);
    }
    else if ('\n' == uc)
    {
      iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\\n", 2u);
    }
    else if ('\r' == uc)
    {
      iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\\r", 2u);
    }
    else if ('\t' == uc)
    {
      iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\\t", 2u);
    }
    else if (uc < 0x20u)
    {
      int iN = snprintf(acEsc, sizeof(acEsc), "\\u%04x", (unsigned)uc);
      if (iN > 0)
      {
        iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, acEsc, (size_t)iN);
      }
    }
    else
    {
      char cCh = (char)uc;
      iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, &cCh, 1u);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_mcp__sb_append(ppcBuf, puLen, puCap, "\"", 1u);
  }
  return iRc;
}

static void bf_mcp__hist_append_conv(dm_io int *piRc, dm_io char **ppcBuf, dm_io size_t *puLen,
                                     dm_io size_t *puCap,
                                     dm_in const bf_chat_ro_conv_meta_st *pstConv,
                                     dm_in const char *pcProjName)
{
  char acPart[160];
  if (DM_OK != *piRc)
  {
    return;
  }
  (void)snprintf(acPart, sizeof(acPart),
                 "{\"conv_id\":%lld,\"conv_uid\":", (long long)pstConv->i64ConvID);
  *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acPart);
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pstConv->acConvUID);
  if (DM_OK == *piRc)
  {
    (void)snprintf(acPart, sizeof(acPart),
                   ",\"proj_id\":%lld,\"proj_name\":", (long long)pstConv->i64ProjID);
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acPart);
  }
  if (DM_OK == *piRc)
    *piRc =
        bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, (NULL != pcProjName) ? pcProjName : "");
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"kind\":");
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pstConv->acKind);
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"title\":");
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pstConv->acTitle);
  if (DM_OK == *piRc)
  {
    (void)snprintf(acPart, sizeof(acPart),
                   ",\"dissolved\":%s,\"last_seq\":%lld,\"last_msg_ms\":%lld}",
                   (DM_TRUE == pstConv->bDissolved) ? "true" : "false",
                   (long long)pstConv->i64LastSeq, (long long)pstConv->i64LastMsgMs);
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acPart);
  }
}

static void bf_mcp__hist_append_sessions(dm_io int *piRc, dm_io char **ppcBuf, dm_io size_t *puLen,
                                         dm_io size_t *puCap,
                                         dm_in const bf_chat_ro_session_st *pastSess,
                                         dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;
  if (DM_OK == *piRc)
  {
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "[");
  }
  for (u32I = 0u; (DM_OK == *piRc) && (u32I < u32Cnt); u32I++)
  {
    char acNum[96];
    if (u32I > 0u)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    if (DM_OK == *piRc)
    {
      (void)snprintf(acNum, sizeof(acNum),
                     "{\"bot_id\":%lld,\"device_id\":", (long long)pastSess[u32I].i64BotID);
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acNum);
    }
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pastSess[u32I].acDeviceID);
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"vendor\":");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pastSess[u32I].acVendor);
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"session_id\":");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pastSess[u32I].acSessionID);
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"watermark_zone\":");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pastSess[u32I].acWatermarkZone);
    if (DM_OK == *piRc)
    {
      (void)snprintf(acNum, sizeof(acNum), ",\"updated_ms\":%lld}",
                     (long long)pastSess[u32I].i64UpdatedMs);
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acNum);
    }
  }
  if (DM_OK == *piRc)
  {
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "]");
  }
}

static void bf_mcp__hist_append_attachments(dm_io int *piRc, dm_io char **ppcBuf,
                                            dm_io size_t *puLen, dm_io size_t *puCap,
                                            dm_in const char *pcAttJson, dm_in bool_t bInclude)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  uint32 u32I = 0u;
  uint32 u32Emitted = 0u;

  if (DM_OK != *piRc)
  {
    return;
  }
  if ((DM_FALSE == bInclude) || (NULL == pcAttJson) || ('[' != pcAttJson[0]))
  {
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "[]");
    return;
  }
  pstDoc = dm_json_read(pcAttJson, strlen(pcAttJson), 65536u, &iErr);
  if (NULL == pstDoc)
  {
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "[]");
    return;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "[");
  for (u32I = 0u; (DM_OK == *piRc) && (u32I < BF_MCP_HIST_ATT_MAX); u32I++)
  {
    char acP[64];
    const char *pcId = NULL;
    const char *pcName = NULL;
    const char *pcSha = NULL;
    const char *pcMime = NULL;
    const char *pcKind = NULL;
    int64 i64Size = 0;

    (void)snprintf(acP, sizeof(acP), "/%u/attachment_id", (unsigned)u32I);
    pcId = dm_json_str(pstRoot, acP, NULL);
    (void)snprintf(acP, sizeof(acP), "/%u/name", (unsigned)u32I);
    pcName = dm_json_str(pstRoot, acP, NULL);
    if ((NULL == pcId) && (NULL == pcName))
    {
      break;
    }
    (void)snprintf(acP, sizeof(acP), "/%u/sha256", (unsigned)u32I);
    pcSha = dm_json_str(pstRoot, acP, "");
    (void)snprintf(acP, sizeof(acP), "/%u/mime_type", (unsigned)u32I);
    pcMime = dm_json_str(pstRoot, acP, "");
    (void)snprintf(acP, sizeof(acP), "/%u/kind", (unsigned)u32I);
    pcKind = dm_json_str(pstRoot, acP, "");
    (void)snprintf(acP, sizeof(acP), "/%u/size_bytes", (unsigned)u32I);
    i64Size = dm_json_int(pstRoot, acP, 0);

    if (u32Emitted > 0u)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "{\"attachment_id\":");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, (NULL != pcId) ? pcId : "");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"name\":");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, (NULL != pcName) ? pcName : "");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"sha256\":");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pcSha);
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"mime_type\":");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pcMime);
    if (DM_OK == *piRc)
    {
      (void)snprintf(acP, sizeof(acP), ",\"size_bytes\":%lld,\"kind\":", (long long)i64Size);
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acP);
    }
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pcKind);
    if (DM_OK == *piRc)
    {
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
      u32Emitted++;
    }
  }
  if (DM_OK == *piRc)
  {
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "]");
  }
  dm_json_doc_free(pstDoc);
}

/* ======================== 1. botflow_chat_history_discover ======================== */

static void bf_mcp__hist_discover_free(dm_io bf_mcp_hist_discover_ctx_st *pstC)
{
  if (NULL == pstC)
  {
    return;
  }
  if (NULL != pstC->pastProjs)
  {
    dm_free_tag(pstC->pastProjs);
  }
  dm_free_tag(pstC);
}

static void bf_mcp__hist_append_members(dm_io int *piRc, dm_io char **ppcBuf, dm_io size_t *puLen,
                                        dm_io size_t *puCap,
                                        dm_in const bf_chat_ro_member_st *pastMem,
                                        dm_in uint32 u32Cnt)
{
  uint32 u32I = 0u;
  if (DM_OK == *piRc)
  {
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "[");
  }
  for (u32I = 0u; (DM_OK == *piRc) && (u32I < u32Cnt); u32I++)
  {
    char acNum[128];
    if (u32I > 0u)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    if (DM_OK == *piRc)
    {
      (void)snprintf(acNum, sizeof(acNum),
                     "{\"bot_id\":%lld,\"bot_uid\":", (long long)pastMem[u32I].i64BotID);
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acNum);
    }
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pastMem[u32I].acBotUID);
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"name\":");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pastMem[u32I].acName);
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"role_name\":");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pastMem[u32I].acRoleName);
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"org_role\":");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pastMem[u32I].acOrgRole);
    if (DM_OK == *piRc)
    {
      (void)snprintf(acNum, sizeof(acNum), ",\"ephemeral\":%s,\"retired_ms\":%lld}",
                     (DM_TRUE == pastMem[u32I].bEphemeral) ? "true" : "false",
                     (long long)pastMem[u32I].i64RetiredMs);
      *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acNum);
    }
  }
  if (DM_OK == *piRc)
  {
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "]");
  }
}

static void bf_mcp__on_hist_discover_done(dm_in int iRc,
                                          dm_in const bf_chat_ro_discover_res_st *pstRes,
                                          dm_io void *pvUser)
{
  bf_mcp_hist_discover_ctx_st *pstC = (bf_mcp_hist_discover_ctx_st *)pvUser;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[160];
  uint32 u32I = 0u;
  int iB = DM_OK;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    int iErr = (DM_OK != iRc) ? iRc : DM_FAILD;
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iErr), pstC->acRpcIDRaw,
                          iErr, bf_errno_name(iErr));
    bf_mcp__hist_discover_free(pstC);
    return;
  }
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"ok\":true,\"read_only\":true,\"has_more\":%s,\"next_offset\":%u,"
                 "\"returned_count\":%u,\"items\":[",
                 (DM_TRUE == pstRes->bHasMore) ? "true" : "false", (unsigned)pstRes->u32NextOffset,
                 (unsigned)pstRes->u32Count);
  iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  for (u32I = 0u; (DM_OK == iB) && (u32I < pstRes->u32Count); u32I++)
  {
    const bf_chat_ro_discover_item_st *pstIt = &pstRes->pastItems[u32I];
    const char *pcProjName =
        bf_mcp__hist_find_proj_name(pstC->pastProjs, pstC->u32ProjCount, pstIt->stConv.i64ProjID);
    char acP[160];
    if (u32I > 0u)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    if (DM_OK == iB)
    {
      (void)snprintf(acP, sizeof(acP),
                     "{\"conv_id\":%lld,\"conv_uid\":", (long long)pstIt->stConv.i64ConvID);
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acP);
    }
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstIt->stConv.acConvUID);
    if (DM_OK == iB)
    {
      (void)snprintf(acP, sizeof(acP),
                     ",\"proj_id\":%lld,\"proj_name\":", (long long)pstIt->stConv.i64ProjID);
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acP);
    }
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcProjName);
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"kind\":");
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstIt->stConv.acKind);
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"title\":");
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstIt->stConv.acTitle);
    if (DM_OK == iB)
    {
      (void)snprintf(acP, sizeof(acP),
                     ",\"dissolved\":%s,\"last_seq\":%lld,\"last_msg_ms\":%lld,\"members\":",
                     (DM_TRUE == pstIt->stConv.bDissolved) ? "true" : "false",
                     (long long)pstIt->stConv.i64LastSeq, (long long)pstIt->stConv.i64LastMsgMs);
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acP);
    }
    bf_mcp__hist_append_members(&iB, &pcBuf, &uLen, &uCap, pstIt->astMembers,
                                pstIt->u32MemberCount);
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"sessions\":");
    bf_mcp__hist_append_sessions(&iB, &pcBuf, &uLen, &uCap, pstIt->astSessions,
                                 pstIt->u32SessionCount);
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  }
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  if ((DM_OK == iB) && (NULL != pcBuf))
    bf_mcp__reply_tool_ok(pstC->u64ConnID, pstC->acRpcIDRaw, pcBuf);
  else
    bf_mcp__reply_rpc_err(pstC->u64ConnID, 500, pstC->acRpcIDRaw, DM_ALLOC, "out of memory");
  dm_free_tag(pcBuf);
  bf_mcp__hist_discover_free(pstC);
}

static void bf_mcp__on_hist_discover_projs(dm_in int iRc,
                                           dm_in const bf_ws_proj_list_res_st *pstRes,
                                           dm_io void *pvUser)
{
  bf_mcp_hist_discover_ctx_st *pstC = (bf_mcp_hist_discover_ctx_st *)pvUser;
  bf_chat_ro_discover_req_st stReq;
  int64 ai64QueryProjs[BF_CHAT_RO_QUERY_PROJ_CAP];
  uint32 u32QCnt = 0u;
  uint32 u32I = 0u;
  int iCallRc = DM_OK;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pstRes) && (pstRes->u32Count > 0u))
  {
    pstC->pastProjs = (bf_mcp_proj_name_ent_st *)dm_calloc_tag(
        pstRes->u32Count, sizeof(*pstC->pastProjs), BF_MEM_TAG_HTTP);
    if (NULL != pstC->pastProjs)
    {
      pstC->u32ProjCount = pstRes->u32Count;
      for (u32I = 0u; u32I < pstRes->u32Count; u32I++)
      {
        pstC->pastProjs[u32I].i64ProjID = pstRes->pstItems[u32I].i64ID;
        bf_str_copy(pstC->pastProjs[u32I].acName, sizeof(pstC->pastProjs[u32I].acName),
                    pstRes->pstItems[u32I].acName);
        if (('\0' != pstC->acQuery[0]) && (u32QCnt < BF_CHAT_RO_QUERY_PROJ_CAP) &&
            (DM_TRUE == bf_mcp__hist_contains_ci(pstC->pastProjs[u32I].acName, pstC->acQuery)))
        {
          ai64QueryProjs[u32QCnt++] = pstC->pastProjs[u32I].i64ProjID;
        }
      }
    }
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = pstC->i64ProjID;
  stReq.i64BotID = pstC->i64BotID;
  stReq.i64ConvID = pstC->i64ConvID;
  stReq.pcSessionID = pstC->acSessionID;
  stReq.pcKind = pstC->acKind;
  stReq.bIncludeDissolved = pstC->bIncludeDissolved;
  stReq.bIncludeRetired = pstC->bIncludeRetired;
  stReq.pcQuery = pstC->acQuery;
  stReq.pi64QueryProjIDs = (u32QCnt > 0u) ? ai64QueryProjs : NULL;
  stReq.u32QueryProjCount = u32QCnt;
  stReq.u32Limit = pstC->u32Limit;
  stReq.u32Offset = pstC->u32Offset;
  iCallRc = bf_chat_history_ro_discover(&stReq, bf_mcp__on_hist_discover_done, pstC);
  if (DM_OK != iCallRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iCallRc), pstC->acRpcIDRaw,
                          iCallRc, bf_errno_name(iCallRc));
    bf_mcp__hist_discover_free(pstC);
  }
}

static void bf_mcp__tool_history_discover(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                          dm_in const dm_json_val_t *pstRoot)
{
  const char *pcKind = dm_json_str(pstRoot, "/params/arguments/kind", "");
  int64 i64Lim = dm_json_int(pstRoot, "/params/arguments/limit", BF_CHAT_RO_LIMIT_DEFAULT);
  int64 i64Off = dm_json_int(pstRoot, "/params/arguments/offset", 0);
  bf_mcp_hist_discover_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if (DM_FALSE == bf_mcp__hist_kind_valid(pcKind))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid kind (must be dm_human, dm_bot, or named_group)");
    return;
  }
  if (i64Off < 0)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "offset must be >= 0");
    return;
  }
  pstC = (bf_mcp_hist_discover_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  if (NULL == pstC)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstC->u64ConnID = pstCtx->u64ConnID;
  bf_str_copy(pstC->acRpcIDRaw, sizeof(pstC->acRpcIDRaw), pstCtx->acRpcIDRaw);
  pstC->i64ProjID = dm_json_int(pstRoot, "/params/arguments/project_id",
                                dm_json_int(pstRoot, "/params/arguments/proj_id", 0));
  pstC->i64BotID = dm_json_int(pstRoot, "/params/arguments/bot_id", 0);
  pstC->i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
  bf_str_copy(pstC->acSessionID, sizeof(pstC->acSessionID),
              dm_json_str(pstRoot, "/params/arguments/session_id", ""));
  bf_str_copy(pstC->acKind, sizeof(pstC->acKind), pcKind);
  pstC->bIncludeDissolved = dm_json_bool(pstRoot, "/params/arguments/include_dissolved", DM_FALSE);
  pstC->bIncludeRetired = dm_json_bool(pstRoot, "/params/arguments/include_retired", DM_TRUE);
  bf_str_copy(pstC->acQuery, sizeof(pstC->acQuery),
              dm_json_str(pstRoot, "/params/arguments/query", ""));
  if (i64Lim < 1)
    i64Lim = 1;
  if (i64Lim > (int64)BF_CHAT_RO_LIMIT_MAX)
    i64Lim = (int64)BF_CHAT_RO_LIMIT_MAX;
  pstC->u32Limit = (uint32)i64Lim;
  pstC->u32Offset = (uint32)i64Off;

  iRc = bf_ws_proj_list(DM_TRUE, NULL, bf_mcp__on_hist_discover_projs, pstC);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    bf_mcp__hist_discover_free(pstC);
  }
}

/* ======================== 2. botflow_chat_history_read ======================== */

static void bf_mcp__hist_read_free(dm_io bf_mcp_hist_read_ctx_st *pstC)
{
  if (NULL == pstC)
  {
    return;
  }
  if (NULL != pstC->pastProjs)
  {
    dm_free_tag(pstC->pastProjs);
  }
  dm_free_tag(pstC);
}

static bool_t bf_mcp__hist_parse_cursor(dm_in const char *pcCursor, dm_out bool_t *pbForwardOut,
                                        dm_out int64 *pi64SeqOut)
{
  const char *pcP = NULL;
  int64 i64Val = 0;

  if ((NULL == pcCursor) || ('\0' == pcCursor[0]))
  {
    return DM_FALSE;
  }
  if ((('a' != pcCursor[0]) && ('b' != pcCursor[0])) || (':' != pcCursor[1]) ||
      ('\0' == pcCursor[2]) || ('0' == pcCursor[2]))
  {
    return DM_FALSE;
  }
  for (pcP = pcCursor + 2; '\0' != *pcP; pcP++)
  {
    if ((*pcP < '0') || (*pcP > '9'))
    {
      return DM_FALSE;
    }
    if (i64Val > (INT64_MAX / 10))
    {
      return DM_FALSE;
    }
    i64Val = (i64Val * 10) + (int64)(*pcP - '0');
  }
  if (i64Val <= 0)
  {
    return DM_FALSE;
  }
  *pbForwardOut = ('a' == pcCursor[0]) ? DM_TRUE : DM_FALSE;
  *pi64SeqOut = i64Val;
  return DM_TRUE;
}

static void bf_mcp__hist_reply_ambiguous(dm_in const bf_mcp_hist_read_ctx_st *pstC,
                                         dm_in const bf_chat_ro_read_res_st *pstRes)
{
  bool_t bIsSess = (BF_CHAT_RO_AMB_SESSION == pstRes->eAmbKind) ? DM_TRUE : DM_FALSE;
  const char *pcErrCode = (DM_TRUE == bIsSess) ? "ambiguous_session_id" : "ambiguous_bot_conv";
  const char *pcMsg =
      (DM_TRUE == bIsSess)
          ? "ambiguous_session_id: multiple conversations match this session_id; retry with "
            "explicit conv_id (or narrow with kind)"
          : "ambiguous_bot_conv: multiple conversations match this bot_id; retry with explicit "
            "conv_id (or narrow with kind)";
  char *pcData = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[160];
  uint32 u32I = 0u;
  int iB = DM_OK;

  (void)snprintf(acHead, sizeof(acHead),
                 "{\"error_code\":\"%s\",\"ambiguous\":true,\"total_candidates\":%u,"
                 "\"resolved_sessions\":",
                 pcErrCode, (unsigned)pstRes->u32TotalCandidates);
  iB = bf_mcp__sb_append_cstr(&pcData, &uLen, &uCap, acHead);
  bf_mcp__hist_append_sessions(&iB, &pcData, &uLen, &uCap, pstRes->astResolvedSessions,
                               pstRes->u32ResolvedSessionCount);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcData, &uLen, &uCap, ",\"candidate_convs\":[");
  for (u32I = 0u; (DM_OK == iB) && (u32I < pstRes->u32CandidateCount); u32I++)
  {
    const char *pcPn = bf_mcp__hist_find_proj_name(pstC->pastProjs, pstC->u32ProjCount,
                                                   pstRes->astCandidates[u32I].i64ProjID);
    if (u32I > 0u)
      iB = bf_mcp__sb_append_cstr(&pcData, &uLen, &uCap, ",");
    bf_mcp__hist_append_conv(&iB, &pcData, &uLen, &uCap, &pstRes->astCandidates[u32I], pcPn);
  }
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcData, &uLen, &uCap, "]}");

  /* QA #40636 PIN #1: 显式透传 HTTP 409 Conflict，严禁落入 bf_mcp__http_status_for_err -> 400 */
  bf_mcp__reply_rpc_err_data(pstC->u64ConnID, 409, pstC->acRpcIDRaw, BF_MCP_E_BAD_REQ, pcMsg,
                             ((DM_OK == iB) && (NULL != pcData)) ? pcData : "{}");
  dm_free_tag(pcData);
}

static void bf_mcp__hist_pack_rows(dm_in const bf_mcp_hist_read_ctx_st *pstC,
                                   dm_in const bf_chat_ro_read_res_st *pstRes,
                                   dm_out bf_mcp_hist_packed_row_st *pastPacked,
                                   dm_out uint32 *pu32PackedCnt, dm_out size_t *puTotalBytes,
                                   dm_out uint32 *pu32RedactedCnt, dm_out bool_t *pbStoppedByBudget)
{
  uint32 u32I = 0u;
  uint32 u32P = 0u;
  size_t uTot = 0u;
  uint32 u32Red = 0u;
  bool_t bStop = DM_FALSE;

  for (u32I = 0u; u32I < pstRes->u32MsgCount; u32I++)
  {
    bf_chat_ro_msg_row_st *pstM = &pstRes->pastMsgs[u32I];
    size_t uFullBody = 0u;
    size_t uBodyUse = 0u;
    size_t uThinkUse = 0u;

    if (NULL != pstM->pcBodyText)
      u32Red += bf_dfx_redact_text_inplace(pstM->pcBodyText);
    if (NULL != pstM->pcThinkingText)
      u32Red += bf_dfx_redact_text_inplace(pstM->pcThinkingText);
    if (NULL != pstM->pcCardJson)
      u32Red += bf_dfx_redact_text_inplace(pstM->pcCardJson);

    uFullBody = (NULL != pstM->pcBodyText) ? strlen(pstM->pcBodyText) : 0u;
    if (0u == u32P)
    {
      size_t uFirstCap = (pstC->u32MaxBodyBytes < pstC->u32MaxTotalBytes) ? pstC->u32MaxBodyBytes
                                                                          : pstC->u32MaxTotalBytes;
      uBodyUse = bf_mcp__utf8_truncate_len(pstM->pcBodyText, uFirstCap);
      if ((DM_TRUE == pstC->bIncludeThinking) && (NULL != pstM->pcThinkingText) &&
          ('\0' != pstM->pcThinkingText[0]) && (uBodyUse < pstC->u32MaxTotalBytes))
      {
        size_t uRem = pstC->u32MaxTotalBytes - uBodyUse;
        size_t uTCap = (uRem < BF_MCP_HIST_THINK_MAX) ? uRem : BF_MCP_HIST_THINK_MAX;
        uThinkUse = bf_mcp__utf8_truncate_len(pstM->pcThinkingText, uTCap);
      }
    }
    else
    {
      uBodyUse = bf_mcp__utf8_truncate_len(pstM->pcBodyText, pstC->u32MaxBodyBytes);
      if ((DM_TRUE == pstC->bIncludeThinking) && (NULL != pstM->pcThinkingText) &&
          ('\0' != pstM->pcThinkingText[0]))
      {
        uThinkUse = bf_mcp__utf8_truncate_len(pstM->pcThinkingText, BF_MCP_HIST_THINK_MAX);
      }
      if ((uTot + uBodyUse + uThinkUse) > pstC->u32MaxTotalBytes)
      {
        bStop = DM_TRUE;
        break;
      }
    }
    uTot += uBodyUse + uThinkUse;
    pastPacked[u32P].u32SrcIdx = u32I;
    pastPacked[u32P].uBodyUse = uBodyUse;
    pastPacked[u32P].uFullBodyBytes = uFullBody;
    pastPacked[u32P].bTruncated = (uBodyUse < uFullBody) ? DM_TRUE : DM_FALSE;
    pastPacked[u32P].uThinkUse = uThinkUse;
    u32P++;
  }
  *pu32PackedCnt = u32P;
  *puTotalBytes = uTot;
  *pu32RedactedCnt = u32Red;
  *pbStoppedByBudget = bStop;
}

static void bf_mcp__hist_append_msg(dm_io int *piRc, dm_io char **ppcBuf, dm_io size_t *puLen,
                                    dm_io size_t *puCap, dm_in const bf_chat_ro_msg_row_st *pstM,
                                    dm_in const bf_mcp_hist_packed_row_st *pstP,
                                    dm_in bool_t bIncludeThinking, dm_in bool_t bIncludeAttachments)
{
  char acPart[256];
  if (DM_OK != *piRc)
  {
    return;
  }
  (void)snprintf(acPart, sizeof(acPart),
                 "{\"msg_id\":%lld,\"conv_seq\":%lld,\"sender_type\":", (long long)pstM->i64MsgID,
                 (long long)pstM->i64ConvSeq);
  *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acPart);
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pstM->acSenderType);
  if (DM_OK == *piRc)
  {
    (void)snprintf(acPart, sizeof(acPart),
                   ",\"sender_bot_id\":%lld,\"sender_name\":", (long long)pstM->i64SenderBotID);
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acPart);
  }
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pstM->acSenderName);
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"msg_kind\":");
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pstM->acMsgKind);
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"status\":");
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pstM->acStatus);
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"queue_state\":");
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pstM->acQueueState);
  if (DM_OK == *piRc)
  {
    (void)snprintf(acPart, sizeof(acPart),
                   ",\"created_ms\":%lld,\"body_text\":", (long long)pstM->i64CreatedMs);
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acPart);
  }
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_json_str_n(
        ppcBuf, puLen, puCap, (NULL != pstM->pcBodyText) ? pstM->pcBodyText : "", pstP->uBodyUse);
  if (DM_OK == *piRc)
  {
    (void)snprintf(acPart, sizeof(acPart),
                   ",\"truncated\":%s,\"full_body_chars\":%zu,\"reply_to_msg_id\":%lld,"
                   "\"turn_id\":%lld",
                   (DM_TRUE == pstP->bTruncated) ? "true" : "false", pstP->uFullBodyBytes,
                   (long long)pstM->i64ReplyToMsgID, (long long)pstM->i64TurnID);
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, acPart);
  }
  if ((DM_OK == *piRc) && (DM_TRUE == bIncludeThinking))
  {
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"thinking_text\":");
    if (DM_OK == *piRc)
      *piRc = bf_mcp__sb_append_json_str_n(
          ppcBuf, puLen, puCap, (NULL != pstM->pcThinkingText) ? pstM->pcThinkingText : "",
          pstP->uThinkUse);
  }
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, ",\"attachments\":");
  bf_mcp__hist_append_attachments(piRc, ppcBuf, puLen, puCap, pstM->pcAttachmentsJson,
                                  bIncludeAttachments);
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, "}");
}

static void bf_mcp__on_hist_read_done(dm_in int iRc, dm_in const bf_chat_ro_read_res_st *pstRes,
                                      dm_io void *pvUser)
{
  bf_mcp_hist_read_ctx_st *pstC = (bf_mcp_hist_read_ctx_st *)pvUser;
  bf_mcp_hist_packed_row_st astPacked[BF_CHAT_RO_LIMIT_MAX];
  uint32 u32Packed = 0u;
  size_t uTotalBytes = 0u;
  uint32 u32Redacted = 0u;
  bool_t bStoppedByBudget = DM_FALSE;
  bool_t bHasMore = DM_FALSE;
  int64 i64FirstSeq = 0;
  int64 i64LastSeq = 0;
  char acNextCursor[48];
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acPart[256];
  uint32 u32I = 0u;
  int iB = DM_OK;

  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    int iErr = (DM_INVALID == iRc) ? BF_MCP_E_BAD_REQ : iRc;
    const char *pcMsg = ((NULL != pstRes) && ('\0' != pstRes->acErrDetail[0]))
                            ? pstRes->acErrDetail
                            : bf_errno_name(iErr);
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iErr), pstC->acRpcIDRaw,
                          iErr, pcMsg);
    bf_mcp__hist_read_free(pstC);
    return;
  }
  if (DM_TRUE == pstRes->bAmbiguous)
  {
    bf_mcp__hist_reply_ambiguous(pstC, pstRes);
    bf_mcp__hist_read_free(pstC);
    return;
  }

  bf_mcp__hist_pack_rows(pstC, pstRes, astPacked, &u32Packed, &uTotalBytes, &u32Redacted,
                         &bStoppedByBudget);
  bHasMore =
      ((DM_TRUE == pstRes->bDbHasMore) || (DM_TRUE == bStoppedByBudget)) ? DM_TRUE : DM_FALSE;
  acNextCursor[0] = '\0';
  if (u32Packed > 0u)
  {
    uint32 uFirstIdx =
        (DM_TRUE == pstC->bForward) ? astPacked[0].u32SrcIdx : astPacked[u32Packed - 1u].u32SrcIdx;
    uint32 uLastIdx =
        (DM_TRUE == pstC->bForward) ? astPacked[u32Packed - 1u].u32SrcIdx : astPacked[0].u32SrcIdx;
    i64FirstSeq = pstRes->pastMsgs[uFirstIdx].i64ConvSeq;
    i64LastSeq = pstRes->pastMsgs[uLastIdx].i64ConvSeq;
    if (DM_TRUE == bHasMore)
    {
      (void)snprintf(acNextCursor, sizeof(acNextCursor), "%c:%lld",
                     (DM_TRUE == pstC->bForward) ? 'a' : 'b',
                     (long long)((DM_TRUE == pstC->bForward) ? i64LastSeq : i64FirstSeq));
    }
  }

  iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"ok\":true,\"read_only\":true,\"conv\":");
  bf_mcp__hist_append_conv(
      &iB, &pcBuf, &uLen, &uCap, &pstRes->stConv,
      bf_mcp__hist_find_proj_name(pstC->pastProjs, pstC->u32ProjCount, pstRes->stConv.i64ProjID));
  if (DM_OK == iB)
  {
    (void)snprintf(acPart, sizeof(acPart), ",\"matched_conv_ids\":[%lld],\"resolved_sessions\":",
                   (long long)pstRes->stConv.i64ConvID);
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
  }
  bf_mcp__hist_append_sessions(&iB, &pcBuf, &uLen, &uCap, pstRes->astResolvedSessions,
                               pstRes->u32ResolvedSessionCount);
  if (DM_OK == iB)
  {
    (void)snprintf(acPart, sizeof(acPart),
                   ",\"direction\":\"%s\",\"has_more\":%s,\"next_before_seq\":%lld,"
                   "\"next_after_seq\":%lld,\"next_cursor\":",
                   (DM_TRUE == pstC->bForward) ? "forward" : "backward",
                   (DM_TRUE == bHasMore) ? "true" : "false", (long long)i64FirstSeq,
                   (long long)i64LastSeq);
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
  }
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, acNextCursor);
  if (DM_OK == iB)
  {
    (void)snprintf(acPart, sizeof(acPart),
                   ",\"total_chars_returned\":%zu,\"redacted_count\":%u,\"messages\":[",
                   uTotalBytes, (unsigned)u32Redacted);
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acPart);
  }
  for (u32I = 0u; (DM_OK == iB) && (u32I < u32Packed); u32I++)
  {
    uint32 uOrder = (DM_TRUE == pstC->bForward) ? u32I : (u32Packed - 1u - u32I);
    const bf_mcp_hist_packed_row_st *pstP = &astPacked[uOrder];
    if (u32I > 0u)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    bf_mcp__hist_append_msg(&iB, &pcBuf, &uLen, &uCap, &pstRes->pastMsgs[pstP->u32SrcIdx], pstP,
                            pstC->bIncludeThinking, pstC->bIncludeAttachments);
  }
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  if ((DM_OK == iB) && (NULL != pcBuf))
    bf_mcp__reply_tool_ok(pstC->u64ConnID, pstC->acRpcIDRaw, pcBuf);
  else
    bf_mcp__reply_rpc_err(pstC->u64ConnID, 500, pstC->acRpcIDRaw, DM_ALLOC, "out of memory");
  dm_free_tag(pcBuf);
  bf_mcp__hist_read_free(pstC);
}

static void bf_mcp__on_hist_read_projs(dm_in int iRc, dm_in const bf_ws_proj_list_res_st *pstRes,
                                       dm_io void *pvUser)
{
  bf_mcp_hist_read_ctx_st *pstC = (bf_mcp_hist_read_ctx_st *)pvUser;
  bf_chat_ro_read_req_st stReq;
  uint32 u32I = 0u;
  int iCallRc = DM_OK;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pstRes) && (pstRes->u32Count > 0u))
  {
    pstC->pastProjs = (bf_mcp_proj_name_ent_st *)dm_calloc_tag(
        pstRes->u32Count, sizeof(*pstC->pastProjs), BF_MEM_TAG_HTTP);
    if (NULL != pstC->pastProjs)
    {
      pstC->u32ProjCount = pstRes->u32Count;
      for (u32I = 0u; u32I < pstRes->u32Count; u32I++)
      {
        pstC->pastProjs[u32I].i64ProjID = pstRes->pstItems[u32I].i64ID;
        bf_str_copy(pstC->pastProjs[u32I].acName, sizeof(pstC->pastProjs[u32I].acName),
                    pstRes->pstItems[u32I].acName);
      }
    }
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ConvID = pstC->i64ConvID;
  stReq.pcSessionID = pstC->acSessionID;
  stReq.i64BotID = pstC->i64BotID;
  stReq.pcKind = pstC->acKind;
  stReq.i64BeforeSeq = pstC->i64BeforeSeq;
  stReq.i64AfterSeq = pstC->i64AfterSeq;
  stReq.bForward = pstC->bForward;
  stReq.u32Limit = pstC->u32Limit;
  stReq.bIncludeThinking = pstC->bIncludeThinking;
  iCallRc = bf_chat_history_ro_read(&stReq, bf_mcp__on_hist_read_done, pstC);
  if (DM_OK != iCallRc)
  {
    bf_mcp__reply_rpc_err(pstC->u64ConnID, bf_mcp__http_status_for_err(iCallRc), pstC->acRpcIDRaw,
                          iCallRc, bf_errno_name(iCallRc));
    bf_mcp__hist_read_free(pstC);
  }
}

static bool_t bf_mcp__hist_read_parse_args(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                           dm_in const dm_json_val_t *pstRoot,
                                           dm_out bf_mcp_hist_read_ctx_st *pstC)
{
  const char *pcSess = dm_json_str(pstRoot, "/params/arguments/session_id", "");
  const char *pcKind = dm_json_str(pstRoot, "/params/arguments/kind", "");
  const char *pcCursor = dm_json_str(pstRoot, "/params/arguments/cursor", "");
  int64 i64Before = dm_json_int(pstRoot, "/params/arguments/before_seq", 0);
  int64 i64After = dm_json_int(pstRoot, "/params/arguments/after_seq", 0);
  bool_t bTail = dm_json_bool(pstRoot, "/params/arguments/tail", DM_TRUE);
  int64 i64Lim = dm_json_int(pstRoot, "/params/arguments/limit", BF_CHAT_RO_LIMIT_DEFAULT);
  int64 i64MaxBody = dm_json_int(pstRoot, "/params/arguments/max_body_chars", BF_MCP_HIST_BODY_DEF);
  int64 i64MaxTot =
      dm_json_int(pstRoot, "/params/arguments/max_total_chars", BF_MCP_HIST_TOTAL_DEF);

  pstC->i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
  pstC->i64BotID = dm_json_int(pstRoot, "/params/arguments/bot_id", 0);
  bf_str_copy(pstC->acSessionID, sizeof(pstC->acSessionID), pcSess);
  bf_str_copy(pstC->acKind, sizeof(pstC->acKind), pcKind);

  if ((pstC->i64ConvID <= 0) && ('\0' == pstC->acSessionID[0]) && (pstC->i64BotID <= 0))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "provide conv_id, session_id, or bot_id");
    return DM_FALSE;
  }
  if (DM_FALSE == bf_mcp__hist_kind_valid(pcKind))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid kind (must be dm_human, dm_bot, or named_group)");
    return DM_FALSE;
  }
  if ((i64Before < 0) || (i64After < 0) || ((i64Before > 0) && (i64After > 0)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "before_seq and after_seq are mutually exclusive and must be >= 0");
    return DM_FALSE;
  }
  if ('\0' != pcCursor[0])
  {
    bool_t bCurFwd = DM_FALSE;
    int64 i64CurSeq = 0;
    if (DM_FALSE == bf_mcp__hist_parse_cursor(pcCursor, &bCurFwd, &i64CurSeq))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                            "malformed cursor (expected b:<seq> or a:<seq>)");
      return DM_FALSE;
    }
    pstC->bForward = bCurFwd;
    pstC->i64BeforeSeq = (DM_FALSE == bCurFwd) ? i64CurSeq : 0;
    pstC->i64AfterSeq = (DM_TRUE == bCurFwd) ? i64CurSeq : 0;
  }
  else if (i64After > 0)
  {
    pstC->bForward = DM_TRUE;
    pstC->i64AfterSeq = i64After;
  }
  else if (i64Before > 0)
  {
    pstC->bForward = DM_FALSE;
    pstC->i64BeforeSeq = i64Before;
  }
  else
  {
    pstC->bForward = (DM_FALSE == bTail) ? DM_TRUE : DM_FALSE;
  }

  if (i64Lim < 1)
    i64Lim = 1;
  if (i64Lim > (int64)BF_CHAT_RO_LIMIT_MAX)
    i64Lim = (int64)BF_CHAT_RO_LIMIT_MAX;
  if (i64MaxBody < (int64)BF_MCP_HIST_BODY_MIN)
    i64MaxBody = (int64)BF_MCP_HIST_BODY_MIN;
  if (i64MaxBody > (int64)BF_MCP_HIST_BODY_MAX)
    i64MaxBody = (int64)BF_MCP_HIST_BODY_MAX;
  if (i64MaxTot < (int64)BF_MCP_HIST_TOTAL_MIN)
    i64MaxTot = (int64)BF_MCP_HIST_TOTAL_MIN;
  if (i64MaxTot > (int64)BF_MCP_HIST_TOTAL_MAX)
    i64MaxTot = (int64)BF_MCP_HIST_TOTAL_MAX;

  pstC->u32Limit = (uint32)i64Lim;
  pstC->u32MaxBodyBytes = (uint32)i64MaxBody;
  pstC->u32MaxTotalBytes = (uint32)i64MaxTot;
  pstC->bIncludeThinking = dm_json_bool(pstRoot, "/params/arguments/include_thinking", DM_FALSE);
  pstC->bIncludeAttachments =
      dm_json_bool(pstRoot, "/params/arguments/include_attachments", DM_TRUE);
  return DM_TRUE;
}

static void bf_mcp__tool_history_read(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                      dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_hist_read_ctx_st *pstC =
      (bf_mcp_hist_read_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  int iRc = DM_OK;

  if (NULL == pstC)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstC->u64ConnID = pstCtx->u64ConnID;
  bf_str_copy(pstC->acRpcIDRaw, sizeof(pstC->acRpcIDRaw), pstCtx->acRpcIDRaw);
  if (DM_FALSE == bf_mcp__hist_read_parse_args(pstCtx, pstRoot, pstC))
  {
    bf_mcp__hist_read_free(pstC);
    return;
  }
  iRc = bf_ws_proj_list(DM_TRUE, NULL, bf_mcp__on_hist_read_projs, pstC);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    bf_mcp__hist_read_free(pstC);
  }
}

bool_t bf_mcp__dispatch_chat_history(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                     dm_in const char *pcToolName,
                                     dm_in const dm_json_val_t *pstRoot)
{
  if (0 == strcmp(pcToolName, "botflow_chat_history_discover"))
  {
    bf_mcp__tool_history_discover(pstCtx, pstRoot);
    return DM_TRUE;
  }
  if (0 == strcmp(pcToolName, "botflow_chat_history_read"))
  {
    bf_mcp__tool_history_read(pstCtx, pstRoot);
    return DM_TRUE;
  }
  return DM_FALSE;
}
