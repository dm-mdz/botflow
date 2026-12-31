/**
 ******************************************************************************
 * @file    bf_biz_chat_msg_pipe.c
 * @brief   B2 统一有序消息管道与排队合并引擎（BF-265 / BF-266）：
 *          - 连续 QUEUED 消息按 conv_seq ASC 合并为 1 次喂入（清晰分节 + reply_to 溯源）；
 *          - 多键附件去重（sha256 / attachment_id / path）与规范 JSON 聚合；
 *          - TOPIC_MSG 有序事件推送（msg_created 含 fed_turn_id/created_ms，msg_dispatched
 * 同步领队态）；
 *          - 按 bot_id 解析最早待派发会话（支持 conv_id=0 唤醒）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.pipe"

#include "bf_biz_chat_priv.h"

#include <dm.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/utf8.h>

#include <stdio.h>
#include <string.h>

#define BF_CHAT_PIPE_ATTACH_PER_MSG_MAX 64u
#define BF_CHAT_PIPE_SEEN_ATTACH_MAX 128u

/* ======================== UTF-8 安全截断与附件非空校验 ======================== */

void bf_chat__utf8_prefix(dm_in const char *pcSrc, dm_in uint32 u32MaxRunes, dm_out char *pcDst,
                          dm_in size_t uDstCap)
{
  if ((NULL == pcDst) || (0u == uDstCap))
  {
    return;
  }
  pcDst[0] = '\0';
  if (NULL == pcSrc)
  {
    return;
  }
  (void)dm_utf8_prefix_copy(pcSrc, strlen(pcSrc), (size_t)u32MaxRunes, pcDst, uDstCap);
}

bool_t bf_chat__attachments_nonempty(dm_in const char *pcAttachJson)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcSha = NULL;
  const char *pcName = NULL;
  const char *pcId = NULL;
  int iErr = DM_OK;
  bool_t bHas = DM_FALSE;

  if ((NULL == pcAttachJson) || bf_chat__str_blank(pcAttachJson))
  {
    return DM_FALSE;
  }
  pstDoc = dm_json_read(pcAttachJson, strlen(pcAttachJson), 0u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcSha = dm_json_str(pstRoot, "/0/sha256", NULL);
  pcName = dm_json_str(pstRoot, "/0/name", NULL);
  pcId = dm_json_str(pstRoot, "/0/attachment_id", dm_json_str(pstRoot, "/0/attach_id", NULL));
  if ((NULL != pcSha) || (NULL != pcName) || (NULL != pcId) ||
      (NULL != dm_json_str(pstRoot, "/0/path", NULL)))
  {
    bHas = DM_TRUE;
  }
  dm_json_doc_free(pstDoc);
  return bHas;
}

/* ======================== 多键附件去重（sha256 / id / path） ======================== */

typedef struct bf_seen_attach
{
  char acSha256[65];
  char acAttachID[96];
  char acPath[256];
  uint32 u32Index; /* 1-based */
} bf_seen_attach_st;

typedef struct bf_attach_meta
{
  const char *pcSha;
  const char *pcName;
  const char *pcMime;
  const char *pcKind;
  const char *pcAid;
  const char *pcPath;
  const char *pcDmode;
  int64 i64Size;
} bf_attach_meta_st;

static const char *bf_chat__arr_str(dm_in const dm_json_val_t *pstRoot, dm_in uint32 u32Idx,
                                    dm_in const char *pcKey, dm_in const char *pcDef)
{
  char acPtr[48];
  (void)snprintf(acPtr, sizeof(acPtr), "/%u/%s", u32Idx, pcKey);
  return dm_json_str(pstRoot, acPtr, pcDef);
}

static bool_t bf_chat__read_attach_meta(dm_in const dm_json_val_t *pstRoot, dm_in uint32 u32Idx,
                                        dm_out bf_attach_meta_st *pstOut)
{
  char acPtrSize[48];

  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->pcSha = bf_chat__arr_str(pstRoot, u32Idx, "sha256", NULL);
  pstOut->pcName = bf_chat__arr_str(pstRoot, u32Idx, "name", NULL);
  pstOut->pcMime = bf_chat__arr_str(pstRoot, u32Idx, "mime_type",
                                    bf_chat__arr_str(pstRoot, u32Idx, "mime", NULL));
  pstOut->pcKind = bf_chat__arr_str(pstRoot, u32Idx, "kind", NULL);
  pstOut->pcAid = bf_chat__arr_str(pstRoot, u32Idx, "attachment_id",
                                   bf_chat__arr_str(pstRoot, u32Idx, "attach_id", NULL));
  pstOut->pcPath = bf_chat__arr_str(pstRoot, u32Idx, "path", NULL);
  pstOut->pcDmode = bf_chat__arr_str(pstRoot, u32Idx, "delivery_mode", NULL);
  (void)snprintf(acPtrSize, sizeof(acPtrSize), "/%u/size_bytes", u32Idx);
  pstOut->i64Size = dm_json_int(pstRoot, acPtrSize, 0);

  if ((NULL == pstOut->pcSha) && (NULL == pstOut->pcName) && (NULL == pstOut->pcAid) &&
      (NULL == pstOut->pcPath))
  {
    return DM_FALSE;
  }
  if (NULL == pstOut->pcMime)
  {
    pstOut->pcMime = "application/octet-stream";
  }
  if (NULL == pstOut->pcKind)
  {
    pstOut->pcKind = "file";
  }
  if (NULL == pstOut->pcDmode)
  {
    pstOut->pcDmode = "";
  }
  if (NULL == pstOut->pcName)
  {
    pstOut->pcName = "attachment";
  }
  if (NULL == pstOut->pcSha)
  {
    pstOut->pcSha = "";
  }
  if (NULL == pstOut->pcAid)
  {
    pstOut->pcAid = "";
  }
  if (NULL == pstOut->pcPath)
  {
    pstOut->pcPath = "";
  }
  return DM_TRUE;
}

static uint32 bf_chat__find_seen_attach(dm_in const bf_seen_attach_st *pastSeen,
                                        dm_in uint32 u32SeenCount,
                                        dm_in const bf_attach_meta_st *pstMeta)
{
  uint32 u32S = 0u;
  for (u32S = 0u; u32S < u32SeenCount; u32S++)
  {
    if (('\0' != pstMeta->pcSha[0]) && ('\0' != pastSeen[u32S].acSha256[0]) &&
        (0 == strcmp(pastSeen[u32S].acSha256, pstMeta->pcSha)))
    {
      return pastSeen[u32S].u32Index;
    }
    if (('\0' != pstMeta->pcAid[0]) && ('\0' != pastSeen[u32S].acAttachID[0]) &&
        (0 == strcmp(pastSeen[u32S].acAttachID, pstMeta->pcAid)))
    {
      return pastSeen[u32S].u32Index;
    }
    if (('\0' != pstMeta->pcPath[0]) && ('\0' != pastSeen[u32S].acPath[0]) &&
        (0 == strcmp(pastSeen[u32S].acPath, pstMeta->pcPath)))
    {
      return pastSeen[u32S].u32Index;
    }
  }
  return 0u;
}

static void bf_chat__record_seen_attach(dm_io bf_seen_attach_st *pastSeen,
                                        dm_io uint32 *pu32SeenCount, dm_in uint32 u32SeenCap,
                                        dm_in const bf_attach_meta_st *pstMeta,
                                        dm_in uint32 u32NewIdx)
{
  bf_seen_attach_st *pstSlot = NULL;
  if ((*pu32SeenCount >= u32SeenCap) ||
      (('\0' == pstMeta->pcSha[0]) && ('\0' == pstMeta->pcAid[0]) && ('\0' == pstMeta->pcPath[0])))
  {
    return;
  }
  pstSlot = &pastSeen[*pu32SeenCount];
  memset(pstSlot, 0, sizeof(*pstSlot));
  bf_chat__copy_str(pstSlot->acSha256, sizeof(pstSlot->acSha256), pstMeta->pcSha);
  bf_chat__copy_str(pstSlot->acAttachID, sizeof(pstSlot->acAttachID), pstMeta->pcAid);
  bf_chat__copy_str(pstSlot->acPath, sizeof(pstSlot->acPath), pstMeta->pcPath);
  pstSlot->u32Index = u32NewIdx;
  (*pu32SeenCount)++;
}

static int bf_chat__append_attach_json_obj(dm_io bf_chat_strbuf_st *pstDedupJsonSb,
                                           dm_in const bf_attach_meta_st *pstMeta,
                                           dm_in bool_t bNeedComma)
{
  char acTail[64];
  int iRc = DM_OK;

  if (bNeedComma)
  {
    iRc = bf_chat__sb_append_cstr(pstDedupJsonSb, ",");
  }
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_cstr(pstDedupJsonSb, "{\"attachment_id\":\"");
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_json_escaped(pstDedupJsonSb, pstMeta->pcAid);
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_cstr(pstDedupJsonSb, "\",\"attach_id\":\"");
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_json_escaped(pstDedupJsonSb, pstMeta->pcAid);
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_cstr(pstDedupJsonSb, "\",\"path\":\"");
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_json_escaped(pstDedupJsonSb, pstMeta->pcPath);
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_cstr(pstDedupJsonSb, "\",\"sha256\":\"");
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_json_escaped(pstDedupJsonSb, pstMeta->pcSha);
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_cstr(pstDedupJsonSb, "\",\"name\":\"");
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_json_escaped(pstDedupJsonSb, pstMeta->pcName);
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_cstr(pstDedupJsonSb, "\",\"mime_type\":\"");
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_json_escaped(pstDedupJsonSb, pstMeta->pcMime);
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_cstr(pstDedupJsonSb, "\",\"mime\":\"");
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_json_escaped(pstDedupJsonSb, pstMeta->pcMime);
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_cstr(pstDedupJsonSb, "\",\"kind\":\"");
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_json_escaped(pstDedupJsonSb, pstMeta->pcKind);
  if ((DM_OK == iRc) && ('\0' != pstMeta->pcDmode[0]))
  {
    iRc = bf_chat__sb_append_cstr(pstDedupJsonSb, "\",\"delivery_mode\":\"");
    if (DM_OK == iRc)
    {
      iRc = bf_chat__sb_append_json_escaped(pstDedupJsonSb, pstMeta->pcDmode);
    }
  }
  if (DM_OK == iRc)
  {
    (void)snprintf(acTail, sizeof(acTail), "\",\"size_bytes\":%lld}", (long long)pstMeta->i64Size);
    iRc = bf_chat__sb_append_cstr(pstDedupJsonSb, acTail);
  }
  return iRc;
}

static int bf_chat__sb_append_utf8_trunc(dm_io bf_chat_strbuf_st *pstSb, dm_io char *pcBuf,
                                         dm_in size_t uCap, dm_in int iWritten,
                                         dm_in const char *pcSuffixOpt)
{
  size_t uLen = 0u;
  if ((NULL == pcBuf) || (0u == uCap))
  {
    return DM_OK;
  }
  uLen = strlen(pcBuf);
  if ((iWritten < 0) || ((size_t)iWritten >= uCap))
  {
    size_t uSufLen = (NULL != pcSuffixOpt) ? strlen(pcSuffixOpt) : 0u;
    size_t uMax = (uCap > (uSufLen + 1u)) ? (uCap - 1u - uSufLen) : 0u;
    uLen = dm_utf8_safe_len(pcBuf, uLen, uMax);
    if ((uSufLen > 0u) && ((uLen + uSufLen) < uCap))
    {
      memcpy(pcBuf + uLen, pcSuffixOpt, uSufLen);
      uLen += uSufLen;
    }
    pcBuf[uLen] = '\0';
  }
  else
  {
    uLen = dm_utf8_safe_len(pcBuf, uLen, uLen);
    pcBuf[uLen] = '\0';
  }
  return bf_chat__sb_append(pstSb, pcBuf, uLen);
}

static int bf_chat__append_attach_dedup(dm_in const char *pcAttachJson,
                                        dm_io bf_seen_attach_st *pastSeen,
                                        dm_io uint32 *pu32SeenCount, dm_in uint32 u32SeenCap,
                                        dm_io bf_chat_strbuf_st *pstPromptSb,
                                        dm_io bf_chat_strbuf_st *pstDedupJsonSb,
                                        dm_io uint32 *pu32UniqueCount,
                                        dm_io uint32 *pu32SkippedCount)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  int iRc = DM_OK;
  uint32 u32Idx = 0u;

  if ((NULL == pcAttachJson) || bf_chat__str_blank(pcAttachJson))
  {
    return DM_OK;
  }
  pstDoc = dm_json_read(pcAttachJson, strlen(pcAttachJson), 0u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_OK;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  for (u32Idx = 0u; (DM_OK == iRc) && (u32Idx < BF_CHAT_PIPE_ATTACH_PER_MSG_MAX); u32Idx++)
  {
    bf_attach_meta_st stMeta;
    uint32 u32FoundIdx = 0u;
    char acLine[512];

    if (DM_FALSE == bf_chat__read_attach_meta(pstRoot, u32Idx, &stMeta))
    {
      break;
    }
    u32FoundIdx = bf_chat__find_seen_attach(pastSeen, *pu32SeenCount, &stMeta);
    if (u32FoundIdx > 0u)
    {
      int iN = 0;
      (*pu32SkippedCount)++;
      iN = snprintf(acLine, sizeof(acLine),
                    "\n[\xE5\x90\x8C\xE5\x89\x8D\xE9\x99\x84\xE4\xBB\xB6#%u: %s]", u32FoundIdx,
                    stMeta.pcName);
      iRc = bf_chat__sb_append_utf8_trunc(pstPromptSb, acLine, sizeof(acLine), iN, "]");
    }
    else
    {
      int iN = 0;
      uint32 u32NewIdx = ++(*pu32UniqueCount);
      bf_chat__record_seen_attach(pastSeen, pu32SeenCount, u32SeenCap, &stMeta, u32NewIdx);
      if ('\0' != stMeta.pcPath[0])
      {
        iN = snprintf(acLine, sizeof(acLine),
                      "\n[\xE9\x99\x84\xE4\xBB\xB6: %s | %s | %lld | path: %s]", stMeta.pcName,
                      stMeta.pcMime, (long long)stMeta.i64Size, stMeta.pcPath);
      }
      else
      {
        iN = snprintf(acLine, sizeof(acLine), "\n[\xE9\x99\x84\xE4\xBB\xB6: %s | %s | %lld]",
                      stMeta.pcName, stMeta.pcMime, (long long)stMeta.i64Size);
      }
      iRc = bf_chat__sb_append_utf8_trunc(pstPromptSb, acLine, sizeof(acLine), iN, "]");
      if (DM_OK == iRc)
      {
        iRc = bf_chat__append_attach_json_obj(pstDedupJsonSb, &stMeta,
                                              (u32NewIdx > 1u) ? DM_TRUE : DM_FALSE);
      }
    }
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

/* ======================== 合并 Prompt 构造（BF-265 / BF-479） ======================== */

static int bf_chat__append_row_body(dm_io bf_chat_strbuf_st *pstPrompt,
                                    dm_in const bf_fed_msg_row_st *pstR, dm_in uint32 u32Idx,
                                    dm_in uint32 u32Count)
{
  char acBuf[1024];
  const char *pcSender =
      ('\0' != pstR->acRefSender[0]) ? pstR->acRefSender : "\xE7\x94\xA8\xE6\x88\xB7";
  bool_t bHasRef = ((pstR->i64ReplyToMsgID > 0) && (pstR->i64RefSeq > 0)) ? DM_TRUE : DM_FALSE;
  int iRc = DM_OK;

  if (1u == u32Count)
  {
    if (DM_TRUE == bHasRef)
    {
      int iN = snprintf(acBuf, sizeof(acBuf),
                        "[\xE5\xBC\x95\xE7\x94\xA8\xE6\xB6\x88\xE6\x81\xAF #%lld \xC2\xB7 %s: "
                        "\xE3\x80\x8C%s\xE3\x80\x8D]\n",
                        (long long)pstR->i64RefSeq, pcSender, pstR->acRefPreview);
      iRc = bf_chat__sb_append_utf8_trunc(pstPrompt, acBuf, sizeof(acBuf), iN, "\xE3\x80\x8D]\n");
    }
  }
  else
  {
    if (u32Idx > 0u)
    {
      iRc = bf_chat__sb_append_cstr(pstPrompt, "\n\n");
    }
    if (DM_OK == iRc)
    {
      int iN = 0;
      const char *pcSuf = NULL;
      if (DM_TRUE == bHasRef)
      {
        iN = snprintf(
            acBuf, sizeof(acBuf),
            "[%u]\xEF\xBC\x88\xE5\xBC\x95\xE7\x94\xA8\xE6\xB6\x88\xE6\x81\xAF #%lld \xC2\xB7 %s: "
            "\xE3\x80\x8C%s\xE3\x80\x8D\xEF\xBC\x89\n",
            u32Idx + 1u, (long long)pstR->i64RefSeq, pcSender, pstR->acRefPreview);
        pcSuf = "\xE3\x80\x8D\xEF\xBC\x89\n";
      }
      else
      {
        iN = snprintf(acBuf, sizeof(acBuf), "[%u]\n", u32Idx + 1u);
      }
      iRc = bf_chat__sb_append_utf8_trunc(pstPrompt, acBuf, sizeof(acBuf), iN, pcSuf);
    }
  }
  if ((DM_OK == iRc) && (NULL != pstR->pcBodyText))
  {
    iRc = bf_chat__sb_append_cstr(pstPrompt, pstR->pcBodyText);
  }
  return iRc;
}

typedef struct bf_chat_disp_chan_ctx
{
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64DmHumanConvID;
  bool_t bHasSystemMsg;
} bf_chat_disp_chan_ctx_st;

static bf_chat_disp_chan_ctx_st s_stDispChanCtx;

static bool_t bf_chat__rows_have_sys_tag(dm_in const bf_fed_msg_row_st *pastRows,
                                         dm_in uint32 u32Count)
{
  static const char *const s_apcTags[] = {"[\xE4\xBB\xBB\xE5\x8A\xA1\xE6\x8F\x90\xE5\xAE\xA1",
                                          "[\xE4\xBB\xBB\xE5\x8A\xA1\xE6\xB4\xBE\xE5\x8F\x91",
                                          "[\xE4\xBB\xBB\xE5\x8A\xA1\xE9\xA9\xB3\xE5\x9B\x9E",
                                          "[\xE6\x89\xB9\xE6\xAC\xA1",
                                          "[\xE5\xB9\xB6\xE8\xA1\x8C\xE6\x89\xB9\xE6\xAC\xA1",
                                          "[STALL_GUARD",
                                          "[\xE5\xAE\x9A\xE6\x97\xB6\xE6\x97\xA5\xE7\xA8\x8B",
                                          "[\xE5\x86\xB3\xE7\xAD\x96",
                                          "[\xE7\xB3\xBB\xE7\xBB\x9F"};
  uint32 u32I = 0u;
  uint32 u32T = 0u;

  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    const char *pcBody = pastRows[u32I].pcBodyText;
    if ((NULL == pcBody) || ('\0' == pcBody[0]))
    {
      continue;
    }
    for (u32T = 0u; u32T < (uint32)ARRAY_SIZE(s_apcTags); u32T++)
    {
      if (0 == strncmp(pcBody, s_apcTags[u32T], strlen(s_apcTags[u32T])))
      {
        return DM_TRUE;
      }
    }
  }
  return DM_FALSE;
}

static int bf_chat__append_sys_channel_header(dm_io bf_chat_strbuf_st *pstPrompt,
                                              dm_in const bf_fed_msg_row_st *pastRows,
                                              dm_in uint32 u32Count,
                                              dm_in const bf_chat_dispatch_out_st *pstOut)
{
  char acHdr[384];
  bool_t bMatchCtx = ((NULL != pstOut) && (pstOut->i64ConvID > 0) &&
                      (s_stDispChanCtx.i64ConvID == pstOut->i64ConvID) &&
                      (s_stDispChanCtx.i64BotID == pstOut->i64BotID))
                         ? DM_TRUE
                         : DM_FALSE;
  bool_t bIsSys =
      ((DM_TRUE == bMatchCtx) && (DM_TRUE == s_stDispChanCtx.bHasSystemMsg)) ? DM_TRUE : DM_FALSE;
  int64 i64DmHuman = (DM_TRUE == bMatchCtx) ? s_stDispChanCtx.i64DmHumanConvID : 0;

  memset(&s_stDispChanCtx, 0, sizeof(s_stDispChanCtx));
  if ((NULL == pstOut) || (pstOut->i64ConvID <= 0) || ('\0' == pstOut->acConvKind[0]))
  {
    return DM_OK;
  }
  if ((DM_FALSE == bIsSys) && (DM_FALSE == bf_chat__rows_have_sys_tag(pastRows, u32Count)))
  {
    return DM_OK;
  }
  if ((u32Count > 0u) && (NULL != pastRows[0].pcBodyText) &&
      (0 == strncmp(pastRows[0].pcBodyText, "[CHANNEL ", 9u)))
  {
    return DM_OK;
  }
  if (0 == strcmp(pstOut->acConvKind, "dm_bot"))
  {
    if (i64DmHuman > 0)
    {
      (void)snprintf(
          acHdr, sizeof(acHdr),
          "[CHANNEL conv_id=%lld kind=dm_bot peer_bot_id=%lld reply_mode=bot_telegraphic]\n"
          "[ROUTE_HINT: direct output goes ONLY to peer_bot_id=%lld (dm_bot); "
          "to report to the human user, call botflow_chat_send(conv_id=%lld)]\n\n",
          (long long)pstOut->i64ConvID, (long long)pstOut->i64PeerBotID,
          (long long)pstOut->i64PeerBotID, (long long)i64DmHuman);
    }
    else
    {
      (void)snprintf(
          acHdr, sizeof(acHdr),
          "[CHANNEL conv_id=%lld kind=dm_bot peer_bot_id=%lld reply_mode=bot_telegraphic]\n"
          "[ROUTE_HINT: direct output goes ONLY to peer_bot_id=%lld (dm_bot); "
          "to report to the human user, call botflow_chat_send to dm_human]\n\n",
          (long long)pstOut->i64ConvID, (long long)pstOut->i64PeerBotID,
          (long long)pstOut->i64PeerBotID);
    }
  }
  else if (0 == strcmp(pstOut->acConvKind, "named_group"))
  {
    (void)snprintf(acHdr, sizeof(acHdr),
                   "[CHANNEL conv_id=%lld kind=named_group reply_mode=group_concise]\n\n",
                   (long long)pstOut->i64ConvID);
  }
  else
  {
    (void)snprintf(acHdr, sizeof(acHdr),
                   "[CHANNEL conv_id=%lld kind=dm_human reply_mode=human_facing]\n\n",
                   (long long)pstOut->i64ConvID);
  }
  return bf_chat__sb_append_cstr(pstPrompt, acHdr);
}

int bf_chat__build_merged_prompt(dm_in const bf_fed_msg_row_st *pastRows, dm_in uint32 u32Count,
                                 dm_out bf_chat_dispatch_out_st *pstOut)
{
  bf_chat_strbuf_st stPrompt;
  bf_chat_strbuf_st stDedup;
  bf_chat_strbuf_st stIds;
  bf_seen_attach_st astSeen[BF_CHAT_PIPE_SEEN_ATTACH_MAX];
  uint32 u32SeenCount = 0u;
  uint32 u32I = 0u;
  char acBuf[256];
  int iRc = DM_OK;

  bf_chat__sb_init(&stPrompt);
  bf_chat__sb_init(&stDedup);
  bf_chat__sb_init(&stIds);
  memset(astSeen, 0, sizeof(astSeen));

  iRc = bf_chat__sb_append_cstr(&stIds, "[");
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_cstr(&stDedup, "[");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__append_sys_channel_header(&stPrompt, pastRows, u32Count, pstOut);
  }
  if ((DM_OK == iRc) && (u32Count >= 2u))
  {
    (void)snprintf(
        acBuf, sizeof(acBuf),
        "[\xE4\xBB\xA5\xE4\xB8\x8B\xE6\x98\xAF\xE7\x94\xA8\xE6\x88\xB7\xE8\xBF\x9E\xE7\xBB\xAD"
        "\xE8\xA1\xA5\xE5\x85\x85\xE7\x9A\x84 %u "
        "\xE6\x9D\xA1\xE6\xB6\x88\xE6\x81\xAF\xEF\xBC\x8C\xE8\xAF\xB7\xE6\x8C\x89\xE9\xA1\xBA"
        "\xE5\xBA\x8F\xE4\xB8\x80\xE5\xB9\xB6\xE5\xA4\x84\xE7\x90\x86]\n",
        u32Count);
    iRc = bf_chat__sb_append_cstr(&stPrompt, acBuf);
  }

  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Count); u32I++)
  {
    const bf_fed_msg_row_st *pstR = &pastRows[u32I];
    if (u32I > 0u)
    {
      iRc = bf_chat__sb_append_cstr(&stIds, ",");
    }
    if (DM_OK == iRc)
    {
      (void)snprintf(acBuf, sizeof(acBuf), "%lld", (long long)pstR->i64ID);
      iRc = bf_chat__sb_append_cstr(&stIds, acBuf);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_chat__append_row_body(&stPrompt, pstR, u32I, u32Count);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_chat__append_attach_dedup(
          pstR->pcAttachmentsJson, astSeen, &u32SeenCount, (uint32)ARRAY_SIZE(astSeen), &stPrompt,
          &stDedup, &pstOut->u32UniqueAttachCount, &pstOut->u32DedupSkippedCount);
    }
  }

  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_cstr(&stIds, "]");
  if (DM_OK == iRc)
    iRc = bf_chat__sb_append_cstr(&stDedup, "]");
  if (DM_OK != iRc)
  {
    bf_chat__sb_free(&stPrompt);
    bf_chat__sb_free(&stDedup);
    bf_chat__sb_free(&stIds);
    return iRc;
  }

  pstOut->pcMergedPrompt = stPrompt.pcBuf;
  pstOut->pcDedupAttachJson = stDedup.pcBuf;
  pstOut->pcFedMsgIdsJson = stIds.pcBuf;
  return DM_OK;
}

void bf_chat__db_fill_dispatch_channel(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                       dm_in int64 i64BotID, dm_in const char *pcKind,
                                       dm_io bf_chat_dispatch_out_st *pstOut)
{
  dm_stmt_st *pstStmt = NULL;

  memset(&s_stDispChanCtx, 0, sizeof(s_stDispChanCtx));
  if (NULL == pstOut)
  {
    return;
  }
  bf_chat__copy_str(pstOut->acConvKind, sizeof(pstOut->acConvKind), (NULL != pcKind) ? pcKind : "");
  pstOut->i64PeerBotID = 0;
  s_stDispChanCtx.i64ConvID = i64ConvID;
  s_stDispChanCtx.i64BotID = i64BotID;
  if ((NULL == pstDb) || (i64ConvID <= 0))
  {
    return;
  }
  if ((pstOut->i64FirstMsgID > 0) && (pstOut->i64LastMsgID >= pstOut->i64FirstMsgID))
  {
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT 1 FROM chat_msg WHERE conv_id=?1 AND id BETWEEN ?2 AND ?3 "
                            "AND sender_type='system' LIMIT 1;",
                            &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
      (void)dm_db_bind_int64(pstStmt, 2, pstOut->i64FirstMsgID);
      (void)dm_db_bind_int64(pstStmt, 3, pstOut->i64LastMsgID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        s_stDispChanCtx.bHasSystemMsg = DM_TRUE;
      }
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  if (0 != strcmp(pstOut->acConvKind, "dm_bot"))
  {
    return;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT bot_id FROM chat_conv_member "
                          "WHERE conv_id=?1 AND bot_id != ?2 LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 2, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstOut->i64PeerBotID = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if ((i64BotID > 0) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT c.id FROM chat_conv c JOIN chat_conv_member m ON m.conv_id=c.id "
                           "WHERE c.kind='dm_human' AND c.dissolved=0 AND m.bot_id=?1 "
                           "ORDER BY c.id ASC LIMIT 1;",
                           &pstStmt)))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      s_stDispChanCtx.i64DmHumanConvID = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
}

/* ======================== TOPIC_MSG 有序管道事件推送（BF-266） ======================== */

void bf_chat__emit_msg_created_push(dm_in const bf_chat_msg_send_out_st *pstOut,
                                    dm_in int64 i64ConvID, dm_in int64 i64ReplyToMsgID,
                                    dm_in int64 i64CreatedMs, dm_in const char *pcSenderType,
                                    dm_in const char *pcClientMsgID, dm_in const char *pcBodyText,
                                    dm_in const char *pcAttachmentsJson,
                                    dm_in const char *pcCardJsonOpt)
{
  bf_chat_strbuf_st stSb;
  char acHead[512];
  const char *pcCard =
      ((NULL != pcCardJsonOpt) && ('\0' != pcCardJsonOpt[0])) ? pcCardJsonOpt : "{}";
  const char *pcActMode = NULL;

  if (NULL == pstOut)
  {
    return;
  }
  pcActMode =
      ('\0' != pstOut->acActualDeliveryMode[0]) ? pstOut->acActualDeliveryMode : "immediate";
  bf_chat__sb_init(&stSb);
  (void)snprintf(
      acHead, sizeof(acHead),
      "{\"event\":\"msg_created\",\"kind\":\"msg_created\",\"id\":%lld,\"msg_id\":%lld,"
      "\"conv_id\":%lld,\"conv_seq\":%lld,\"queue_state\":\"%s\",\"exec_device_offline\":%s,"
      "\"actual_delivery_mode\":\"%s\",\"reply_to_msg_id\":%lld,\"fed_turn_id\":%lld,"
      "\"turn_id\":0,\"created_ms\":%lld,\"sender_type\":\"",
      (long long)pstOut->i64MsgID, (long long)pstOut->i64MsgID, (long long)i64ConvID,
      (long long)pstOut->i64ConvSeq, bf_chat__qstate_str(pstOut->eQueueState),
      pstOut->bExecDeviceOffline ? "true" : "false", pcActMode, (long long)i64ReplyToMsgID,
      (long long)pstOut->i64TurnID, (long long)i64CreatedMs);
  if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
      (DM_OK ==
       bf_chat__sb_append_json_escaped(&stSb, (NULL != pcSenderType) ? pcSenderType : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"client_msg_id\":\"")) &&
      (DM_OK ==
       bf_chat__sb_append_json_escaped(&stSb, (NULL != pcClientMsgID) ? pcClientMsgID : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"msg_uid\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstOut->acMsgUID)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"body_text\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, (NULL != pcBodyText) ? pcBodyText : "")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"card_json\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pcCard)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"attachments_json\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(
                    &stSb, (NULL != pcAttachmentsJson) ? pcAttachmentsJson : "[]")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\"}")))
  {
    bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.send", stSb.pcBuf);
  }
  bf_chat__sb_free(&stSb);
}

void bf_chat__emit_msg_dispatched_push(dm_in const bf_chat_dispatch_out_st *pstDisp)
{
  bf_chat_strbuf_st stSb;
  char acHead[384];
  const char *pcIds = NULL;

  if ((NULL == pstDisp) || (pstDisp->u32FedCount == 0u))
  {
    return;
  }
  pcIds = ((NULL != pstDisp->pcFedMsgIdsJson) && ('[' == pstDisp->pcFedMsgIdsJson[0]))
              ? pstDisp->pcFedMsgIdsJson
              : "[]";
  bf_chat__sb_init(&stSb);
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"event\":\"msg_dispatched\",\"kind\":\"msg_dispatched\",\"conv_id\":%lld,"
                 "\"bot_id\":%lld,\"turn_id\":%lld,\"fed_turn_id\":%lld,\"fed_count\":%u,"
                 "\"first_msg_id\":%lld,\"last_msg_id\":%lld,\"queue_state\":\"DISPATCHED\","
                 "\"turn_uid\":\"",
                 (long long)pstDisp->i64ConvID, (long long)pstDisp->i64BotID,
                 (long long)pstDisp->i64TurnID, (long long)pstDisp->i64TurnID, pstDisp->u32FedCount,
                 (long long)pstDisp->i64FirstMsgID, (long long)pstDisp->i64LastMsgID);
  if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstDisp->acTurnUID)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"fed_turn_uid\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstDisp->acTurnUID)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"fed_msg_ids\":")) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, pcIds)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "}")))
  {
    bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.dispatch", stSb.pcBuf);
  }
  bf_chat__sb_free(&stSb);
}

void bf_chat__emit_msg_requeued_push(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                     dm_in const int64 *pi64MsgIDs, dm_in uint32 u32Count)
{
  bf_chat_strbuf_st stSb;
  char acHead[192];
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((i64ConvID <= 0) || (NULL == pi64MsgIDs) || (0u == u32Count))
  {
    return;
  }
  bf_chat__sb_init(&stSb);
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"event\":\"msg_requeued\",\"kind\":\"msg_requeued\",\"conv_id\":%lld,"
                 "\"bot_id\":%lld,\"queue_state\":\"QUEUED\",\"msg_ids\":[",
                 (long long)i64ConvID, (long long)i64BotID);
  iRc = bf_chat__sb_append_cstr(&stSb, acHead);
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Count); u32I++)
  {
    char acNum[32];
    (void)snprintf(acNum, sizeof(acNum), "%s%lld", (u32I > 0u) ? "," : "",
                   (long long)pi64MsgIDs[u32I]);
    iRc = bf_chat__sb_append_cstr(&stSb, acNum);
  }
  if ((DM_OK == iRc) && (DM_OK == bf_chat__sb_append_cstr(&stSb, "]}")))
  {
    bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "msg.requeue", stSb.pcBuf);
  }
  bf_chat__sb_free(&stSb);
}

/* ======================== 按 Bot 解析最早待派发会话（BF-372） ======================== */

typedef struct bf_queued_conv_cand
{
  int64 i64ConvID;
  int64 i64ProjID;
  char acKind[BF_CHAT_SHORT_CAP];
} bf_queued_conv_cand_st;

bool_t bf_chat__db_queued_conv_matches_bot(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                           dm_in const char *pcKind, dm_in int64 i64BotID,
                                           dm_in const bf_chat_rt_snap_st *pstSnap)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bMatch = DM_FALSE;

  if ((NULL == pstDb) || (i64ConvID <= 0) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT sender_bot_id, body_text FROM chat_msg "
                          "WHERE conv_id=?1 AND queue_state='QUEUED' "
                          "ORDER BY conv_seq ASC, id ASC LIMIT ?2;",
                          &pstStmt))
  {
    return DM_FALSE;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  (void)dm_db_bind_int(pstStmt, 2, (int)BF_CHAT_BATCH_MSG_MAX);
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    int64 i64SenderBot = dm_db_col_int64(pstStmt, 0);
    const char *pcBody = dm_db_col_text(pstStmt, 1);
    int64 i64Primary = 0;
    int iResRc = DM_OK;

    if (i64SenderBot == i64BotID)
    {
      continue;
    }
    if ((NULL != pcKind) && (0 == strcmp(pcKind, "dm_human")))
    {
      bMatch = DM_TRUE;
      break;
    }
    if ((NULL != pcBody) && (DM_TRUE == bf_chat_has_nowake_marker(pcBody)))
    {
      continue;
    }
    iResRc = bf_chat__db_resolve_group_targets(pstDb, pcKind, i64ConvID, i64SenderBot,
                                               (NULL != pcBody) ? pcBody : "", pstSnap, &i64Primary,
                                               NULL, 0u, NULL);
    /* BF-648: 扫描最多 64 条 QUEUED，任一条明确指派或无他指即命中，消除 LIMIT 1 队头阻塞 */
    if ((DM_OK != iResRc) || (0 == i64Primary) || (i64Primary == i64BotID))
    {
      bMatch = DM_TRUE;
      break;
    }
  }
  dm_db_finalize(pstStmt);
  return bMatch;
}

int bf_chat__db_find_bot_queued_conv_for_bot(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                             dm_in const bf_chat_rt_snap_st *pstSnap,
                                             dm_in int64 i64ExcludeConvID,
                                             dm_in bool_t bIncludeUnread,
                                             dm_out int64 *pi64ConvIDOut,
                                             dm_out int64 *pi64ProjIDOut)
{
  dm_stmt_st *pstStmt = NULL;
  bf_queued_conv_cand_st astCands[32];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  *pi64ConvIDOut = 0;
  if (NULL != pi64ProjIDOut)
  {
    *pi64ProjIDOut = 0;
  }
  if ((NULL == pstDb) || (i64BotID <= 0))
  {
    return DM_OK;
  }
  memset(astCands, 0, sizeof(astCands));
  iRc = dm_db_prep(pstDb,
                   "SELECT m.conv_id, c.proj_id, c.kind FROM chat_msg m "
                   "JOIN chat_conv c ON c.id = m.conv_id "
                   "JOIN chat_conv_member cm ON cm.conv_id = c.id "
                   "WHERE cm.bot_id=?1 AND c.dissolved=0 AND m.queue_state='QUEUED' "
                   "  AND (?2<=0 OR m.conv_id!=?2) "
                   "GROUP BY m.conv_id "
                   "ORDER BY CASE WHEN c.kind='dm_human' THEN 0 "
                   "              WHEN MAX(CASE WHEN m.sender_type='human' THEN 1 ELSE 0 END)=1 "
                   "              THEN 1 ELSE 2 END ASC, MIN(m.id) ASC "
                   "LIMIT 32;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
  (void)dm_db_bind_int64(pstStmt, 2, i64ExcludeConvID);
  while ((u32Cnt < (uint32)ARRAY_SIZE(astCands)) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    astCands[u32Cnt].i64ConvID = dm_db_col_int64(pstStmt, 0);
    astCands[u32Cnt].i64ProjID = dm_db_col_int64(pstStmt, 1);
    bf_chat__copy_str(astCands[u32Cnt].acKind, sizeof(astCands[u32Cnt].acKind),
                      dm_db_col_text(pstStmt, 2));
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (DM_TRUE == bf_chat__db_queued_conv_matches_bot(pstDb, astCands[u32I].i64ConvID,
                                                       astCands[u32I].acKind, i64BotID, pstSnap))
    {
      *pi64ConvIDOut = astCands[u32I].i64ConvID;
      if (NULL != pi64ProjIDOut)
      {
        *pi64ProjIDOut = astCands[u32I].i64ProjID;
      }
      return DM_OK;
    }
  }
  if (DM_FALSE == bIncludeUnread)
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT u.conv_id, c.proj_id FROM chat_unread_pending u "
                   "JOIN chat_conv c ON c.id = u.conv_id "
                   "WHERE u.bot_id=?1 AND u.consumed_turn_id=0 AND u.want_wake>0 "
                   "  AND c.dissolved=0 AND (?2<=0 OR u.conv_id!=?2) "
                   "ORDER BY CASE WHEN c.kind='dm_human' THEN 0 ELSE 1 END ASC, u.id ASC LIMIT 1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
  (void)dm_db_bind_int64(pstStmt, 2, i64ExcludeConvID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    *pi64ConvIDOut = dm_db_col_int64(pstStmt, 0);
    if (NULL != pi64ProjIDOut)
    {
      *pi64ProjIDOut = dm_db_col_int64(pstStmt, 1);
    }
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

bool_t bf_chat__db_find_dm_human_queued_conv(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                             dm_out int64 *pi64ConvIDOut,
                                             dm_out int64 *pi64ProjIDOut)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bFound = DM_FALSE;

  if (NULL != pi64ConvIDOut)
  {
    *pi64ConvIDOut = 0;
  }
  if (NULL != pi64ProjIDOut)
  {
    *pi64ProjIDOut = 0;
  }
  if ((NULL == pstDb) || (i64BotID <= 0))
  {
    return DM_FALSE;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT m.conv_id, c.proj_id FROM chat_msg m "
                          "JOIN chat_conv c ON c.id = m.conv_id "
                          "JOIN chat_conv_member cm ON cm.conv_id = c.id "
                          "WHERE cm.bot_id=?1 AND c.dissolved=0 AND c.kind='dm_human' "
                          "  AND m.queue_state='QUEUED' "
                          "GROUP BY m.conv_id ORDER BY MIN(m.id) ASC LIMIT 1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      if (NULL != pi64ConvIDOut)
      {
        *pi64ConvIDOut = dm_db_col_int64(pstStmt, 0);
      }
      if (NULL != pi64ProjIDOut)
      {
        *pi64ProjIDOut = dm_db_col_int64(pstStmt, 1);
      }
      bFound = DM_TRUE;
    }
    dm_db_finalize(pstStmt);
  }
  return bFound;
}

int bf_chat__db_count_conv_queued(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                  dm_out int64 *pi64CntOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(
      pstDb, "SELECT COUNT(1) FROM chat_msg WHERE conv_id=?1 AND queue_state='QUEUED';", &pstStmt);
  *pi64CntOut = 0;
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    *pi64CntOut = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}
