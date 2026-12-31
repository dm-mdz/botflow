/**
 ******************************************************************************
 * @file    bf_api_mcp_chat_attach.c
 * @brief   BF-714: botflow_chat_send 双向附件参数解析、权限与路径边界校验、
 *          两阶段离环同卷落盘/哈希/CAS 预留及事务结果提交或安全回滚。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.attach"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_attach.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/push/bf_dfx_log.h"

#include <dm/fs_util.h>
#include <dm/sha256.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define BF_MCP_ATTACH_TOTAL_MAX (100u * 1024u * 1024u)
#define BF_MCP_ATTACH_ROOTS_MAX 24u
#define BF_MCP_ATTACH_SESS_MAX 4u

static uint32 g_u32McpAttachStageSeq = 0u;

typedef struct bf__mcp_attach_item_out
{
  char acAttachID[32];
  char acName[160];
  char acCasPath[512];
  char acSha256[65];
  char acMime[96];
  char acKind[16];
  uint64 u64Size;
} bf__mcp_attach_item_out_st;

typedef struct bf__mcp_attach_job
{
  dm_work_st stWork;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  bool_t bCheckConvMember;
  bool_t bIsMember;
  char acBotUid[BF_CHAT_UID_CAP];
  char acProjUid[BF_WS_UID_CAP];
  char acLocalDev[BF_CLUSTER_DEV_ID_CAP];
  char acManagedAttachDir[BF_WS_PATH_CAP];
  char acStageDir[1024];
  char aacRoots[BF_MCP_ATTACH_ROOTS_MAX][BF_WS_PATH_CAP];
  uint32 u32RootCount;
  bf_chat_active_sess_item_st astActiveSess[BF_MCP_ATTACH_SESS_MAX];
  uint32 u32ActiveSessCount;
  bf_mcp_attach_req_item_st astItems[BF_MCP_ATTACH_MAX_ITEMS];
  uint32 u32ItemCount;
  bf__mcp_attach_item_out_st astOut[BF_MCP_ATTACH_MAX_ITEMS];
  bf_mcp_attach_ingested_st *pstRes;
  int iRc;
  char acErrMsg[768];
  bf_mcp_attach_ingest_done_cb pfDone;
  void *pvUser;
} bf__mcp_attach_job_st;

static bool_t bf__ma_has_escape_syntax(dm_in const char *pcPath)
{
  size_t uI = 0u;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_TRUE;
  if ((('\\' == pcPath[0]) && ('\\' == pcPath[1])) || (('/' == pcPath[0]) && ('/' == pcPath[1])))
    return DM_TRUE;
  for (uI = 0u; '\0' != pcPath[uI]; uI++)
  {
    unsigned char uc = (unsigned char)pcPath[uI];
    if ((uc < 0x20u) || (0x7Fu == uc))
      return DM_TRUE;
    if (('.' == pcPath[uI]) && ('.' == pcPath[uI + 1u]))
    {
      bool_t bLeft = ((0u == uI) || ('/' == pcPath[uI - 1u]) || ('\\' == pcPath[uI - 1u]));
      bool_t bRight =
          (('\0' == pcPath[uI + 2u]) || ('/' == pcPath[uI + 2u]) || ('\\' == pcPath[uI + 2u]));
      if (bLeft && bRight)
        return DM_TRUE;
    }
    if (('%' == pcPath[uI]) && ('\0' != pcPath[uI + 1u]) && ('\0' != pcPath[uI + 2u]))
    {
      char c1 = (char)tolower((unsigned char)pcPath[uI + 1u]);
      char c2 = (char)tolower((unsigned char)pcPath[uI + 2u]);
      if ((('2' == c1) && (('e' == c2) || ('f' == c2))) || (('5' == c1) && ('c' == c2)))
        return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static const char *bf__ma_basename(dm_in const char *pcPath)
{
  const char *pcSlash = NULL;
  const char *pcBack = NULL;
  const char *pcEnd = NULL;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return "attachment.bin";
  pcSlash = strrchr(pcPath, '/');
  pcBack = strrchr(pcPath, '\\');
  pcEnd = (pcSlash > pcBack) ? pcSlash : pcBack;
  return ((NULL != pcEnd) && ('\0' != pcEnd[1])) ? (pcEnd + 1) : pcPath;
}

static void bf__ma_sanitize_name(dm_in const char *pcRaw, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcSrc = bf__ma_basename(pcRaw);
  size_t uI = 0u, uO = 0u;
  if ((NULL == pcOut) || (0u == uCap))
    return;
  for (uI = 0u; ('\0' != pcSrc[uI]) && ((uO + 1u) < uCap); uI++)
  {
    unsigned char uc = (unsigned char)pcSrc[uI];
    if ((uc < 0x20u) || (0x7Fu == uc) || ('/' == uc) || ('\\' == uc) || ('"' == uc))
      pcOut[uO++] = '_';
    else
      pcOut[uO++] = (char)uc;
  }
  pcOut[uO] = '\0';
  if ('\0' == pcOut[0])
    bf_str_copy(pcOut, uCap, "attachment.bin");
}

static const char *bf__ma_mime_from_ext(dm_in const char *pcName)
{
  const char *pcDot = (NULL != pcName) ? strrchr(pcName, '.') : NULL;
  char acExt[16];
  size_t uI = 0u;
  if ((NULL == pcDot) || ('\0' == pcDot[1]))
    return "application/octet-stream";
  for (uI = 0u; ('\0' != pcDot[uI + 1u]) && (uI + 1u < sizeof(acExt)); uI++)
    acExt[uI] = (char)tolower((unsigned char)pcDot[uI + 1u]);
  acExt[uI] = '\0';
  if (0 == strcmp(acExt, "png"))
    return "image/png";
  if ((0 == strcmp(acExt, "jpg")) || (0 == strcmp(acExt, "jpeg")))
    return "image/jpeg";
  if (0 == strcmp(acExt, "gif"))
    return "image/gif";
  if (0 == strcmp(acExt, "webp"))
    return "image/webp";
  if (0 == strcmp(acExt, "svg"))
    return "image/svg+xml";
  if (0 == strcmp(acExt, "pdf"))
    return "application/pdf";
  if ((0 == strcmp(acExt, "html")) || (0 == strcmp(acExt, "htm")))
    return "text/html; charset=utf-8";
  if (0 == strcmp(acExt, "md"))
    return "text/markdown; charset=utf-8";
  if (0 == strcmp(acExt, "json"))
    return "application/json; charset=utf-8";
  if ((0 == strcmp(acExt, "txt")) || (0 == strcmp(acExt, "log")) || (0 == strcmp(acExt, "csv")))
    return "text/plain; charset=utf-8";
  if (0 == strcmp(acExt, "mp4"))
    return "video/mp4";
  if (0 == strcmp(acExt, "mov"))
    return "video/quicktime";
  if (0 == strcmp(acExt, "mp3"))
    return "audio/mpeg";
  if (0 == strcmp(acExt, "wav"))
    return "audio/wav";
  return "application/octet-stream";
}

static const char *bf__ma_kind_from_mime(dm_in const char *pcMime)
{
  if (NULL == pcMime)
    return "file";
  if (0 == strncmp(pcMime, "image/", 6u))
    return "image";
  if (0 == strncmp(pcMime, "video/", 6u))
    return "video";
  if (0 == strncmp(pcMime, "audio/", 6u))
    return "audio";
  return "file";
}

static void bf__ma_add_root(dm_io bf__mcp_attach_job_st *pstJ, dm_in const char *pcDir)
{
  uint32 u32I = 0u;
  if ((NULL == pcDir) || ('\0' == pcDir[0]) || (pstJ->u32RootCount >= BF_MCP_ATTACH_ROOTS_MAX))
    return;
  for (u32I = 0u; u32I < pstJ->u32RootCount; u32I++)
  {
    if (0 == strcmp(pstJ->aacRoots[u32I], pcDir))
      return;
  }
  bf_str_copy(pstJ->aacRoots[pstJ->u32RootCount++], BF_WS_PATH_CAP, pcDir);
}

static void bf__ma_norm_slashes(dm_io char *pcPath)
{
  size_t uLen = 0u;
  size_t uI = 0u;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return;
  for (uI = 0u; '\0' != pcPath[uI]; uI++)
  {
    if ('\\' == pcPath[uI])
      pcPath[uI] = '/';
  }
  uLen = uI;
  while ((uLen > 1u) && ('/' == pcPath[uLen - 1u]))
  {
    if ((3u == uLen) && (':' == pcPath[1]))
      break;
    pcPath[--uLen] = '\0';
  }
}

static bool_t bf__ma_is_safe_sess_id(dm_in const char *pcId)
{
  size_t uI = 0u;
  if ((NULL == pcId) || ('\0' == pcId[0]))
    return DM_FALSE;
  for (uI = 0u; '\0' != pcId[uI]; uI++)
  {
    char cCh = pcId[uI];
    bool_t bOk = (((cCh >= 'A') && (cCh <= 'Z')) || ((cCh >= 'a') && (cCh <= 'z')) ||
                  ((cCh >= '0') && (cCh <= '9')) || ('_' == cCh) || ('-' == cCh))
                     ? DM_TRUE
                     : DM_FALSE;
    if ((DM_FALSE == bOk) || (uI >= BF_CHAT_NATIVE_SESS_ID_MAX))
      return DM_FALSE;
  }
  return ((uI >= 1u) && (uI <= BF_CHAT_NATIVE_SESS_ID_MAX)) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__ma_is_dir(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  bool_t bDir = DM_FALSE;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_FALSE;
  memset(&stFs, 0, sizeof(stFs));
  if ((0 == dm_fs_stat(NULL, &stFs, pcPath, NULL)) &&
      (0040000u == ((uint64)dm_fs_get_statbuf(&stFs)->st_mode & 0170000u)))
  {
    bDir = DM_TRUE;
  }
  dm_fs_req_cleanup(&stFs);
  return bDir;
}

static void bf__ma_try_add_sess_dir(dm_io bf__mcp_attach_job_st *pstJ, dm_in const char *pcBrainDir,
                                    dm_in const char *pcSessID)
{
  char acBrain[BF_WS_PATH_CAP];
  char acCand[BF_WS_PATH_CAP];
  char acReal[BF_WS_PATH_CAP];
  int iN = 0;

  if ((NULL == pstJ) || (NULL == pcBrainDir) || ('\0' == pcBrainDir[0]) || (NULL == pcSessID) ||
      ('\0' == pcSessID[0]))
    return;
  bf_str_copy(acBrain, sizeof(acBrain), pcBrainDir);
  bf__ma_norm_slashes(acBrain);
  if (DM_FALSE == bf__ma_is_dir(acBrain))
    return;
  iN = snprintf(acCand, sizeof(acCand), "%s/%s", acBrain, pcSessID);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acCand)))
    return;
  if (DM_FALSE == bf__ma_is_dir(acCand))
    return;
  memset(acReal, 0, sizeof(acReal));
  if (DM_OK != bf_biz_tool_check_workspace_path(acBrain, acCand, acReal, sizeof(acReal)))
    return;
  if (DM_FALSE == bf__ma_is_dir(acReal))
    return;
  bf__ma_add_root(pstJ, acReal);
}

static void bf__ma_collect_session_roots(dm_io bf__mcp_attach_job_st *pstJ,
                                         dm_in const char *pcDataDirOpt)
{
  char acEnvDir[BF_WS_PATH_CAP];
  char acHome[BF_WS_PATH_CAP];
  char acBrain[BF_WS_PATH_CAP];
  size_t uEnvCap = sizeof(acEnvDir);
  size_t uHomeCap = sizeof(acHome);
  bool_t bHasOverride = DM_FALSE;
  bool_t bHasHome = DM_FALSE;
  uint32 u32I = 0u;

  if ((NULL == pstJ) || (0u == pstJ->u32ActiveSessCount))
    return;

  memset(acEnvDir, 0, sizeof(acEnvDir));
  if ((0 == dm_os_getenv("ANTIGRAVITY_APP_DATA_DIR", acEnvDir, &uEnvCap)) && ('\0' != acEnvDir[0]))
  {
    bf__ma_norm_slashes(acEnvDir);
    bHasOverride = ('\0' != acEnvDir[0]) ? DM_TRUE : DM_FALSE;
  }
  memset(acHome, 0, sizeof(acHome));
  if ((DM_FALSE == bHasOverride) && (0 == dm_os_homedir(acHome, &uHomeCap)) && ('\0' != acHome[0]))
  {
    bf__ma_norm_slashes(acHome);
    bHasHome = ('\0' != acHome[0]) ? DM_TRUE : DM_FALSE;
  }

  for (u32I = 0u; u32I < pstJ->u32ActiveSessCount; u32I++)
  {
    const bf_chat_active_sess_item_st *pstS = &pstJ->astActiveSess[u32I];
    int iN = 0;
    if (0 != strcmp(pstS->acVendor, "agy"))
      continue;
    if ((DM_TRUE == pstS->bSessIdOverlong) ||
        (DM_FALSE == bf__ma_is_safe_sess_id(pstS->acNativeSessID)))
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "MCP_ATTACH_BAD_SESS_ID",
                                    .i64ConvID = pstJ->i64ConvID,
                                    .i64BotID = pstJ->i64BotID,
                                    .i32Rc = DM_INVALID}),
                  "overlong=%u", (unsigned)((DM_TRUE == pstS->bSessIdOverlong) ? 1u : 0u));
      continue;
    }
    if (DM_TRUE == bHasOverride)
    {
      iN = snprintf(acBrain, sizeof(acBrain), "%s/brain", acEnvDir);
      if ((iN > 0) && ((size_t)iN < sizeof(acBrain)))
        bf__ma_try_add_sess_dir(pstJ, acBrain, pstS->acNativeSessID);
      continue;
    }
    if (DM_TRUE == bHasHome)
    {
      iN = snprintf(acBrain, sizeof(acBrain), "%s/.gemini/antigravity-cli/brain", acHome);
      if ((iN > 0) && ((size_t)iN < sizeof(acBrain)))
        bf__ma_try_add_sess_dir(pstJ, acBrain, pstS->acNativeSessID);
      iN = snprintf(acBrain, sizeof(acBrain), "%s/.gemini/antigravity/brain", acHome);
      if ((iN > 0) && ((size_t)iN < sizeof(acBrain)))
        bf__ma_try_add_sess_dir(pstJ, acBrain, pstS->acNativeSessID);
    }
    if ((NULL != pcDataDirOpt) && ('\0' != pcDataDirOpt[0]))
    {
      iN = snprintf(acBrain, sizeof(acBrain), "%s/agy_profiles/code/antigravity-cli/brain",
                    pcDataDirOpt);
      if ((iN > 0) && ((size_t)iN < sizeof(acBrain)))
        bf__ma_try_add_sess_dir(pstJ, acBrain, pstS->acNativeSessID);
      iN = snprintf(acBrain, sizeof(acBrain), "%s/agy_profiles/minimal/antigravity-cli/brain",
                    pcDataDirOpt);
      if ((iN > 0) && ((size_t)iN < sizeof(acBrain)))
        bf__ma_try_add_sess_dir(pstJ, acBrain, pstS->acNativeSessID);
    }
  }
}

static void bf__ma_unlink_quiet(dm_in const char *pcPath)
{
  dm_fs_st stReq;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return;
  memset(&stReq, 0, sizeof(stReq));
  (void)dm_fs_unlink(NULL, &stReq, pcPath, NULL);
  dm_fs_req_cleanup(&stReq);
}

int bf_mcp__chat_attach_parse(dm_in const dm_json_val_t *pstRoot,
                              dm_out bf_mcp_attach_req_item_st astItems[BF_MCP_ATTACH_MAX_ITEMS],
                              dm_out uint32 *pu32CountOut, dm_out const char **ppcErrMsgOut)
{
  uint32 u32I = 0u;
  char acPtr[96];

  *pu32CountOut = 0u;
  if (NULL != ppcErrMsgOut)
    *ppcErrMsgOut = NULL;
  if (NULL == pstRoot)
    return DM_OK;
  memset(astItems, 0, sizeof(bf_mcp_attach_req_item_st) * BF_MCP_ATTACH_MAX_ITEMS);

  for (u32I = 0u; u32I <= BF_MCP_ATTACH_MAX_ITEMS; u32I++)
  {
    const char *pcStr = NULL;
    const char *pcObjPath = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/attachments/%u", (unsigned)u32I);
    pcStr = dm_json_str(pstRoot, acPtr, NULL);
    (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/attachments/%u/path", (unsigned)u32I);
    pcObjPath = dm_json_str(pstRoot, acPtr, NULL);
    if ((NULL == pcStr) && (NULL == pcObjPath))
      break;
    if (u32I >= BF_MCP_ATTACH_MAX_ITEMS)
    {
      if (NULL != ppcErrMsgOut)
        *ppcErrMsgOut = "attachments exceeds maximum of 8 items";
      return BF_MCP_E_BAD_REQ;
    }
    if (NULL != pcStr)
    {
      if (DM_TRUE == bf__ma_has_escape_syntax(pcStr))
      {
        if (NULL != ppcErrMsgOut)
          *ppcErrMsgOut = "attachment path escape forbidden";
        return BF_TOOL_E_PATH_ESCAPE;
      }
      bf_str_copy(astItems[u32I].acPath, sizeof(astItems[u32I].acPath), pcStr);
    }
    else
    {
      if (DM_TRUE == bf__ma_has_escape_syntax(pcObjPath))
      {
        if (NULL != ppcErrMsgOut)
          *ppcErrMsgOut = "attachment path escape forbidden";
        return BF_TOOL_E_PATH_ESCAPE;
      }
      bf_str_copy(astItems[u32I].acPath, sizeof(astItems[u32I].acPath), pcObjPath);
      (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/attachments/%u/name", (unsigned)u32I);
      bf_str_copy(astItems[u32I].acNameHint, sizeof(astItems[u32I].acNameHint),
                  dm_json_str(pstRoot, acPtr, ""));
      (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/attachments/%u/mime_type",
                     (unsigned)u32I);
      bf_str_copy(astItems[u32I].acMimeHint, sizeof(astItems[u32I].acMimeHint),
                  dm_json_str(pstRoot, acPtr, ""));
    }
    (*pu32CountOut)++;
  }
  return DM_OK;
}

static void bf__ma_schedule_rollback(dm_in char aacSha[BF_MCP_ATTACH_MAX_ITEMS][65],
                                     dm_in char aacPath[BF_MCP_ATTACH_MAX_ITEMS][512],
                                     dm_in uint32 u32Count)
{
  if (0u == u32Count)
    return;
  bf_biz_chat_attach_rollback_pins_async(
      (const char (*)[65])aacSha, (const char (*)[512])aacPath,
      (u32Count > BF_MCP_ATTACH_MAX_ITEMS) ? BF_MCP_ATTACH_MAX_ITEMS : u32Count);
}

void bf_mcp__chat_attach_finalize_pins(dm_io bf_mcp_attach_ingested_st *pstIng, dm_in int iSendRc)
{
  uint32 u32I = 0u;
  if ((NULL == pstIng) || (DM_TRUE == pstIng->bPinsFinalized) || (0u == pstIng->u32PinnedCount))
    return;
  pstIng->bPinsFinalized = DM_TRUE;
  if (DM_OK == iSendRc)
  {
    for (u32I = 0u; u32I < pstIng->u32PinnedCount; u32I++)
      blob_cas_pin_commit(pstIng->aacPinnedSha[u32I]);
  }
  else
  {
    bf__ma_schedule_rollback(pstIng->aacPinnedSha, pstIng->aacPinnedCasPath,
                             pstIng->u32PinnedCount);
  }
}

void bf_mcp__chat_attach_ingested_free(dm_io bf_mcp_attach_ingested_st *pstIng)
{
  if (NULL == pstIng)
    return;
  if ((DM_FALSE == pstIng->bPinsFinalized) && (pstIng->u32PinnedCount > 0u))
    bf_mcp__chat_attach_finalize_pins(pstIng, DM_CANCELLED);
  dm_free_tag(pstIng->pcAttachmentsJson);
  dm_free_tag(pstIng->pcReceiptJson);
  dm_free_tag(pstIng);
}

static int bf__ma_serialize_json(dm_io bf__mcp_attach_job_st *pstJ)
{
  char *pcFull = NULL, *pcRcpt = NULL;
  size_t uFL = 0u, uFC = 0u, uRL = 0u, uRC = 0u;
  uint32 u32I = 0u;
  int iRc = bf_mcp__sb_append_cstr(&pcFull, &uFL, &uFC, "[");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcRcpt, &uRL, &uRC, "[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstJ->u32ItemCount); u32I++)
  {
    const bf__mcp_attach_item_out_st *pstO = &pstJ->astOut[u32I];
    char acNum[64];
    if (u32I > 0u)
    {
      iRc = bf_mcp__sb_append_cstr(&pcFull, &uFL, &uFC, ",");
      if (DM_OK == iRc)
        iRc = bf_mcp__sb_append_cstr(&pcRcpt, &uRL, &uRC, ",");
    }
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcFull, &uFL, &uFC, "{\"attachment_id\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcFull, &uFL, &uFC, pstO->acAttachID);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcFull, &uFL, &uFC, ",\"name\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcFull, &uFL, &uFC, pstO->acName);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcFull, &uFL, &uFC, ",\"path\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcFull, &uFL, &uFC, pstO->acCasPath);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcFull, &uFL, &uFC, ",\"sha256\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcFull, &uFL, &uFC, pstO->acSha256);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcFull, &uFL, &uFC, ",\"mime_type\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcFull, &uFL, &uFC, pstO->acMime);
    if (DM_OK == iRc)
    {
      (void)snprintf(acNum, sizeof(acNum),
                     ",\"size_bytes\":%llu,\"kind\":", (unsigned long long)pstO->u64Size);
      iRc = bf_mcp__sb_append_cstr(&pcFull, &uFL, &uFC, acNum);
    }
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcFull, &uFL, &uFC, pstO->acKind);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcFull, &uFL, &uFC,
                                   ",\"delivery_mode\":\"path_ref\",\"origin_device_id\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcFull, &uFL, &uFC, pstJ->acLocalDev);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcFull, &uFL, &uFC, "}");

    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcRcpt, &uRL, &uRC, "{\"attachment_id\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcRcpt, &uRL, &uRC, pstO->acAttachID);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcRcpt, &uRL, &uRC, ",\"name\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcRcpt, &uRL, &uRC, pstO->acName);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcRcpt, &uRL, &uRC, ",\"sha256\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcRcpt, &uRL, &uRC, pstO->acSha256);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcRcpt, &uRL, &uRC, ",\"mime_type\":");
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcRcpt, &uRL, &uRC, pstO->acMime);
    if (DM_OK == iRc)
    {
      (void)snprintf(acNum, sizeof(acNum),
                     ",\"size_bytes\":%llu,\"kind\":", (unsigned long long)pstO->u64Size);
      iRc = bf_mcp__sb_append_cstr(&pcRcpt, &uRL, &uRC, acNum);
    }
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_json_str(&pcRcpt, &uRL, &uRC, pstO->acKind);
    if (DM_OK == iRc)
      iRc = bf_mcp__sb_append_cstr(&pcRcpt, &uRL, &uRC, "}");
  }
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcFull, &uFL, &uFC, "]");
  if (DM_OK == iRc)
    iRc = bf_mcp__sb_append_cstr(&pcRcpt, &uRL, &uRC, "]");
  if (DM_OK != iRc)
  {
    dm_free_tag(pcFull);
    dm_free_tag(pcRcpt);
    return DM_ALLOC;
  }
  pstJ->pstRes->pcAttachmentsJson = pcFull;
  pstJ->pstRes->pcReceiptJson = pcRcpt;
  return DM_OK;
}

static int bf__ma_stage_one(dm_io bf__mcp_attach_job_st *pstJ, dm_in uint32 u32I,
                            dm_io uint64 *pu64Total, dm_out char acStageOut[1024])
{
  char acReal[BF_WS_PATH_CAP];
  dm_fs_st stStat, stCp;
  const dm_stat_st *pstSb = NULL;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  bool_t bAllowed = DM_FALSE;
  uint32 u32R = 0u;
  int iN = 0;

  memset(acReal, 0, sizeof(acReal));
  for (u32R = 0u; u32R < pstJ->u32RootCount; u32R++)
  {
    if (DM_OK == bf_biz_tool_check_workspace_path(pstJ->aacRoots[u32R], pstJ->astItems[u32I].acPath,
                                                  acReal, sizeof(acReal)))
    {
      bAllowed = DM_TRUE;
      break;
    }
  }
  if (DM_FALSE == bAllowed)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "MCP_ATTACH_DENY",
                                  .i64ConvID = pstJ->i64ConvID,
                                  .i64BotID = pstJ->i64BotID,
                                  .i32Rc = BF_TOOL_E_PATH_ESCAPE}),
                "item=%u", (unsigned)u32I);
    if ('\0' != pstJ->acManagedAttachDir[0])
    {
      (void)snprintf(
          pstJ->acErrMsg, sizeof(pstJ->acErrMsg),
          "attachment path outside allowed roots (project/bot workspace, extra_dirs, active "
          "session artifact dir, or managed attachments dir); stage local files into: %.512s",
          pstJ->acManagedAttachDir);
    }
    else
    {
      bf_str_copy(pstJ->acErrMsg, sizeof(pstJ->acErrMsg), "attachment path outside allowed roots");
    }
    return BF_TOOL_E_PATH_ESCAPE;
  }
  memset(&stStat, 0, sizeof(stStat));
  if (0 != dm_fs_stat(NULL, &stStat, acReal, NULL))
  {
    dm_fs_req_cleanup(&stStat);
    bf_str_copy(pstJ->acErrMsg, sizeof(pstJ->acErrMsg), "attachment file not found");
    return DM_NOT_FOUND;
  }
  pstSb = dm_fs_get_statbuf(&stStat);
  if (0100000u != ((uint64)pstSb->st_mode & 0170000u))
  {
    dm_fs_req_cleanup(&stStat);
    bf_str_copy(pstJ->acErrMsg, sizeof(pstJ->acErrMsg), "attachment must be regular file");
    return BF_TOOL_E_PATH_ESCAPE;
  }
  if ((0u == pstSb->st_size) || ((uint64)pstSb->st_size > (uint64)BF_BLOB_FILE_MAX))
  {
    dm_fs_req_cleanup(&stStat);
    bf_str_copy(pstJ->acErrMsg, sizeof(pstJ->acErrMsg), "attachment size out of bounds (1B..50MB)");
    return DM_OVERFLOW;
  }
  *pu64Total += (uint64)pstSb->st_size;
  pstJ->astOut[u32I].u64Size = (uint64)pstSb->st_size;
  dm_fs_req_cleanup(&stStat);
  if (*pu64Total > (uint64)BF_MCP_ATTACH_TOTAL_MAX)
  {
    bf_str_copy(pstJ->acErrMsg, sizeof(pstJ->acErrMsg), "total attachments exceed 100MB");
    return DM_OVERFLOW;
  }
  iN = snprintf(acStageOut, 1024u, "%s/.mcp_stage_%lld_%u_%u.tmp", pstJ->acStageDir,
                (long long)bf_now_mono_ms(), (unsigned)++g_u32McpAttachStageSeq, (unsigned)u32I);
  if ((iN <= 0) || ((size_t)iN >= 1024u))
  {
    bf_str_copy(pstJ->acErrMsg, sizeof(pstJ->acErrMsg), "stage path overflow");
    return DM_INVALID;
  }
  memset(&stCp, 0, sizeof(stCp));
  if (0 != dm_fs_copyfile(NULL, &stCp, acReal, acStageOut, 0, NULL))
  {
    dm_fs_req_cleanup(&stCp);
    acStageOut[0] = '\0';
    bf_str_copy(pstJ->acErrMsg, sizeof(pstJ->acErrMsg), "failed to stage attachment file");
    return DM_IO;
  }
  dm_fs_req_cleanup(&stCp);
  memset(au8Dig, 0, sizeof(au8Dig));
  if ((DM_OK != dm_sha256_file(acStageOut, au8Dig)) ||
      (DM_OK !=
       dm_sha256_to_hex(au8Dig, pstJ->astOut[u32I].acSha256, sizeof(pstJ->astOut[u32I].acSha256))))
  {
    bf_str_copy(pstJ->acErrMsg, sizeof(pstJ->acErrMsg), "failed to hash staged attachment");
    return DM_IO;
  }
  (void)snprintf(pstJ->astOut[u32I].acAttachID, sizeof(pstJ->astOut[u32I].acAttachID), "att_%.16s",
                 pstJ->astOut[u32I].acSha256);
  bf__ma_sanitize_name(
      ('\0' != pstJ->astItems[u32I].acNameHint[0]) ? pstJ->astItems[u32I].acNameHint : acReal,
      pstJ->astOut[u32I].acName, sizeof(pstJ->astOut[u32I].acName));
  bf_str_copy(pstJ->astOut[u32I].acMime, sizeof(pstJ->astOut[u32I].acMime),
              ('\0' != pstJ->astItems[u32I].acMimeHint[0])
                  ? pstJ->astItems[u32I].acMimeHint
                  : bf__ma_mime_from_ext(pstJ->astOut[u32I].acName));
  bf_str_copy(pstJ->astOut[u32I].acKind, sizeof(pstJ->astOut[u32I].acKind),
              bf__ma_kind_from_mime(pstJ->astOut[u32I].acMime));
  return DM_OK;
}

static void bf__ma_ingest_work(dm_io dm_work_st *pstWork)
{
  bf__mcp_attach_job_st *pstJ = container_of(pstWork, bf__mcp_attach_job_st, stWork);
  char aacStage[BF_MCP_ATTACH_MAX_ITEMS][1024];
  uint64 u64Total = 0u;
  uint32 u32I = 0u, u32K = 0u;
  int iRc = DM_OK;

  memset(aacStage, 0, sizeof(aacStage));
  if (DM_OK != dm_fs_mkdir_p(pstJ->acStageDir, 0700))
  {
    pstJ->iRc = DM_IO;
    bf_str_copy(pstJ->acErrMsg, sizeof(pstJ->acErrMsg), "failed to prepare cas staging dir");
    return;
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstJ->u32ItemCount); u32I++)
    iRc = bf__ma_stage_one(pstJ, u32I, &u64Total, aacStage[u32I]);
  if (DM_OK != iRc)
  {
    for (u32K = 0u; u32K < pstJ->u32ItemCount; u32K++)
      bf__ma_unlink_quiet(aacStage[u32K]);
    pstJ->iRc = iRc;
    return;
  }
  for (u32I = 0u; u32I < pstJ->u32ItemCount; u32I++)
  {
    bool_t bDup = DM_FALSE;
    for (u32K = 0u; u32K < pstJ->pstRes->u32PinnedCount; u32K++)
    {
      if (0 == strcmp(pstJ->pstRes->aacPinnedSha[u32K], pstJ->astOut[u32I].acSha256))
      {
        bf_str_copy(pstJ->astOut[u32I].acCasPath, sizeof(pstJ->astOut[u32I].acCasPath),
                    pstJ->pstRes->aacPinnedCasPath[u32K]);
        bf__ma_unlink_quiet(aacStage[u32I]);
        aacStage[u32I][0] = '\0';
        bDup = DM_TRUE;
        break;
      }
    }
    if (DM_FALSE == bDup)
    {
      bf_blob_cas_put_res_st stCas;
      memset(&stCas, 0, sizeof(stCas));
      iRc = blob_cas_commit_file_pinned(aacStage[u32I], pstJ->astOut[u32I].acSha256, &stCas);
      if (DM_OK != iRc)
      {
        bf_str_copy(pstJ->acErrMsg, sizeof(pstJ->acErrMsg), "failed to commit attachment to CAS");
        for (u32K = u32I; u32K < pstJ->u32ItemCount; u32K++)
          bf__ma_unlink_quiet(aacStage[u32K]);
        pstJ->iRc = iRc;
        return;
      }
      aacStage[u32I][0] = '\0';
      bf_str_copy(pstJ->astOut[u32I].acCasPath, sizeof(pstJ->astOut[u32I].acCasPath),
                  stCas.acCasPath);
      bf_str_copy(pstJ->pstRes->aacPinnedSha[pstJ->pstRes->u32PinnedCount], 65u,
                  pstJ->astOut[u32I].acSha256);
      bf_str_copy(pstJ->pstRes->aacPinnedCasPath[pstJ->pstRes->u32PinnedCount], 512u,
                  stCas.acCasPath);
      pstJ->pstRes->u32PinnedCount++;
    }
  }
  pstJ->iRc = bf__ma_serialize_json(pstJ);
  if (DM_OK != pstJ->iRc)
    bf_str_copy(pstJ->acErrMsg, sizeof(pstJ->acErrMsg), "out of memory");
}

static void bf__ma_ingest_after(dm_io dm_work_st *pstWork, dm_in int iStatus)
{
  bf__mcp_attach_job_st *pstJ = container_of(pstWork, bf__mcp_attach_job_st, stWork);
  int iRc = (0 == iStatus) ? pstJ->iRc : DM_IO;
  if (DM_OK != iRc)
  {
    bf_mcp__chat_attach_ingested_free(pstJ->pstRes);
    pstJ->pstRes = NULL;
    pstJ->pfDone(iRc, ('\0' != pstJ->acErrMsg[0]) ? pstJ->acErrMsg : bf_errno_name(iRc), NULL,
                 pstJ->pvUser);
  }
  else
  {
    bf_mcp_attach_ingested_st *pstOut = pstJ->pstRes;
    pstJ->pstRes = NULL;
    pstJ->pfDone(DM_OK, NULL, pstOut, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

static void bf__ma_preflight_done(dm_in int iRc,
                                  dm_in const bf_chat_attach_preflight_out_st *pstOut,
                                  dm_io void *pvUser)
{
  bf__mcp_attach_job_st *pstJ = (bf__mcp_attach_job_st *)pvUser;
  char acDir[BF_WS_PATH_CAP];
  char acBase[BF_WS_PATH_CAP];
  char aacExtra[BF_WS_EXTRA_DIR_MAX][BF_WS_PATH_CAP];
  uint32 u32ExtraCnt = 0u, u32I = 0u;
  bool_t bEx = DM_FALSE;

  if (NULL == pstJ)
    return;
  if (DM_OK != iRc)
  {
    int iMapRc = (DM_PERM == iRc) ? BF_MCP_E_FORBIDDEN : iRc;
    bf_mcp__chat_attach_ingested_free(pstJ->pstRes);
    pstJ->pfDone(iMapRc,
                 (BF_MCP_E_FORBIDDEN == iMapRc) ? "bot is not a member of target conversation"
                                                : bf_errno_name(iMapRc),
                 NULL, pstJ->pvUser);
    dm_free_tag(pstJ);
    return;
  }
  if (NULL != pstOut)
  {
    uint32 u32Copy = (pstOut->u32ActiveSessCount > BF_MCP_ATTACH_SESS_MAX)
                         ? BF_MCP_ATTACH_SESS_MAX
                         : pstOut->u32ActiveSessCount;
    pstJ->i64ProjID = pstOut->i64ProjID;
    pstJ->bIsMember = pstOut->bIsMember;
    bf_str_copy(pstJ->acBotUid, sizeof(pstJ->acBotUid), pstOut->acBotUid);
    if (u32Copy > 0u)
    {
      memcpy(pstJ->astActiveSess, pstOut->astActiveSess, sizeof(pstJ->astActiveSess[0]) * u32Copy);
    }
    pstJ->u32ActiveSessCount = u32Copy;
  }

  if ((pstJ->i64ProjID > 0) &&
      (DM_TRUE ==
       bf_ws_proj_get_uid_cached(pstJ->i64ProjID, pstJ->acProjUid, sizeof(pstJ->acProjUid))))
  {
    memset(acDir, 0, sizeof(acDir));
    if (DM_OK ==
        bf_ws_resolve_local_dir(pstJ->acProjUid, pstJ->acLocalDev, acDir, sizeof(acDir), &bEx))
      bf__ma_add_root(pstJ, acDir);
  }
  if ('\0' != pstJ->acBotUid[0])
  {
    memset(acDir, 0, sizeof(acDir));
    if (DM_OK ==
        bf_ws_resolve_bot_dir(pstJ->acBotUid, pstJ->acLocalDev, acDir, sizeof(acDir), &bEx))
      bf__ma_add_root(pstJ, acDir);
  }
  memset(aacExtra, 0, sizeof(aacExtra));
  if (DM_OK == bf_ws_list_extra_dirs(pstJ->i64BotID, pstJ->acLocalDev, aacExtra, &u32ExtraCnt))
  {
    for (u32I = 0u; u32I < u32ExtraCnt; u32I++)
      bf__ma_add_root(pstJ, aacExtra[u32I]);
  }
  memset(acDir, 0, sizeof(acDir));
  memset(acBase, 0, sizeof(acBase));
  if (DM_TRUE == bf_biz_tool_get_managed_attach_dir(acDir, sizeof(acDir)))
  {
    char acSub[BF_WS_PATH_CAP];
    char *pcSlash = NULL;
    bf__ma_norm_slashes(acDir);
    bf_str_copy(pstJ->acManagedAttachDir, sizeof(pstJ->acManagedAttachDir), acDir);
    bf__ma_add_root(pstJ, acDir);
    bf_str_copy(acBase, sizeof(acBase), acDir);
    pcSlash = strrchr(acBase, '/');
    if (NULL != pcSlash)
    {
      int iN = 0;
      *pcSlash = '\0';
      iN = snprintf(acSub, sizeof(acSub), "%s/files/attachments", acBase);
      if ((iN > 0) && ((size_t)iN < sizeof(acSub)))
        bf__ma_add_root(pstJ, acSub);
      iN = snprintf(acSub, sizeof(acSub), "%s/files/blobs", acBase);
      if ((iN > 0) && ((size_t)iN < sizeof(acSub)))
        bf__ma_add_root(pstJ, acSub);
      iN = snprintf(pstJ->acStageDir, sizeof(pstJ->acStageDir), "%s/files/blobs/sha256", acBase);
      if ((iN <= 0) || ((size_t)iN >= sizeof(pstJ->acStageDir)))
        bf_str_copy(pstJ->acStageDir, sizeof(pstJ->acStageDir), acDir);
    }
    else
    {
      acBase[0] = '\0';
      bf_str_copy(pstJ->acStageDir, sizeof(pstJ->acStageDir), acDir);
    }
  }
  bf__ma_collect_session_roots(pstJ, ('\0' != acBase[0]) ? acBase : NULL);

  if (0 != dm_queue_work(dm_default_loop(), &pstJ->stWork, bf__ma_ingest_work, bf__ma_ingest_after))
  {
    bf_mcp__chat_attach_ingested_free(pstJ->pstRes);
    pstJ->pfDone(DM_IO, "failed to queue attachment ingest worker", NULL, pstJ->pvUser);
    dm_free_tag(pstJ);
  }
}

int bf_mcp__chat_attach_ingest_async(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                     dm_in int64 i64ConvID, dm_in bool_t bCheckConvMember,
                                     dm_in const bf_mcp_attach_req_item_st *pastItems,
                                     dm_in uint32 u32Count,
                                     dm_in bf_mcp_attach_ingest_done_cb pfDone, dm_io void *pvUser)
{
  bf__mcp_attach_job_st *pstJ = NULL;
  if ((NULL == pastItems) || (0u == u32Count) || (u32Count > BF_MCP_ATTACH_MAX_ITEMS) ||
      (NULL == pfDone))
    return DM_INVALID;
  pstJ = (bf__mcp_attach_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), BF_MEM_TAG_HTTP);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->pstRes =
      (bf_mcp_attach_ingested_st *)dm_calloc_tag(1u, sizeof(*pstJ->pstRes), BF_MEM_TAG_HTTP);
  if (NULL == pstJ->pstRes)
  {
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->bCheckConvMember = bCheckConvMember;
  pstJ->u32ItemCount = u32Count;
  memcpy(pstJ->astItems, pastItems, sizeof(bf_mcp_attach_req_item_st) * u32Count);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  {
    bf_cluster_status_st stCl;
    memset(&stCl, 0, sizeof(stCl));
    if ((DM_OK == bf_cluster_status_get(&stCl)) && ('\0' != stCl.acLocalDeviceID[0]))
      bf_str_copy(pstJ->acLocalDev, sizeof(pstJ->acLocalDev), stCl.acLocalDeviceID);
    else
      bf_str_copy(pstJ->acLocalDev, sizeof(pstJ->acLocalDev), "local");
  }

  if (DM_OK != bf_biz_chat_attach_preflight_async(pstJ->i64ProjID, pstJ->i64BotID, pstJ->i64ConvID,
                                                  pstJ->bCheckConvMember, pstJ->acLocalDev,
                                                  bf__ma_preflight_done, pstJ))
  {
    bf_mcp__chat_attach_ingested_free(pstJ->pstRes);
    dm_free_tag(pstJ);
    return DM_IO;
  }
  return DM_OK;
}
