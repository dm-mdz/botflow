/**
 ******************************************************************************
 * @file    bf_biz_tool_preview.c
 * @brief   B4 3 次限次 CSPRNG 预览令牌签发/核销与托管附件落盘实现。
 *          从 bf_biz_tool_file.c 按聚合边界拆出，严守 BF-ARCH-01/03/04/05。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.preview"

#include "bf_biz_tool_priv.h"

#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

/* ============================ 3 次限次 CSPRNG 预览令牌 ============================ */

static int64 bf__tool_clamp_preview_ttl(dm_in int64 i64TtlOpt)
{
  if (i64TtlOpt <= 0)
  {
    return BF_PREVIEW_TOKEN_TTL_MS;
  }
  if (i64TtlOpt < 10000LL)
  {
    return 10000LL;
  }
  if (i64TtlOpt > 300000LL)
  {
    return 300000LL;
  }
  return i64TtlOpt;
}

static uint32 bf__tool_clamp_preview_uses(dm_in uint32 u32UsesOpt)
{
  if (0u == u32UsesOpt)
  {
    return BF_PREVIEW_TOKEN_MAX_USES;
  }
  if (u32UsesOpt > 8u)
  {
    return 8u;
  }
  return u32UsesOpt;
}

static int bf__tool_preview_token_mint_ex(dm_in int64 i64ProjID, dm_in const char *pcRealPath,
                                          dm_in const char *pcMimeHintOpt,
                                          dm_in const char *pcFileNameOpt, dm_in int64 i64TtlMsOpt,
                                          dm_in uint32 u32MaxUsesOpt, dm_in int64 i64NowMs,
                                          dm_out bf_tool_preview_token_st *pstOut)
{
  uint8 au8Rand[24];
  char acHex[49];
  static const char s_acHex[] = "0123456789abcdef";
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  int64 i64Ttl = bf__tool_clamp_preview_ttl(i64TtlMsOpt);
  uint32 u32MaxUses = bf__tool_clamp_preview_uses(u32MaxUsesOpt);
  uint32 u32I = 0u;
  int32 i32Slot = -1;
  int32 i32Oldest = 0;
  int iRc = DM_OK;

  if (DM_FALSE == bf__tool_file_is_regular(pcRealPath))
  {
    return DM_NOT_FOUND;
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  iRc = dm_crypto_random(au8Rand, sizeof(au8Rand));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  for (u32I = 0u; u32I < sizeof(au8Rand); u32I++)
  {
    acHex[u32I * 2u] = s_acHex[(au8Rand[u32I] >> 4u) & 0x0Fu];
    acHex[u32I * 2u + 1u] = s_acHex[au8Rand[u32I] & 0x0Fu];
  }
  acHex[48] = '\0';
  dm_crypto_zero(au8Rand, sizeof(au8Rand));

  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_PREVIEW_TOKEN_MAX; u32I++)
  {
    bf__tool_preview_slot_st *pstS = &g_stBizTool.astTokens[u32I];
    if ((DM_FALSE == pstS->bUsed) || (0u == pstS->u32UsesLeft) || (i64Now > pstS->i64ExpireMs))
    {
      i32Slot = (int32)u32I;
      break;
    }
    if (pstS->i64IssuedMs < g_stBizTool.astTokens[i32Oldest].i64IssuedMs)
    {
      i32Oldest = (int32)u32I;
    }
  }
  if (i32Slot < 0)
  {
    i32Slot = i32Oldest;
  }
  dm_crypto_zero(&g_stBizTool.astTokens[i32Slot], sizeof(g_stBizTool.astTokens[i32Slot]));
  g_stBizTool.astTokens[i32Slot].bUsed = DM_TRUE;
  g_stBizTool.astTokens[i32Slot].i64ProjID = (i64ProjID > 0) ? i64ProjID : 0;
  bf_str_copy(g_stBizTool.astTokens[i32Slot].acToken,
              sizeof(g_stBizTool.astTokens[i32Slot].acToken), acHex);
  bf_str_copy(g_stBizTool.astTokens[i32Slot].acResolvedPath,
              sizeof(g_stBizTool.astTokens[i32Slot].acResolvedPath), pcRealPath);
  if ((NULL != pcMimeHintOpt) && ('\0' != pcMimeHintOpt[0]))
  {
    bf_str_copy(g_stBizTool.astTokens[i32Slot].acMimeHint,
                sizeof(g_stBizTool.astTokens[i32Slot].acMimeHint), pcMimeHintOpt);
  }
  if ((NULL != pcFileNameOpt) && ('\0' != pcFileNameOpt[0]))
  {
    bf_str_copy(g_stBizTool.astTokens[i32Slot].acFileName,
                sizeof(g_stBizTool.astTokens[i32Slot].acFileName), pcFileNameOpt);
  }
  g_stBizTool.astTokens[i32Slot].i64IssuedMs = i64Now;
  g_stBizTool.astTokens[i32Slot].i64ExpireMs = i64Now + i64Ttl;
  g_stBizTool.astTokens[i32Slot].u32UsesLeft = u32MaxUses;
  dm_mutex_unlock(&g_stBizTool.stLock);

  bf_str_copy(pstOut->acToken, sizeof(pstOut->acToken), acHex);
  (void)snprintf(pstOut->acUrl, sizeof(pstOut->acUrl), "/file/%s", acHex);
  dm_crypto_zero(acHex, sizeof(acHex));
  pstOut->i64TtlMs = i64Ttl;
  pstOut->u32MaxUses = u32MaxUses;
  return DM_OK;
}

int bf_biz_tool_file_preview_token_issue_direct(dm_in int64 i64ProjID,
                                                dm_in const char *pcResolvedPath,
                                                dm_in int64 i64NowMs,
                                                dm_out bf_tool_preview_token_st *pstOut)
{
  char acReal[BF_TOOL_PATH_CAP];
  int iRc = DM_OK;

  if ((DM_FALSE == g_stBizTool.bInited) || (NULL == pcResolvedPath) ||
      ('\0' == pcResolvedPath[0]) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  memset(acReal, 0, sizeof(acReal));
  /* 强制复验 realpath containment，仅放行托管附件目录内的真实常规文件，防 symlink 逃逸 */
  iRc = bf__tool_check_work_or_managed_attach_path(NULL, pcResolvedPath, acReal, sizeof(acReal));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  return bf__tool_preview_token_mint_ex(i64ProjID, acReal, NULL, NULL, 0, 0u, i64NowMs, pstOut);
}

int bf_biz_tool_file_preview_token_issue_registered(dm_in const bf_tool_attach_item_st *pstAttach,
                                                    dm_in int64 i64NowMs,
                                                    dm_out bf_tool_preview_token_st *pstOut)
{
  char acReal[BF_TOOL_PATH_CAP];
  const char *pcBase = NULL;
  const char *pcSlash1 = NULL;
  const char *pcSlash2 = NULL;
  dm_fs_st stFs;

  if ((DM_FALSE == g_stBizTool.bInited) || (NULL == pstAttach) || (pstAttach->i64ID <= 0) ||
      ('\0' == pstAttach->acFilePath[0]) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  memset(&stFs, 0, sizeof(stFs));
  if ((0 != dm_fs_realpath(NULL, &stFs, pstAttach->acFilePath, NULL)) || (NULL == stFs.ptr))
  {
    dm_fs_req_cleanup(&stFs);
    return DM_NOT_FOUND;
  }
  bf_str_copy(acReal, sizeof(acReal), (const char *)stFs.ptr);
  dm_fs_req_cleanup(&stFs);
  pcSlash1 = strrchr(pstAttach->acFilePath, '/');
  pcSlash2 = strrchr(pstAttach->acFilePath, '\\');
  if ((NULL != pcSlash2) && ((NULL == pcSlash1) || (pcSlash2 > pcSlash1)))
  {
    pcSlash1 = pcSlash2;
  }
  pcBase = (NULL != pcSlash1) ? (pcSlash1 + 1) : pstAttach->acFilePath;
  return bf__tool_preview_token_mint_ex(pstAttach->i64ProjID, acReal, pstAttach->acMimeType, pcBase,
                                        0, 0u, i64NowMs, pstOut);
}

int bf_biz_tool_file_preview_token_issue(dm_in const char *pcWorkDir, dm_in int64 i64ProjID,
                                         dm_in const char *pcFilePath, dm_in int64 i64NowMs,
                                         dm_out bf_tool_preview_token_st *pstOut)
{
  char acReal[BF_TOOL_PATH_CAP];
  int iRc = DM_OK;

  if ((DM_FALSE == g_stBizTool.bInited) || (i64ProjID <= 0) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  iRc = bf__tool_check_work_or_managed_attach_path(pcWorkDir, pcFilePath, acReal, sizeof(acReal));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  return bf__tool_preview_token_mint_ex(i64ProjID, acReal, NULL, NULL, 0, 0u, i64NowMs, pstOut);
}

int bf_biz_tool_file_preview_token_issue_roots(dm_in const bf_tool_preview_issue_opt_st *pstOpt,
                                               dm_out bf_tool_preview_token_st *pstOut,
                                               dm_out char *pcResolvedOutOpt,
                                               dm_in size_t uResolvedCap)
{
  char acReal[BF_TOOL_PATH_CAP];
  uint32 u32I = 0u;
  int iRc = BF_TOOL_E_PATH_ESCAPE;
  bool_t bHadNotFound = DM_FALSE;

  if ((NULL != pcResolvedOutOpt) && (uResolvedCap > 0u))
  {
    pcResolvedOutOpt[0] = '\0';
  }
  if ((DM_FALSE == g_stBizTool.bInited) || (NULL == pstOpt) || (NULL == pstOut) ||
      (NULL == pstOpt->pcFilePath) || ('\0' == pstOpt->pcFilePath[0]))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  memset(acReal, 0, sizeof(acReal));
  if ((0 == pstOpt->i64TtlMsOpt) && (0u == pstOpt->u32MaxUsesOpt) && (NULL == pcResolvedOutOpt) &&
      ((NULL == pstOpt->pcMimeHintOpt) || ('\0' == pstOpt->pcMimeHintOpt[0])) &&
      ((NULL == pstOpt->pcFileNameOpt) || ('\0' == pstOpt->pcFileNameOpt[0])))
  {
    if (0u == pstOpt->u32RootCount)
      return bf_biz_tool_file_preview_token_issue_direct(pstOpt->i64ProjID, pstOpt->pcFilePath,
                                                         pstOpt->i64NowMs, pstOut);
    if ((1u == pstOpt->u32RootCount) && (NULL != pstOpt->ppcAuthRoots) && (pstOpt->i64ProjID > 0))
      return bf_biz_tool_file_preview_token_issue(pstOpt->ppcAuthRoots[0], pstOpt->i64ProjID,
                                                  pstOpt->pcFilePath, pstOpt->i64NowMs, pstOut);
  }

  /* 1. 优先尝试受管附件 / CAS 目录白名单（无需依赖工作区根） */
  iRc =
      bf__tool_check_work_or_managed_attach_path(NULL, pstOpt->pcFilePath, acReal, sizeof(acReal));
  if ((DM_OK == iRc) && (DM_TRUE == bf__tool_file_is_regular(acReal)))
  {
    if ((NULL != pcResolvedOutOpt) && (uResolvedCap > 0u))
    {
      bf_str_copy(pcResolvedOutOpt, uResolvedCap, acReal);
    }
    return bf__tool_preview_token_mint_ex(pstOpt->i64ProjID, acReal, pstOpt->pcMimeHintOpt,
                                          pstOpt->pcFileNameOpt, pstOpt->i64TtlMsOpt,
                                          pstOpt->u32MaxUsesOpt, pstOpt->i64NowMs, pstOut);
  }
  if (DM_NOT_FOUND == iRc)
  {
    bHadNotFound = DM_TRUE;
  }

  /* 2. 逐个校验服务端权威项目/Bot工作目录与 extra_dirs 白名单 */
  for (u32I = 0u; (NULL != pstOpt->ppcAuthRoots) && (u32I < pstOpt->u32RootCount); u32I++)
  {
    const char *pcRoot = pstOpt->ppcAuthRoots[u32I];
    if ((NULL == pcRoot) || ('\0' == pcRoot[0]))
    {
      continue;
    }
    memset(acReal, 0, sizeof(acReal));
    iRc = bf_biz_tool_check_workspace_path(pcRoot, pstOpt->pcFilePath, acReal, sizeof(acReal));
    if (DM_OK == iRc)
    {
      if (DM_TRUE == bf__tool_file_is_regular(acReal))
      {
        if ((NULL != pcResolvedOutOpt) && (uResolvedCap > 0u))
        {
          bf_str_copy(pcResolvedOutOpt, uResolvedCap, acReal);
        }
        return bf__tool_preview_token_mint_ex(pstOpt->i64ProjID, acReal, pstOpt->pcMimeHintOpt,
                                              pstOpt->pcFileNameOpt, pstOpt->i64TtlMsOpt,
                                              pstOpt->u32MaxUsesOpt, pstOpt->i64NowMs, pstOut);
      }
      bHadNotFound = DM_TRUE;
    }
    else if (DM_NOT_FOUND == iRc)
    {
      bHadNotFound = DM_TRUE;
    }
  }
  return (DM_TRUE == bHadNotFound) ? DM_NOT_FOUND : BF_TOOL_E_PATH_ESCAPE;
}

static int bf__tool_preview_consume_impl(dm_in const char *pcToken, dm_in int64 i64NowMs,
                                         dm_out char *pcResolvedPathOut, dm_in size_t uPathCap,
                                         dm_out char *pcMimeOutOpt, dm_in size_t uMimeCap,
                                         dm_out char *pcFileNameOutOpt, dm_in size_t uFileNameCap,
                                         dm_out uint32 *pu32RemainingUses)
{
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  size_t uTokLen = 0u;
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;

  if ((NULL != pcMimeOutOpt) && (uMimeCap > 0u))
    pcMimeOutOpt[0] = '\0';
  if ((NULL != pcFileNameOutOpt) && (uFileNameCap > 0u))
    pcFileNameOutOpt[0] = '\0';
  if ((DM_FALSE == g_stBizTool.bInited) || (NULL == pcToken))
    return DM_INVALID;
  uTokLen = strlen(pcToken);
  if (48u != uTokLen)
    return DM_NOT_FOUND;

  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_PREVIEW_TOKEN_MAX; u32I++)
  {
    bf__tool_preview_slot_st *pstS = &g_stBizTool.astTokens[u32I];
    if (DM_FALSE == pstS->bUsed)
      continue;
    if (DM_TRUE == dm_crypto_const_eq(pstS->acToken, pcToken, 48u))
    {
      if (i64Now > pstS->i64ExpireMs)
      {
        dm_crypto_zero(pstS, sizeof(*pstS));
        iRc = DM_NOT_FOUND;
      }
      else if (0u == pstS->u32UsesLeft)
      {
        dm_crypto_zero(pstS, sizeof(*pstS));
        iRc = DM_PERM;
      }
      else
      {
        pstS->u32UsesLeft--;
        if ((NULL != pcResolvedPathOut) && (uPathCap > 0u))
          bf_str_copy(pcResolvedPathOut, uPathCap, pstS->acResolvedPath);
        if ((NULL != pcMimeOutOpt) && (uMimeCap > 0u))
          bf_str_copy(pcMimeOutOpt, uMimeCap, pstS->acMimeHint);
        if ((NULL != pcFileNameOutOpt) && (uFileNameCap > 0u))
          bf_str_copy(pcFileNameOutOpt, uFileNameCap, pstS->acFileName);
        if (NULL != pu32RemainingUses)
          *pu32RemainingUses = pstS->u32UsesLeft;
        iRc = DM_OK;
      }
      break;
    }
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
  return iRc;
}

int bf_biz_tool_file_preview_token_consume(dm_in const char *pcToken, dm_in int64 i64NowMs,
                                           dm_out char *pcResolvedPathOut, dm_in size_t uPathCap,
                                           dm_out uint32 *pu32RemainingUses)
{
  return bf__tool_preview_consume_impl(pcToken, i64NowMs, pcResolvedPathOut, uPathCap, NULL, 0u,
                                       NULL, 0u, pu32RemainingUses);
}

int bf_biz_tool_file_preview_token_consume_ex(dm_in const char *pcToken, dm_in int64 i64NowMs,
                                              dm_out char *pcResolvedPathOut, dm_in size_t uPathCap,
                                              dm_out char *pcMimeOutOpt, dm_in size_t uMimeCap,
                                              dm_out char *pcFileNameOutOpt,
                                              dm_in size_t uFileNameCap,
                                              dm_out uint32 *pu32RemainingUses)
{
  if ((NULL == pcMimeOutOpt) && (NULL == pcFileNameOutOpt))
  {
    return bf_biz_tool_file_preview_token_consume(pcToken, i64NowMs, pcResolvedPathOut, uPathCap,
                                                  pu32RemainingUses);
  }
  return bf__tool_preview_consume_impl(pcToken, i64NowMs, pcResolvedPathOut, uPathCap, pcMimeOutOpt,
                                       uMimeCap, pcFileNameOutOpt, uFileNameCap, pu32RemainingUses);
}

static bool_t bf__tool_attach_name_has_traversal(dm_in const char *pcName)
{
  size_t uI = 0u;
  if ((NULL == pcName) || ('\0' == pcName[0]))
  {
    return DM_FALSE;
  }
  if (('/' == pcName[0]) || ('\\' == pcName[0]))
  {
    return DM_TRUE;
  }
  for (uI = 0u; '\0' != pcName[uI]; uI++)
  {
    unsigned char uc = (unsigned char)pcName[uI];
    if (uc < 0x20u)
    {
      return DM_TRUE;
    }
    if (('.' == pcName[uI]) && ('.' == pcName[uI + 1u]))
    {
      bool_t bPrevSep = ((0u == uI) || ('/' == pcName[uI - 1u]) || ('\\' == pcName[uI - 1u]))
                            ? DM_TRUE
                            : DM_FALSE;
      bool_t bNextSep =
          (('\0' == pcName[uI + 2u]) || ('/' == pcName[uI + 2u]) || ('\\' == pcName[uI + 2u]))
              ? DM_TRUE
              : DM_FALSE;
      if ((DM_TRUE == bPrevSep) && (DM_TRUE == bNextSep))
      {
        return DM_TRUE;
      }
    }
  }
  return DM_FALSE;
}

static void bf__tool_sanitize_attach_name(dm_in const char *pcRaw, dm_out char *pcOut,
                                          dm_in size_t uCap)
{
  const char *pcBase = pcRaw;
  const char *pcP = NULL;
  size_t uOut = 0u;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return;
  }
  pcOut[0] = '\0';
  if ((NULL == pcRaw) || ('\0' == pcRaw[0]))
  {
    bf_str_copy(pcOut, uCap, "attachment.bin");
    return;
  }
  for (pcP = pcRaw; '\0' != *pcP; pcP++)
  {
    if (('/' == *pcP) || ('\\' == *pcP))
    {
      pcBase = pcP + 1;
    }
  }
  while (('.' == *pcBase) || (' ' == *pcBase) || ('\t' == *pcBase))
  {
    pcBase++;
  }
  for (pcP = pcBase; ('\0' != *pcP) && ((uOut + 1u) < uCap) && (uOut < 120u); pcP++)
  {
    unsigned char uc = (unsigned char)*pcP;
    if ((uc < 0x20u) || ('/' == *pcP) || ('\\' == *pcP) || (':' == *pcP) || ('*' == *pcP) ||
        ('?' == *pcP) || ('"' == *pcP) || ('<' == *pcP) || ('>' == *pcP) || ('|' == *pcP))
    {
      pcOut[uOut++] = '_';
    }
    else
    {
      pcOut[uOut++] = *pcP;
    }
  }
  while ((uOut > 0u) && ((' ' == pcOut[uOut - 1u]) || ('.' == pcOut[uOut - 1u])))
  {
    uOut--;
  }
  pcOut[uOut] = '\0';
  if (0u == uOut)
  {
    bf_str_copy(pcOut, uCap, "attachment.bin");
  }
}

int bf_biz_tool_save_attachment_blob(dm_in const bf_tool_attach_save_req_st *pstReq,
                                     dm_out bf_tool_attach_save_res_st *pstOut)
{
  char acAttachDir[896];
  char acRealDir[896];
  char acSanitized[160];
  char acDestPath[1024];
  char acFinalPath[1024];
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  char acHex[65];
  int iRc = DM_OK;
  int iN = 0;

  if ((NULL == pstReq) || (NULL == pstOut) || (NULL == pstReq->pu8Raw) || (0u == pstReq->uRawLen))
  {
    return DM_INVALID;
  }
  if (pstReq->uRawLen > BF_ATTACH_SAVE_MAX_BYTES)
  {
    return DM_OVERFLOW;
  }
  if ((NULL == pstReq->pcFileName) || ('\0' == pstReq->pcFileName[0]))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == bf__tool_attach_name_has_traversal(pstReq->pcFileName))
  {
    return BF_TOOL_E_PATH_ESCAPE;
  }

  memset(pstOut, 0, sizeof(*pstOut));
  memset(acAttachDir, 0, sizeof(acAttachDir));
  memset(acRealDir, 0, sizeof(acRealDir));
  memset(acSanitized, 0, sizeof(acSanitized));
  memset(acDestPath, 0, sizeof(acDestPath));
  memset(acFinalPath, 0, sizeof(acFinalPath));

  if (DM_FALSE == bf_biz_tool_get_managed_attach_dir(acAttachDir, sizeof(acAttachDir)))
  {
    return DM_OVERFLOW;
  }
  iRc = dm_fs_mkdir_p(acAttachDir, 0700);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_FALSE == bf__tool_realpath_sync(acAttachDir, acRealDir, sizeof(acRealDir)))
  {
    bf_str_copy(acRealDir, sizeof(acRealDir), acAttachDir);
  }

  memset(au8Dig, 0, sizeof(au8Dig));
  memset(acHex, 0, sizeof(acHex));
  (void)dm_sha256_buf(pstReq->pu8Raw, pstReq->uRawLen, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, acHex, sizeof(acHex));

  bf__tool_sanitize_attach_name(pstReq->pcFileName, acSanitized, sizeof(acSanitized));
  iN = snprintf(acDestPath, sizeof(acDestPath), "%s/%.16s_%s", acRealDir, acHex, acSanitized);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acDestPath)))
  {
    return DM_OVERFLOW;
  }

  iRc = dm_fs_write_atomic(acDestPath, pstReq->pu8Raw, pstReq->uRawLen, 0600);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_FALSE == bf__tool_realpath_sync(acDestPath, acFinalPath, sizeof(acFinalPath)))
  {
    bf_str_copy(acFinalPath, sizeof(acFinalPath), acDestPath);
  }

  if ((NULL != pstReq->pcAttachmentID) && ('\0' != pstReq->pcAttachmentID[0]))
  {
    bf_str_copy(pstOut->acAttachmentID, sizeof(pstOut->acAttachmentID), pstReq->pcAttachmentID);
  }
  else
  {
    (void)snprintf(pstOut->acAttachmentID, sizeof(pstOut->acAttachmentID), "att_%.16s", acHex);
  }
  bf_str_copy(pstOut->acPath, sizeof(pstOut->acPath), acFinalPath);
  bf_str_copy(pstOut->acSha256, sizeof(pstOut->acSha256), acHex);
  bf_str_copy(pstOut->acName, sizeof(pstOut->acName), acSanitized);
  bf_str_copy(pstOut->acMimeType, sizeof(pstOut->acMimeType),
              ((NULL != pstReq->pcMimeType) && ('\0' != pstReq->pcMimeType[0]))
                  ? pstReq->pcMimeType
                  : "application/octet-stream");
  pstOut->u64SizeBytes = (uint64)pstReq->uRawLen;
  return DM_OK;
}
