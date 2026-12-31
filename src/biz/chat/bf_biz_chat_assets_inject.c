/**
 ******************************************************************************
 * @file    bf_biz_chat_assets_inject.c
 * @brief   B2 Bot 首轮系统提示资产注入：Skills 渐进式披露索引（<= 2KB）与
 *          Prompts 常驻系统指令（mode == "system_append"）（BF-525）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.assets"

#include "bf_biz_chat_priv.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define BF_CHAT_SKILLS_INDEX_MAX_BYTES 2048u
#define BF_CHAT_SYS_PROMPTS_MAX_BYTES 2048u

static int assets_inject__buf_append(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                     dm_in const char *pcData, dm_in size_t uAdd)
{
  size_t uNeed = 0u;
  size_t uNewCap = 0u;
  char *pcNew = NULL;

  if ((NULL == pcData) || (0u == uAdd))
  {
    return DM_OK;
  }
  uNeed = *puLen + uAdd + 1u;
  if (uNeed > *puCap)
  {
    uNewCap = (0u == *puCap) ? 512u : *puCap;
    while (uNewCap < uNeed)
    {
      uNewCap *= 2u;
    }
    if (NULL == *ppcBuf)
    {
      pcNew = (char *)dm_malloc_tag(uNewCap, DM_MEM_TAG_SCENARIO);
    }
    else
    {
      pcNew = (char *)dm_realloc_tag(*ppcBuf, uNewCap);
    }
    if (NULL == pcNew)
    {
      return DM_ALLOC;
    }
    *ppcBuf = pcNew;
    *puCap = uNewCap;
  }
  memcpy(*ppcBuf + *puLen, pcData, uAdd);
  *puLen += uAdd;
  (*ppcBuf)[*puLen] = '\0';
  return DM_OK;
}

static void assets_inject__copy_flat(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc)
{
  size_t uOut = 0u;
  size_t uI = 0u;

  if ((NULL == pcDst) || (0u == uCap))
  {
    return;
  }
  pcDst[0] = '\0';
  if (NULL == pcSrc)
  {
    return;
  }
  for (uI = 0u; ('\0' != pcSrc[uI]) && ((uOut + 1u) < uCap); uI++)
  {
    char cCh = pcSrc[uI];
    pcDst[uOut++] = (('\r' == cCh) || ('\n' == cCh)) ? ' ' : cCh;
  }
  uOut = bf_chat__utf8_safe_len(pcDst, uOut, uOut);
  pcDst[uOut] = '\0';
}

static int assets_inject__build_skills_block(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                             dm_io bf_chat_strbuf_st *pstOut)
{
  bf_acct_asset_item_st *pastSkills = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;
  static const char s_acHdr[] = "[AVAILABLE_SKILLS]\n";

  pastSkills =
      (bf_acct_asset_item_st *)dm_calloc_tag(64u, sizeof(*pastSkills), DM_MEM_TAG_SCENARIO);
  if (NULL == pastSkills)
  {
    return DM_ALLOC;
  }
  u32Cnt = catalog_assets_for_bot(i64ProjID, i64BotID, "skill", pastSkills, 64u);
  if (0u == u32Cnt)
  {
    dm_free_tag(pastSkills);
    return DM_OK;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    char acTrig[80];
    char acSum[128];
    char acRef[128];
    char acLine[384];
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = NULL;
    size_t uLineLen = 0u;

    if ('\0' == pastSkills[u32I].acName[0])
    {
      continue;
    }
    assets_inject__copy_flat(acTrig, sizeof(acTrig), pastSkills[u32I].acName);
    assets_inject__copy_flat(acSum, sizeof(acSum), pastSkills[u32I].acName);
    (void)snprintf(acRef, sizeof(acRef), "asset:%lld", (long long)pastSkills[u32I].i64AssetID);

    if ('\0' != pastSkills[u32I].acSpecJson[0])
    {
      pstDoc = dm_json_read(pastSkills[u32I].acSpecJson, strlen(pastSkills[u32I].acSpecJson),
                            16384u, &iErr);
      if (NULL != pstDoc)
      {
        const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
        const char *pcT = dm_json_str(pstR, "/trigger_name", "");
        const char *pcS = dm_json_str(pstR, "/summary", "");
        const char *pcD = dm_json_str(pstR, "/description", "");
        const char *pcP = dm_json_str(pstR, "/content_or_path", "");
        if ('\0' != pcT[0])
        {
          assets_inject__copy_flat(acTrig, sizeof(acTrig), pcT);
        }
        if ('\0' != pcS[0])
        {
          assets_inject__copy_flat(acSum, sizeof(acSum), pcS);
        }
        else if ('\0' != pcD[0])
        {
          assets_inject__copy_flat(acSum, sizeof(acSum), pcD);
        }
        if ('\0' != pcP[0])
        {
          assets_inject__copy_flat(acRef, sizeof(acRef), pcP);
        }
        dm_json_doc_free(pstDoc);
      }
    }
    {
      int iN = snprintf(acLine, sizeof(acLine), "- /%s: %s (ref: %s)\n", acTrig, acSum, acRef);
      uLineLen = strlen(acLine);
      if ((iN < 0) || ((size_t)iN >= sizeof(acLine)))
      {
        uLineLen = bf_chat__utf8_safe_len(acLine, uLineLen, sizeof(acLine) - 2u);
        acLine[uLineLen++] = '\n';
        acLine[uLineLen] = '\0';
      }
    }
    if (0u == pstOut->uLen)
    {
      if ((strlen(s_acHdr) + uLineLen) > BF_CHAT_SKILLS_INDEX_MAX_BYTES)
      {
        break;
      }
      if (DM_OK != bf_chat__sb_append_cstr(pstOut, s_acHdr))
      {
        iRc = DM_ALLOC;
        break;
      }
    }
    if ((pstOut->uLen + uLineLen) > BF_CHAT_SKILLS_INDEX_MAX_BYTES)
    {
      break;
    }
    if (DM_OK != bf_chat__sb_append(pstOut, acLine, uLineLen))
    {
      iRc = DM_ALLOC;
      break;
    }
  }
  dm_free_tag(pastSkills);
  return iRc;
}

static int assets_inject__build_prompts_block(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                              dm_io bf_chat_strbuf_st *pstOut)
{
  bf_acct_asset_item_st *pastPrompts = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;
  static const char s_acHdr[] = "[BOT_SYSTEM_PROMPTS]\n";

  pastPrompts =
      (bf_acct_asset_item_st *)dm_calloc_tag(64u, sizeof(*pastPrompts), DM_MEM_TAG_SCENARIO);
  if (NULL == pastPrompts)
  {
    return DM_ALLOC;
  }
  u32Cnt = catalog_assets_for_bot(i64ProjID, i64BotID, "prompt", pastPrompts, 64u);
  if (0u == u32Cnt)
  {
    dm_free_tag(pastPrompts);
    return DM_OK;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = NULL;
    const dm_json_val_t *pstR = NULL;
    const char *pcMode = NULL;
    const char *pcContent = NULL;
    size_t uNeedHdr = (0u == pstOut->uLen) ? strlen(s_acHdr) : 0u;
    size_t uPrefixLen = 0u;
    size_t uContentLen = 0u;
    size_t uRemain = 0u;
    char acPrefix[160];

    if ('\0' == pastPrompts[u32I].acSpecJson[0])
    {
      continue;
    }
    pstDoc = dm_json_read(pastPrompts[u32I].acSpecJson, strlen(pastPrompts[u32I].acSpecJson),
                          16384u, &iErr);
    if (NULL == pstDoc)
    {
      continue;
    }
    pstR = dm_json_doc_root(pstDoc);
    pcMode = dm_json_str(pstR, "/mode", "slash_template");
    pcContent = dm_json_str(pstR, "/content", "");
    if ((0 != strcmp(pcMode, "system_append")) || ('\0' == pcContent[0]))
    {
      dm_json_doc_free(pstDoc);
      continue;
    }
    {
      int iN = snprintf(
          acPrefix, sizeof(acPrefix),
          "- %s: ", ('\0' != pastPrompts[u32I].acName[0]) ? pastPrompts[u32I].acName : "prompt");
      uPrefixLen = strlen(acPrefix);
      if ((iN < 0) || ((size_t)iN >= sizeof(acPrefix)))
      {
        uPrefixLen = bf_chat__utf8_safe_len(acPrefix, uPrefixLen, sizeof(acPrefix) - 3u);
        acPrefix[uPrefixLen++] = ':';
        acPrefix[uPrefixLen++] = ' ';
        acPrefix[uPrefixLen] = '\0';
      }
    }
    if ((pstOut->uLen + uNeedHdr + uPrefixLen + 2u) > BF_CHAT_SYS_PROMPTS_MAX_BYTES)
    {
      dm_json_doc_free(pstDoc);
      break;
    }
    if ((uNeedHdr > 0u) && (DM_OK != bf_chat__sb_append_cstr(pstOut, s_acHdr)))
    {
      dm_json_doc_free(pstDoc);
      iRc = DM_ALLOC;
      break;
    }
    uRemain = BF_CHAT_SYS_PROMPTS_MAX_BYTES - pstOut->uLen - uPrefixLen - 1u;
    uContentLen = bf_chat__utf8_safe_len(pcContent, strlen(pcContent), uRemain);
    if ((DM_OK != bf_chat__sb_append(pstOut, acPrefix, uPrefixLen)) ||
        (DM_OK != bf_chat__sb_append(pstOut, pcContent, uContentLen)) ||
        (DM_OK != bf_chat__sb_append(pstOut, "\n", 1u)))
    {
      dm_json_doc_free(pstDoc);
      iRc = DM_ALLOC;
      break;
    }
    dm_json_doc_free(pstDoc);
  }
  dm_free_tag(pastPrompts);
  return iRc;
}

int bf_chat__append_bot_assets_preamble(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                        dm_io char **ppcBuf, dm_io size_t *puLen,
                                        dm_io size_t *puCap)
{
  bf_chat_strbuf_st stSkills;
  bf_chat_strbuf_st stPrompts;
  int iRc = DM_OK;

  if ((NULL == ppcBuf) || (NULL == puLen) || (NULL == puCap) || (i64ProjID <= 0) || (i64BotID <= 0))
  {
    return DM_OK;
  }
  bf_chat__sb_init(&stSkills);
  bf_chat__sb_init(&stPrompts);

  iRc = assets_inject__build_skills_block(i64ProjID, i64BotID, &stSkills);
  if (DM_OK == iRc)
  {
    iRc = assets_inject__build_prompts_block(i64ProjID, i64BotID, &stPrompts);
  }
  if ((DM_OK == iRc) && (stSkills.uLen > 0u))
  {
    iRc = assets_inject__buf_append(ppcBuf, puLen, puCap, stSkills.pcBuf, stSkills.uLen);
  }
  if ((DM_OK == iRc) && (stPrompts.uLen > 0u))
  {
    if (*puLen > 0u)
    {
      iRc = assets_inject__buf_append(ppcBuf, puLen, puCap, "\n", 1u);
    }
    if (DM_OK == iRc)
    {
      iRc = assets_inject__buf_append(ppcBuf, puLen, puCap, stPrompts.pcBuf, stPrompts.uLen);
    }
  }
  bf_chat__sb_free(&stSkills);
  bf_chat__sb_free(&stPrompts);
  return iRc;
}

void bf_chat__prepend_bot_assets_preamble(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                          dm_io char **ppcMergedPrompt)
{
  char *pcPre = NULL;
  size_t uPreLen = 0u;
  size_t uPreCap = 0u;
  const char *pcOrig = NULL;
  size_t uOrigLen = 0u;
  char *pcCombined = NULL;

  if ((NULL == ppcMergedPrompt) || (i64ProjID <= 0) || (i64BotID <= 0))
  {
    return;
  }
  if ((DM_OK !=
       bf_chat__append_bot_assets_preamble(i64ProjID, i64BotID, &pcPre, &uPreLen, &uPreCap)) ||
      (NULL == pcPre) || (0u == uPreLen))
  {
    if (NULL != pcPre)
    {
      dm_free_tag(pcPre);
    }
    return;
  }
  pcOrig = (NULL != *ppcMergedPrompt) ? *ppcMergedPrompt : "";
  uOrigLen = strlen(pcOrig);
  pcCombined = (char *)dm_malloc_tag(uPreLen + 2u + uOrigLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL != pcCombined)
  {
    memcpy(pcCombined, pcPre, uPreLen);
    if (uOrigLen > 0u)
    {
      pcCombined[uPreLen] = '\n';
      pcCombined[uPreLen + 1u] = '\n';
      memcpy(pcCombined + uPreLen + 2u, pcOrig, uOrigLen);
      pcCombined[uPreLen + 2u + uOrigLen] = '\0';
    }
    else
    {
      pcCombined[uPreLen] = '\0';
    }
    if (NULL != *ppcMergedPrompt)
    {
      dm_free_tag(*ppcMergedPrompt);
    }
    *ppcMergedPrompt = pcCombined;
  }
  dm_free_tag(pcPre);
}
