/**
 ******************************************************************************
 * @file    bf_api_acp_mcp_profile.c
 * @brief   BF-578 按项目/岗位 MCP 白名单 Profile 派生、层 A 托管资产过滤与层 B 宿主隔离。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.mcp_prof"

#include "bf_api_acp_priv.h"
#include "biz/workspace/bf_biz_workspace.h"

#include <dm/fs_util.h>
#include <dm/json.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_ACP_MCP_PROF_CACHE_MAX 32u

typedef struct bf_acp_proj_prof_ent
{
  bool_t bUsed;
  int64 i64ProjID;
  char acProjUID[BF_WS_UID_CAP];
  char acProfile[24];
} bf_acp_proj_prof_ent_st;

typedef struct bf_acp_ui_pref_ctx
{
  uint32 u32MgrEpoch;
  int64 i64ProjID;
  char acProjUID[BF_WS_UID_CAP];
} bf_acp_ui_pref_ctx_st;

static bf_acp_proj_prof_ent_st g_astProjProfCache[BF_ACP_MCP_PROF_CACHE_MAX];

static bool_t bf_acp__prof_icontains(dm_in const char *pcHay, dm_in const char *pcNeedle)
{
  size_t uNLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcHay) || (NULL == pcNeedle) || ('\0' == pcNeedle[0]))
  {
    return DM_FALSE;
  }
  uNLen = strlen(pcNeedle);
  for (; '\0' != *pcHay; pcHay++)
  {
    for (uI = 0u; uI < uNLen; uI++)
    {
      if ('\0' == pcHay[uI])
      {
        return DM_FALSE;
      }
      if (tolower((unsigned char)pcHay[uI]) != tolower((unsigned char)pcNeedle[uI]))
      {
        break;
      }
    }
    if (uI == uNLen)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_acp__prof_normalize(dm_in const char *pcRaw, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcS = pcRaw;
  const char *pcE = NULL;
  char acLow[16];
  size_t uLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcRaw) || ('\0' == pcRaw[0]) || (NULL == pcOut) || (uCap < 8u))
  {
    return DM_FALSE;
  }
  while (('\0' != *pcS) && ((' ' == *pcS) || ('\t' == *pcS) || ('\r' == *pcS) || ('\n' == *pcS)))
  {
    pcS++;
  }
  pcE = pcS + strlen(pcS);
  while ((pcE > pcS) &&
         ((' ' == pcE[-1]) || ('\t' == pcE[-1]) || ('\r' == pcE[-1]) || ('\n' == pcE[-1])))
  {
    pcE--;
  }
  uLen = (size_t)(pcE - pcS);
  if ((0u == uLen) || (uLen >= sizeof(acLow)))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    acLow[uI] = (char)tolower((unsigned char)pcS[uI]);
  }
  acLow[uLen] = '\0';
  if (0 == strcmp(acLow, "code"))
  {
    bf_acp__copy_str(pcOut, uCap, "code");
    return DM_TRUE;
  }
  if ((0 == strcmp(acLow, "qa")) || (0 == strcmp(acLow, "test")) || (0 == strcmp(acLow, "ui-test")))
  {
    bf_acp__copy_str(pcOut, uCap, "qa");
    return DM_TRUE;
  }
  if (0 == strcmp(acLow, "creative"))
  {
    bf_acp__copy_str(pcOut, uCap, "creative");
    return DM_TRUE;
  }
  if (0 == strcmp(acLow, "minimal"))
  {
    bf_acp__copy_str(pcOut, uCap, "minimal");
    return DM_TRUE;
  }
  if (0 == strcmp(acLow, "all"))
  {
    bf_acp__copy_str(pcOut, uCap, "all");
    return DM_TRUE;
  }
  return DM_FALSE;
}

void bf_acp__mcp_profile_cache_set(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                                   dm_in const char *pcProfile)
{
  char acNorm[24];
  uint32 u32I = 0u;
  int32 i32Slot = -1;

  if ((i64ProjID <= 0) || (DM_FALSE == bf_acp__prof_normalize(pcProfile, acNorm, sizeof(acNorm))))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_MCP_PROF_CACHE_MAX; u32I++)
  {
    if (DM_TRUE == g_astProjProfCache[u32I].bUsed)
    {
      if (g_astProjProfCache[u32I].i64ProjID == i64ProjID)
      {
        i32Slot = (int32)u32I;
        break;
      }
    }
    else if (i32Slot < 0)
    {
      i32Slot = (int32)u32I;
    }
  }
  if (i32Slot < 0)
  {
    i32Slot = 0;
  }
  g_astProjProfCache[i32Slot].bUsed = DM_TRUE;
  g_astProjProfCache[i32Slot].i64ProjID = i64ProjID;
  bf_acp__copy_str(g_astProjProfCache[i32Slot].acProjUID,
                   sizeof(g_astProjProfCache[i32Slot].acProjUID),
                   (NULL != pcProjUID) ? pcProjUID : "");
  bf_acp__copy_str(g_astProjProfCache[i32Slot].acProfile,
                   sizeof(g_astProjProfCache[i32Slot].acProfile), acNorm);
}

static bool_t bf_acp__mcp_profile_cache_get(dm_in int64 i64ProjID, dm_out char *pcOut,
                                            dm_in size_t uCap)
{
  uint32 u32I = 0u;
  if (i64ProjID <= 0)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_MCP_PROF_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_astProjProfCache[u32I].bUsed) &&
        (g_astProjProfCache[u32I].i64ProjID == i64ProjID) &&
        ('\0' != g_astProjProfCache[u32I].acProfile[0]))
    {
      bf_acp__copy_str(pcOut, uCap, g_astProjProfCache[u32I].acProfile);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf_acp__on_proj_ui_pref_got(dm_in int iRc, dm_in const bf_ws_ui_pref_st *pstPref,
                                        dm_io void *pvUser)
{
  bf_acp_ui_pref_ctx_st *pstC = (bf_acp_ui_pref_ctx_st *)pvUser;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK == iRc) && (NULL != pstPref) && (DM_TRUE == g_stAcpMgr.bInited) &&
      (pstC->u32MgrEpoch == g_stAcpMgr.u32MgrEpoch) && ('\0' != pstPref->acHomeModulesJson[0]))
  {
    dm_json_doc_t *pstDoc =
        dm_json_read(pstPref->acHomeModulesJson, strlen(pstPref->acHomeModulesJson), 65536u, NULL);
    if (NULL != pstDoc)
    {
      const char *pcProf = dm_json_str(dm_json_doc_root(pstDoc), "/mcp_profile", NULL);
      if ((NULL != pcProf) && ('\0' != pcProf[0]))
      {
        bf_acp__mcp_profile_cache_set(pstC->i64ProjID, pstC->acProjUID, pcProf);
      }
      dm_json_doc_free(pstDoc);
    }
  }
  dm_free_tag(pstC);
}

void bf_acp__mcp_profile_prefetch_proj(dm_in int64 i64ProjID, dm_in const char *pcProjUID)
{
  bf_acp_ui_pref_ctx_st *pstC = NULL;

  if ((i64ProjID <= 0) || (NULL == pcProjUID) || ('\0' == pcProjUID[0]))
  {
    return;
  }
  pstC = (bf_acp_ui_pref_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    return;
  }
  pstC->u32MgrEpoch = g_stAcpMgr.u32MgrEpoch;
  pstC->i64ProjID = i64ProjID;
  bf_acp__copy_str(pstC->acProjUID, sizeof(pstC->acProjUID), pcProjUID);
  if (DM_OK != bf_ws_ui_pref_get(pcProjUID, bf_acp__on_proj_ui_pref_got, pstC))
  {
    dm_free_tag(pstC);
  }
}

void bf_acp__mcp_profile_reset_cache(void)
{
  memset(g_astProjProfCache, 0, sizeof(g_astProjProfCache));
}

void bf_acp__mcp_profile_resolve(dm_in int64 i64ProjID, dm_in const char *pcRolePrompt,
                                 dm_in const char *pcExplicitOpt, dm_out char *pcOut,
                                 dm_in size_t uCap)
{
  const char *pcTag = NULL;

  if ((NULL == pcOut) || (uCap < 8u))
  {
    return;
  }
  /* Level 1: 显式入参最高优先 */
  if ((NULL != pcExplicitOpt) && (DM_TRUE == bf_acp__prof_normalize(pcExplicitOpt, pcOut, uCap)))
  {
    return;
  }
  /* Level 2: 岗位显式标注 <mcp_profile:xxx>（支持首尾空白裁剪与大小写归一） */
  if (NULL != pcRolePrompt)
  {
    pcTag = strstr(pcRolePrompt, "<mcp_profile:");
    if (NULL != pcTag)
    {
      const char *pcVal = pcTag + 13u;
      const char *pcEnd = strchr(pcVal, '>');
      if ((NULL != pcEnd) && ((size_t)(pcEnd - pcVal) < 32u))
      {
        char acBuf[32];
        size_t uLen = (size_t)(pcEnd - pcVal);
        memcpy(acBuf, pcVal, uLen);
        acBuf[uLen] = '\0';
        if (DM_TRUE == bf_acp__prof_normalize(acBuf, pcOut, uCap))
        {
          return;
        }
      }
    }
  }
  /* Level 3: 项目级 ui_pref 缓存 */
  if (DM_TRUE == bf_acp__mcp_profile_cache_get(i64ProjID, pcOut, uCap))
  {
    return;
  }
  /* Level 4: 确定性默认兜底 "code"（BF-601: 彻底废除自由文本关键词猜测） */
  bf_acp__copy_str(pcOut, uCap, "code");
}

static bool_t bf_acp__mcp_is_heavy_creative(dm_in const char *pcName)
{
  static const char *const s_apcHeavy[] = {"after-effects", "davinci-resolve", "blender",
                                           "premiere",      "photoshop",       "cinema4d",
                                           "maya",          "unreal"};
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcHeavy); u32I++)
  {
    if (DM_TRUE == bf_acp__prof_icontains(pcName, s_apcHeavy[u32I]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_acp__mcp_is_qa_ui_allowed(dm_in const char *pcName)
{
  static const char *const s_apcQaUi[] = {"cua-driver", "chrome-devtools", "playwright-ext",
                                          "playwright", "ego-browser"};
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcQaUi); u32I++)
  {
    if (DM_TRUE == bf_acp__prof_icontains(pcName, s_apcQaUi[u32I]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_acp__mcp_profile_blocks_name(dm_in const char *pcProfile, dm_in const char *pcName)
{
  if ((NULL == pcName) || ('\0' == pcName[0]) ||
      (DM_TRUE == bf_acp__prof_icontains(pcName, "botflow")))
  {
    return DM_FALSE;
  }
  if ((NULL == pcProfile) || (0 == strcmp(pcProfile, "all")) ||
      (0 == strcmp(pcProfile, "creative")))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf_acp__prof_icontains(pcName, "dao"))
  {
    return DM_FALSE;
  }
  /* BF-639 P0-11A: strict whitelist for code & minimal; qa allows UI/browser MCPs only */
  if (0 == strcmp(pcProfile, "qa"))
  {
    if (DM_TRUE == bf_acp__mcp_is_heavy_creative(pcName))
    {
      return DM_TRUE;
    }
    return (DM_TRUE == bf_acp__mcp_is_qa_ui_allowed(pcName)) ? DM_FALSE : DM_TRUE;
  }
  if ((0 == strcmp(pcProfile, "minimal")) || (0 == strcmp(pcProfile, "code")))
  {
    return DM_TRUE;
  }
  return bf_acp__mcp_is_heavy_creative(pcName);
}

bool_t bf_acp__mcp_profile_allows_asset(dm_in const bf_acp_slot_st *pstSlot,
                                        dm_in const bf_acct_asset_item_st *pstAsset,
                                        dm_in const char *pcMcpName)
{
  const char *pcProf =
      ((NULL != pstSlot) && ('\0' != pstSlot->acMcpProfile[0])) ? pstSlot->acMcpProfile : "code";

  if ((NULL == pstSlot) || (NULL == pstAsset) || (NULL == pcMcpName))
  {
    return DM_TRUE;
  }
  if (pstAsset->u32AssignCount > 0u)
  {
    return DM_TRUE;
  }
  if (DM_TRUE == bf_acp__mcp_profile_blocks_name(pcProf, pcMcpName))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf_acp__codex_parse_server_header(dm_in const char *pcLine, dm_in const char *pcNl,
                                                dm_out char *pcNameOut, dm_in size_t uNameCap)
{
  const char *pcP = pcLine;
  const char *pcN = NULL;
  size_t uNLen = 0u;

  while ((pcP != pcNl) && ((' ' == *pcP) || ('\t' == *pcP)))
  {
    pcP++;
  }
  if (0 != strncmp(pcP, "[mcp_servers.", 13u))
  {
    return DM_FALSE;
  }
  pcN = pcP + 13u;
  if (('"' == *pcN) || ('\'' == *pcN))
  {
    pcN++;
  }
  while (('\0' != *pcN) && (']' != *pcN) && ('.' != *pcN) && ('"' != *pcN) && ('\'' != *pcN) &&
         ('\r' != *pcN) && ('\n' != *pcN) && (uNLen < (uNameCap - 1u)))
  {
    pcNameOut[uNLen++] = *pcN++;
  }
  pcNameOut[uNLen] = '\0';
  return (uNLen > 0u) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_acp__codex_name_seen(dm_in const char aacSeen[BF_ACP_CMD_ARGS_MAX][96],
                                      dm_in uint32 u32SeenCnt, dm_in const char *pcName)
{
  uint32 u32K = 0u;
  for (u32K = 0u; u32K < u32SeenCnt; u32K++)
  {
    if (0 == strcmp(aacSeen[u32K], pcName))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_acp__codex_toml_read(dm_out char **ppcTomlOut, dm_out size_t *puLenOut)
{
  const char *pcBase = getenv("CODEX_HOME");
  char acTomlPath[640];
  int iTomlN = -1;

  *ppcTomlOut = NULL;
  *puLenOut = 0u;
  if ((NULL != pcBase) && ('\0' != pcBase[0]))
  {
    iTomlN = snprintf(acTomlPath, sizeof(acTomlPath), "%s/config.toml", pcBase);
  }
  else
  {
    const char *pcHome = getenv("HOME");
    if ((NULL == pcHome) || ('\0' == pcHome[0]))
    {
      pcHome = getenv("USERPROFILE");
    }
    if ((NULL == pcHome) || ('\0' == pcHome[0]))
    {
      return DM_FALSE;
    }
    iTomlN = snprintf(acTomlPath, sizeof(acTomlPath), "%s/.codex/config.toml", pcHome);
  }
  if ((iTomlN < 0) || ((size_t)iTomlN >= sizeof(acTomlPath)))
  {
    return DM_FALSE;
  }
  if ((DM_OK != dm_fs_read_file(acTomlPath, 512u * 1024u, ppcTomlOut, puLenOut)) ||
      (NULL == *ppcTomlOut))
  {
    *ppcTomlOut = NULL;
    *puLenOut = 0u;
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf_acp__codex_json_has_top_key(dm_in const char *pcInner, dm_in size_t uInnerLen,
                                             dm_in const char *pcName)
{
  size_t uNameLen = (NULL != pcName) ? strlen(pcName) : 0u;
  size_t uI = 0u;
  int32 i32Depth = 0;
  bool_t bInStr = DM_FALSE;
  bool_t bEsc = DM_FALSE;

  if ((NULL == pcInner) || (0u == uInnerLen) || (0u == uNameLen))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uInnerLen; uI++)
  {
    char cCh = pcInner[uI];
    if (DM_TRUE == bInStr)
    {
      if (DM_TRUE == bEsc)
      {
        bEsc = DM_FALSE;
      }
      else if ('\\' == cCh)
      {
        bEsc = DM_TRUE;
      }
      else if ('"' == cCh)
      {
        bInStr = DM_FALSE;
      }
      continue;
    }
    if ((0 == i32Depth) && ('"' == cCh) && ((uI + uNameLen + 2u) < uInnerLen) &&
        (0 == memcmp(pcInner + uI + 1u, pcName, uNameLen)) &&
        ('"' == pcInner[uI + 1u + uNameLen]) && (':' == pcInner[uI + 2u + uNameLen]))
    {
      return DM_TRUE;
    }
    if ('"' == cCh)
    {
      bInStr = DM_TRUE;
    }
    else if (('{' == cCh) || ('[' == cCh))
    {
      i32Depth++;
    }
    else if ((('}' == cCh) || (']' == cCh)) && (i32Depth > 0))
    {
      i32Depth--;
    }
  }
  return DM_FALSE;
}

static uint32 bf_acp__append_codex_toml_disable_args(dm_in const char *pcProfile,
                                                     dm_io char aacArgs[BF_ACP_CMD_ARGS_MAX][256],
                                                     dm_in uint32 u32CurCnt)
{
  char aacSeen[BF_ACP_CMD_ARGS_MAX][96];
  uint32 u32SeenCnt = 0u;
  char *pcToml = NULL;
  size_t uTomlLen = 0u;
  const char *pcLine = NULL;

  if (DM_FALSE == bf_acp__codex_toml_read(&pcToml, &uTomlLen))
  {
    return u32CurCnt;
  }
  pcLine = pcToml;
  while ((NULL != pcLine) && ('\0' != *pcLine) && ((u32CurCnt + 2u) <= BF_ACP_CMD_ARGS_MAX))
  {
    const char *pcNl = strchr(pcLine, '\n');
    char acName[96];
    if ((DM_TRUE == bf_acp__codex_parse_server_header(pcLine, pcNl, acName, sizeof(acName))) &&
        (DM_FALSE == bf_acp__codex_name_seen(aacSeen, u32SeenCnt, acName)) &&
        (DM_TRUE == bf_acp__mcp_profile_blocks_name(pcProfile, acName)))
    {
      if (u32SeenCnt < BF_ACP_CMD_ARGS_MAX)
      {
        bf_acp__copy_str(aacSeen[u32SeenCnt++], sizeof(aacSeen[0]), acName);
      }
      bf_acp__copy_str(aacArgs[u32CurCnt++], 256u, "-c");
      (void)snprintf(aacArgs[u32CurCnt++], 256u, "mcp_servers.%s.enabled=false", acName);
    }
    pcLine = (NULL != pcNl) ? (pcNl + 1) : NULL;
  }
  dm_free(pcToml);
  return u32CurCnt;
}

int bf_acp__mcp_profile_append_codex_thread_disables(dm_io char **ppcBuf, dm_io size_t *puLen,
                                                     dm_io size_t *puCap,
                                                     dm_in const bf_acp_slot_st *pstSlot,
                                                     dm_io uint32 *pu32Emitted)
{
  const char *pcProf =
      ((NULL != pstSlot) && ('\0' != pstSlot->acMcpProfile[0])) ? pstSlot->acMcpProfile : "code";
  char aacSeen[BF_ACP_CMD_ARGS_MAX][96];
  uint32 u32SeenCnt = 0u;
  char *pcToml = NULL;
  size_t uTomlLen = 0u;
  const char *pcLine = NULL;
  int iRc = DM_OK;

  if ((NULL == ppcBuf) || (NULL == puLen) || (NULL == puCap) || (NULL == pstSlot) ||
      (NULL == pu32Emitted))
  {
    return DM_OK;
  }
  if ((0 == strcmp(pcProf, "all")) || (0 == strcmp(pcProf, "creative")))
  {
    return DM_OK;
  }
  if (DM_FALSE == bf_acp__codex_toml_read(&pcToml, &uTomlLen))
  {
    return DM_OK;
  }
  pcLine = pcToml;
  while ((DM_OK == iRc) && (NULL != pcLine) && ('\0' != *pcLine))
  {
    const char *pcNl = strchr(pcLine, '\n');
    char acName[96];
    if ((DM_TRUE == bf_acp__codex_parse_server_header(pcLine, pcNl, acName, sizeof(acName))) &&
        (DM_FALSE == bf_acp__codex_name_seen(aacSeen, u32SeenCnt, acName)) &&
        (DM_TRUE == bf_acp__mcp_profile_blocks_name(pcProf, acName)) &&
        (DM_FALSE == bf_acp__codex_json_has_top_key(*ppcBuf, *puLen, acName)))
    {
      if (u32SeenCnt < BF_ACP_CMD_ARGS_MAX)
      {
        bf_acp__copy_str(aacSeen[u32SeenCnt++], sizeof(aacSeen[0]), acName);
      }
      if (*pu32Emitted > 0u)
      {
        iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ",");
      }
      if (DM_OK == iRc)
      {
        iRc = bf_acp__sb_append_json_str(ppcBuf, puLen, puCap, acName);
      }
      if (DM_OK == iRc)
      {
        iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, ":{\"enabled\":false}");
      }
      if (DM_OK == iRc)
      {
        (*pu32Emitted)++;
      }
    }
    pcLine = (NULL != pcNl) ? (pcNl + 1) : NULL;
  }
  dm_free(pcToml);
  return iRc;
}

uint32 bf_acp__mcp_profile_append_launch_args(dm_in const char *pcVendor,
                                              dm_in const char *pcProfile,
                                              dm_in const char *pcDataDirOpt,
                                              dm_io char aacArgs[BF_ACP_CMD_ARGS_MAX][256],
                                              dm_in uint32 u32CurCnt)
{
  const char *pcDataDir =
      ((NULL != pcDataDirOpt) && ('\0' != pcDataDirOpt[0])) ? pcDataDirOpt : g_stAcpMgr.acDataDir;

  if ((NULL == pcVendor) || (NULL == pcProfile) || (0 == strcmp(pcProfile, "all")) ||
      (0 == strcmp(pcProfile, "creative")))
  {
    return u32CurCnt;
  }
  if ((NULL == pcDataDir) || ('\0' == pcDataDir[0]))
  {
    pcDataDir = getenv("BOTFLOW_DATA_DIR");
  }
  if ((NULL == pcDataDir) || ('\0' == pcDataDir[0]))
  {
    return u32CurCnt;
  }
  if ((0 == strcmp(pcVendor, "claude")) && ((u32CurCnt + 3u) <= BF_ACP_CMD_ARGS_MAX))
  {
    char acDir[576];
    char acCfg[640];
    static const char s_acEmpty[] = "{\"mcpServers\":{}}\n";
    int iDirN = snprintf(acDir, sizeof(acDir), "%s/mcp_profiles", pcDataDir);
    int iCfgN = -1;
    if ((iDirN < 0) || ((size_t)iDirN >= sizeof(acDir)))
    {
      return u32CurCnt;
    }
    iCfgN = snprintf(acCfg, sizeof(acCfg), "%s/claude_%s.json", acDir, pcProfile);
    if ((iCfgN < 0) || ((size_t)iCfgN >= sizeof(acCfg)))
    {
      return u32CurCnt;
    }
    if ((DM_OK == dm_fs_mkdir_p(acDir, 0700)) &&
        (DM_OK == dm_fs_write_atomic(acCfg, s_acEmpty, sizeof(s_acEmpty) - 1u, 0600)))
    {
      bf_acp__copy_str(aacArgs[u32CurCnt++], 256u, "--strict-mcp-config");
      bf_acp__copy_str(aacArgs[u32CurCnt++], 256u, "--mcp-config");
      bf_acp__copy_str(aacArgs[u32CurCnt++], 256u, acCfg);
    }
    return u32CurCnt;
  }
  /* BF-642: agy 直用宿主 ~/.gemini 底座，不再注入 --gemini-dir 隔离目录 */
  if (0 == strcmp(pcVendor, "codex"))
  {
    return bf_acp__append_codex_toml_disable_args(pcProfile, aacArgs, u32CurCnt);
  }
  return u32CurCnt;
}
