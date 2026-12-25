/**
 ******************************************************************************
 * @file    bf_api_acp_audio.c
 * @brief   BF-255 cap_audio 音频块构造/降级（从 bf_api_acp_proto.c 拆出守 <=1500L）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.audio"

#include "bf_api_acp_priv.h"

#include <stdio.h>
#include <string.h>

int bf_acp_build_audio_block(dm_in const bf_acp_audio_req_st *pstReq,
                             dm_out bf_acp_audio_block_st *pstOut)
{
  bf_chat_audio_in_st stDecIn;
  bf_chat_audio_res_st stDecOut;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acSize[64];
  int iRc = DM_OK;

  if ((NULL == pstReq) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  memset(&stDecIn, 0, sizeof(stDecIn));
  memset(&stDecOut, 0, sizeof(stDecOut));
  stDecIn.bCapAudio = pstReq->bCapAudio;
  stDecIn.pcMime = pstReq->pcMime;
  stDecIn.u64SizeBytes = pstReq->u64SizeBytes;
  stDecIn.pcFilePath = pstReq->pcFilePath;

  iRc = bf_chat_audio_decide(&stDecIn, &stDecOut);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstOut->bDowngraded = stDecOut.bDowngraded;
  bf_acp__copy_str(pstOut->acReason, sizeof(pstOut->acReason), stDecOut.acReason);

  if (BF_AUDIO_KIND_AUDIO == stDecOut.eBlockKind)
  {
    char *pcB64 = NULL;
    pstOut->eBlockKind = BF_ACP_B_AUDIO;
    iRc = bf_acp__base64_encode_buf(pstReq->pu8RawBytes, pstReq->uRawLen, &pcB64);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"type\":\"audio\",\"mimeType\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap,
                                       (NULL != pstReq->pcMime) ? pstReq->pcMime : "");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"data\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pcB64);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
    }
    dm_free_tag(pcB64);
  }
  else
  {
    pstOut->eBlockKind = BF_ACP_B_LINK;
    (void)snprintf(acSize, sizeof(acSize),
                   ",\"size\":%llu,\"reason\":", (unsigned long long)pstReq->u64SizeBytes);
    iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"type\":\"resource_link\",\"uri\":");
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap,
                                       (NULL != pstReq->pcFilePath) ? pstReq->pcFilePath : "");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",\"mimeType\":");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap,
                                       (NULL != pstReq->pcMime) ? pstReq->pcMime : "");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acSize);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOut->acReason);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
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
  pstOut->pcJsonBlock = pcBuf;
  return DM_OK;
}

void bf_acp_audio_block_free(dm_io bf_acp_audio_block_st *pstBlock)
{
  if ((NULL != pstBlock) && (NULL != pstBlock->pcJsonBlock))
  {
    dm_free_tag(pstBlock->pcJsonBlock);
    pstBlock->pcJsonBlock = NULL;
  }
}
