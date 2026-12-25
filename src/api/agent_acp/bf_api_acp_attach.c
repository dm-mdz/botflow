/**
 ******************************************************************************
 * @file    bf_api_acp_attach.c
 * @brief   L4 ACP 附件多模态块构建（Base64 图片内联 / 20 MiB 大文件纯路径引用 /
 *          file:// URI 编码）、附件 JSON 序列化与去重解析、父目录探测。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.attach"

#include "bf_api_acp_priv.h"

#include <dm/fs_util.h>

#include <stdio.h>
#include <string.h>

typedef struct bf_acp_att_sink
{
  char **ppcBuf;
  size_t *puLen;
  size_t *puCap;
  size_t uB64BudgetUsed;
  uint32 u32ImgSent;
  uint32 u32LinkSent;
} bf_acp_att_sink_st;

static bool_t bf_acp__is_image_mime(dm_in const char *pcMime)
{
  static const char s_acPref[] = "image/";
  size_t uI = 0u;

  if (NULL == pcMime)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < 6u; uI++)
  {
    if (bf_ascii_lower(pcMime[uI]) != s_acPref[uI])
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t bf_acp__stat_regular_file(dm_in const char *pcPath, dm_out uint64 *pu64SizeOut)
{
  dm_fs_st stFs;
  bool_t bRegular = DM_FALSE;

  if (NULL != pu64SizeOut)
  {
    *pu64SizeOut = 0u;
  }
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL))
  {
    const dm_stat_st *pstSt = dm_fs_get_statbuf(&stFs);
    if ((NULL != pstSt) && (0100000u == ((uint64)pstSt->st_mode & 0170000u)))
    {
      bRegular = DM_TRUE;
      if (NULL != pu64SizeOut)
      {
        *pu64SizeOut = (uint64)pstSt->st_size;
      }
    }
  }
  dm_fs_req_cleanup(&stFs);
  return bRegular;
}

int bf_acp__base64_encode_buf(dm_in const uint8 *pu8In, dm_in size_t uInLen, dm_out char **ppcOut)
{
  static const char s_acB64[65] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t uOutLen = 0u;
  char *pcOut = NULL;
  size_t uI = 0u;
  size_t uO = 0u;

  if (NULL == ppcOut)
  {
    return DM_INVALID;
  }
  *ppcOut = NULL;
  if ((0u == uInLen) || (NULL == pu8In))
  {
    pcOut = (char *)dm_malloc_tag(1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pcOut)
    {
      return DM_ALLOC;
    }
    pcOut[0] = '\0';
    *ppcOut = pcOut;
    return DM_OK;
  }
  if (uInLen > BF_ACP_IMAGE_MAX_BYTES)
  {
    return DM_OVERFLOW;
  }
  uOutLen = ((uInLen + 2u) / 3u) * 4u;
  pcOut = (char *)dm_malloc_tag(uOutLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcOut)
  {
    return DM_ALLOC;
  }
  for (uI = 0u; uI < uInLen; uI += 3u)
  {
    uint32 u32A = (uint32)pu8In[uI];
    uint32 u32B = ((uI + 1u) < uInLen) ? (uint32)pu8In[uI + 1u] : 0u;
    uint32 u32C = ((uI + 2u) < uInLen) ? (uint32)pu8In[uI + 2u] : 0u;
    uint32 u32Trip = (u32A << 16u) | (u32B << 8u) | u32C;
    pcOut[uO++] = s_acB64[(u32Trip >> 18u) & 0x3Fu];
    pcOut[uO++] = s_acB64[(u32Trip >> 12u) & 0x3Fu];
    pcOut[uO++] = ((uI + 1u) < uInLen) ? s_acB64[(u32Trip >> 6u) & 0x3Fu] : '=';
    pcOut[uO++] = ((uI + 2u) < uInLen) ? s_acB64[u32Trip & 0x3Fu] : '=';
  }
  pcOut[uO] = '\0';
  *ppcOut = pcOut;
  return DM_OK;
}

static int bf_acp__build_file_uri(dm_in const char *pcPath, dm_out char **ppcUriOut)
{
  static const char s_acHex[] = "0123456789ABCDEF";
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  size_t uI = 0u;
  int iRc = DM_OK;

  if ((NULL == pcPath) || (NULL == ppcUriOut))
  {
    return DM_INVALID;
  }
  *ppcUriOut = NULL;
  if (0 == strncmp(pcPath, "file://", 7u))
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, pcPath);
    if (DM_OK != iRc)
    {
      if (NULL != pcBuf)
      {
        dm_free_tag(pcBuf);
      }
      return iRc;
    }
    *ppcUriOut = pcBuf;
    return DM_OK;
  }
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ('/' == pcPath[0]) ? "file://" : "file:///");
  for (uI = 0u; (DM_OK == iRc) && ('\0' != pcPath[uI]); uI++)
  {
    unsigned char uc = (unsigned char)pcPath[uI];
    if ('\\' == uc)
    {
      iRc = bf_acp__sb_append(&pcBuf, &uLen, &uCap, "/", 1u);
    }
    else if (((uc >= 'A') && (uc <= 'Z')) || ((uc >= 'a') && (uc <= 'z')) ||
             ((uc >= '0') && (uc <= '9')) || ('/' == uc) || ('-' == uc) || ('_' == uc) ||
             ('.' == uc) || ('~' == uc) || (':' == uc))
    {
      char cCh = (char)uc;
      iRc = bf_acp__sb_append(&pcBuf, &uLen, &uCap, &cCh, 1u);
    }
    else
    {
      char acEsc[4];
      acEsc[0] = '%';
      acEsc[1] = s_acHex[(uc >> 4u) & 0x0Fu];
      acEsc[2] = s_acHex[uc & 0x0Fu];
      acEsc[3] = '\0';
      iRc = bf_acp__sb_append(&pcBuf, &uLen, &uCap, acEsc, 3u);
    }
  }
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
    {
      dm_free_tag(pcBuf);
    }
    return iRc;
  }
  *ppcUriOut = pcBuf;
  return DM_OK;
}

static int bf_acp__try_append_image_block(dm_in const char *pcPath, dm_in const char *pcMime,
                                          dm_io uint64 *pu64EffSize,
                                          dm_io bf_acp_att_sink_st *pstSink,
                                          dm_out bool_t *pbSentOut)
{
  uint64 u64FSize = 0u;
  size_t uEstB64 = 0u;
  char *pcRaw = NULL;
  size_t uRawLen = 0u;
  char *pcB64 = NULL;
  int iRc = DM_OK;

  *pbSentOut = DM_FALSE;
  if (DM_FALSE == bf_acp__stat_regular_file(pcPath, &u64FSize))
  {
    return DM_OK;
  }
  if ((NULL != pu64EffSize) && (0u == *pu64EffSize))
  {
    *pu64EffSize = u64FSize;
  }
  if ((0u == u64FSize) || (u64FSize > BF_ACP_IMAGE_MAX_BYTES) ||
      (u64FSize > (uint64)BF_LARGE_FILE_PATH_REF_BYTES))
  {
    return DM_OK;
  }
  uEstB64 = (size_t)(((u64FSize + 2u) / 3u) * 4u);
  if ((pstSink->uB64BudgetUsed + uEstB64) > BF_ACP_IMAGE_TOTAL_B64_BUDGET)
  {
    return DM_OK;
  }
  if ((DM_OK != dm_fs_read_file(pcPath, BF_ACP_IMAGE_MAX_BYTES, &pcRaw, &uRawLen)) ||
      (NULL == pcRaw) || (0u == uRawLen))
  {
    if (NULL != pcRaw)
    {
      dm_free(pcRaw);
    }
    return DM_OK;
  }
  if ((DM_OK != bf_acp__base64_encode_buf((const uint8 *)pcRaw, uRawLen, &pcB64)) ||
      (NULL == pcB64))
  {
    dm_free(pcRaw);
    return DM_OK;
  }
  dm_free(pcRaw);

  iRc = bf_acp__sb_append_cstr(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap,
                               "{\"type\":\"image\",\"data\":");
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap, pcB64);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap, ",\"mimeType\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap, pcMime);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap, "}");
  }
  pstSink->uB64BudgetUsed += strlen(pcB64);
  pstSink->u32ImgSent++;
  *pbSentOut = DM_TRUE;
  dm_free_tag(pcB64);
  return iRc;
}

static int bf_acp__append_resource_link_block(dm_in const bf_acp_attach_item_st *pstA,
                                              dm_in const char *pcMime, dm_in const char *pcName,
                                              dm_in uint64 u64EffSize,
                                              dm_io bf_acp_att_sink_st *pstSink)
{
  char *pcUri = NULL;
  const char *pcUseUri = "";
  char acMetaText[1792];
  int iRc = DM_OK;

  if (('\0' != pstA->acPath[0]) && (DM_OK == bf_acp__build_file_uri(pstA->acPath, &pcUri)) &&
      (NULL != pcUri))
  {
    pcUseUri = pcUri;
  }
  iRc = bf_acp__sb_append_cstr(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap,
                               "{\"type\":\"resource_link\",\"uri\":");
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap, pcUseUri);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap, ",\"name\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap, pcName);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap, ",\"mimeType\":");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_json_str(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap, pcMime);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap, "}");
  }
  if (NULL != pcUri)
  {
    dm_free_tag(pcUri);
  }
  pstSink->u32LinkSent++;

  /* 同时附加精简结构化路径元信息文本块，供模型按需调用本地文件工具分段读取 */
  if ((DM_OK == iRc) && ('\0' != pstA->acPath[0]))
  {
    (void)snprintf(acMetaText, sizeof(acMetaText),
                   "[大文件/本地路径引用] path=%s | name=%s | size=%llu | mime=%s"
                   "（未内联原文件以节省内存与上下文开销，请使用本地文件工具按需分段读取）",
                   pstA->acPath, pcName, (unsigned long long)u64EffSize, pcMime);
    iRc = bf_acp__sb_append_cstr(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap,
                                 ",{\"type\":\"text\",\"text\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap, acMetaText);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(pstSink->ppcBuf, pstSink->puLen, pstSink->puCap, "}");
    }
  }
  return iRc;
}

int bf_acp__append_attachment_blocks(dm_in const bf_acp_slot_st *pstSlot,
                                     dm_in const bf_acp_attach_item_st *pastAtts,
                                     dm_in uint32 u32AttCount, dm_in bool_t bNeedLeadingComma,
                                     dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                     dm_out uint32 *pu32ImgSent, dm_out uint32 *pu32LinkSent)
{
  bf_acp_att_sink_st stSink;
  uint32 u32I = 0u;
  bool_t bNeedComma = bNeedLeadingComma;
  int iRc = DM_OK;

  if (NULL != pu32ImgSent)
  {
    *pu32ImgSent = 0u;
  }
  if (NULL != pu32LinkSent)
  {
    *pu32LinkSent = 0u;
  }
  if ((NULL == pstSlot) || (NULL == pastAtts) || (0u == u32AttCount))
  {
    return DM_OK;
  }
  memset(&stSink, 0, sizeof(stSink));
  stSink.ppcBuf = ppcBuf;
  stSink.puLen = puLen;
  stSink.puCap = puCap;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32AttCount); u32I++)
  {
    const bf_acp_attach_item_st *pstA = &pastAtts[u32I];
    const char *pcMime =
        ('\0' != pstA->acMimeType[0]) ? pstA->acMimeType : "application/octet-stream";
    const char *pcName = ('\0' != pstA->acName[0]) ? pstA->acName : "attachment";
    bool_t bSentImage = DM_FALSE;
    bool_t bForcePathRef = DM_FALSE;
    uint64 u64EffSize = pstA->u64SizeBytes;

    if (DM_TRUE == bNeedComma)
    {
      iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
    }
    if (DM_OK != iRc)
    {
      break;
    }

    /* 20 MiB 大文件纯路径直传、显式 delivery_mode=="path_ref" 或非图片：绝不读入原文件转 Base64 */
    bForcePathRef = ((0 == strcmp(pstA->acDeliveryMode, "path_ref")) ||
                     (pstA->u64SizeBytes > (uint64)BF_LARGE_FILE_PATH_REF_BYTES) ||
                     (DM_FALSE == bf_acp__is_image_mime(pcMime)))
                        ? DM_TRUE
                        : DM_FALSE;

    if ((DM_FALSE == bForcePathRef) && (DM_TRUE == pstSlot->stCaps.bCapImage) &&
        ('\0' != pstA->acPath[0]))
    {
      iRc = bf_acp__try_append_image_block(pstA->acPath, pcMime, &u64EffSize, &stSink, &bSentImage);
    }
    if ((DM_FALSE == bSentImage) && (DM_OK == iRc))
    {
      iRc = bf_acp__append_resource_link_block(pstA, pcMime, pcName, u64EffSize, &stSink);
    }
    bNeedComma = DM_TRUE;
  }
  if (NULL != pu32ImgSent)
  {
    *pu32ImgSent = stSink.u32ImgSent;
  }
  if (NULL != pu32LinkSent)
  {
    *pu32LinkSent = stSink.u32LinkSent;
  }
  return iRc;
}

uint32 bf_acp__parse_dedup_attachments(dm_in const char *pcJson,
                                       dm_out bf_acp_attach_item_st *pastOut, dm_in uint32 u32Cap)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iErr = DM_OK;

  if ((NULL == pcJson) || ('\0' == pcJson[0]) || (NULL == pastOut) || (0u == u32Cap))
  {
    return 0u;
  }
  pstDoc = dm_json_read(pcJson, strlen(pcJson), 0u, &iErr);
  if (NULL == pstDoc)
  {
    return 0u;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  for (u32I = 0u; (u32I < u32Cap) && (u32I < BF_ACP_ATTACH_MAX); u32I++)
  {
    char acPtr[64];
    const char *pcAid = NULL;
    const char *pcPath = NULL;
    const char *pcSha = NULL;
    const char *pcName = NULL;
    const char *pcMime = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "/%u/attachment_id", u32I);
    pcAid = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcAid)
    {
      (void)snprintf(acPtr, sizeof(acPtr), "/%u/attach_id", u32I);
      pcAid = dm_json_str(pstRoot, acPtr, NULL);
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/%u/path", u32I);
    pcPath = dm_json_str(pstRoot, acPtr, NULL);
    (void)snprintf(acPtr, sizeof(acPtr), "/%u/sha256", u32I);
    pcSha = dm_json_str(pstRoot, acPtr, NULL);
    (void)snprintf(acPtr, sizeof(acPtr), "/%u/name", u32I);
    pcName = dm_json_str(pstRoot, acPtr, NULL);
    if ((NULL == pcAid) && (NULL == pcPath) && (NULL == pcSha) && (NULL == pcName))
    {
      break;
    }

    (void)snprintf(acPtr, sizeof(acPtr), "/%u/mime_type", u32I);
    pcMime = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcMime)
    {
      (void)snprintf(acPtr, sizeof(acPtr), "/%u/mime", u32I);
      pcMime = dm_json_str(pstRoot, acPtr, "application/octet-stream");
    }
    memset(&pastOut[u32Cnt], 0, sizeof(pastOut[u32Cnt]));
    bf_acp__copy_str(pastOut[u32Cnt].acAttachmentID, sizeof(pastOut[0].acAttachmentID),
                     (NULL != pcAid) ? pcAid : "");
    bf_acp__copy_str(pastOut[u32Cnt].acPath, sizeof(pastOut[0].acPath),
                     (NULL != pcPath) ? pcPath : "");
    bf_acp__copy_str(pastOut[u32Cnt].acSha256, sizeof(pastOut[0].acSha256),
                     (NULL != pcSha) ? pcSha : "");
    bf_acp__copy_str(pastOut[u32Cnt].acName, sizeof(pastOut[0].acName),
                     (NULL != pcName) ? pcName : "attachment");
    bf_acp__copy_str(pastOut[u32Cnt].acMimeType, sizeof(pastOut[0].acMimeType),
                     (NULL != pcMime) ? pcMime : "application/octet-stream");
    (void)snprintf(acPtr, sizeof(acPtr), "/%u/size_bytes", u32I);
    pastOut[u32Cnt].u64SizeBytes = dm_json_u64(pstRoot, acPtr, 0u);
    (void)snprintf(acPtr, sizeof(acPtr), "/%u/delivery_mode", u32I);
    bf_acp__copy_str(pastOut[u32Cnt].acDeliveryMode, sizeof(pastOut[0].acDeliveryMode),
                     dm_json_str(pstRoot, acPtr, ""));
    u32Cnt++;
  }
  dm_json_doc_free(pstDoc);
  return u32Cnt;
}

char *bf_acp__serialize_att_items(dm_in const bf_acp_attach_item_st *pastAtts, dm_in uint32 u32Cnt)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pastAtts) || (0u == u32Cnt))
  {
    pcBuf = (char *)dm_malloc_tag(3u, DM_MEM_TAG_SCENARIO);
    if (NULL != pcBuf)
    {
      memcpy(pcBuf, "[]", 3u);
    }
    return pcBuf;
  }
  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "[");
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
  {
    const bf_acp_attach_item_st *pstA = &pastAtts[u32I];
    char acTail[64];
    if (u32I > 0u)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"attachment_id\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstA->acAttachmentID);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"path\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstA->acPath);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"sha256\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstA->acSha256);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"name\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstA->acName);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"mime_type\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstA->acMimeType);
    }
    if (DM_OK == iRc)
    {
      (void)snprintf(acTail, sizeof(acTail), ",\"size_bytes\":%llu}",
                     (unsigned long long)pstA->u64SizeBytes);
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acTail);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]");
  }
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
    {
      dm_free_tag(pcBuf);
    }
    return NULL;
  }
  return pcBuf;
}

bool_t bf_acp__extract_parent_dir(dm_in const char *pcPath, dm_out char *pcDirOut,
                                  dm_in size_t uCap)
{
  const char *pcLast = NULL;
  const char *pcP = NULL;
  size_t uLen = 0u;
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;

  if ((NULL == pcPath) || ('\0' == pcPath[0]) || (NULL == pcDirOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  for (pcP = pcPath; '\0' != *pcP; pcP++)
  {
    if (('/' == *pcP) || ('\\' == *pcP))
    {
      pcLast = pcP;
    }
  }
  if ((NULL == pcLast) || (pcLast == pcPath))
  {
    return DM_FALSE;
  }
  uLen = (size_t)(pcLast - pcPath);
  if (uLen >= uCap)
  {
    uLen = uCap - 1u;
  }
  memcpy(pcDirOut, pcPath, uLen);
  pcDirOut[uLen] = '\0';
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcDirOut, NULL))
  {
    uint64 u64Mode = (uint64)dm_fs_get_statbuf(&stFs)->st_mode;
    if (0040000u == (u64Mode & 0170000u))
    {
      bOk = DM_TRUE;
    }
  }
  dm_fs_req_cleanup(&stFs);
  return bOk;
}
