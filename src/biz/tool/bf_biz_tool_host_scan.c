/**
 ******************************************************************************
 * @file    bf_biz_tool_host_scan.c
 * @brief   B4 主设备真实 MCP/Skill 只读扫描（dm_queue_work 非阻塞 + 强制脱敏 + 去重）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.host_scan"

#include "bf_biz_tool_host_scan.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_HSCAN_MEM_TAG DM_MEM_TAG_SCENARIO
#define BF_HSCAN_MAX_FILE (256u * 1024u)
#define BF_HSCAN_MAX_ITEMS 128u
#define BF_HSCAN_MAX_REDACT 16u

typedef struct bf__hscan_mcp
{
  char acName[96], acSrc[32], acTr[16], acCmd[256], acUrl[256], acArgs[384];
  char aacRed[BF_HSCAN_MAX_REDACT][64];
  uint32 u32RedCnt;
} bf__hscan_mcp_st;

typedef struct bf__hscan_skill
{
  char acName[96], acSrc[32], acDesc[256], acPath[384];
} bf__hscan_skill_st;

typedef struct bf__hscan_st
{
  bf__hscan_mcp_st *pastMcp;
  bf__hscan_skill_st *pastSk;
  uint32 u32Mcp, u32Sk, u32Src;
  char aacSrc[12][32];
} bf__hscan_st;

typedef struct bf__hscan_work
{
  dm_work_st stWork;
  char acHome[512], acKind[16];
  bf_jbuf_st stOut;
  int iRc;
  bf_tool_host_scan_build_cb pfBuild;
  bf_tool_host_scan_done_cb pfDone;
  void *pvUser;
} bf__hscan_work_st;

static bf_dfx_rl_bucket_st s_stHostScanRl;

static void bf__hs_kv(dm_io bf_jbuf_st *pstB, dm_in bool_t bComma, dm_in const char *pcK,
                      dm_in const char *pcV, dm_in bool_t bRaw)
{
  if (DM_TRUE == bComma)
    (void)bf_jbuf_append_c(pstB, ',');
  (void)bf_jbuf_append_json_str(pstB, pcK);
  (void)bf_jbuf_append_c(pstB, ':');
  if (DM_TRUE == bRaw)
    (void)bf_jbuf_append_s(pstB, (NULL != pcV) ? pcV : "null");
  else
    (void)bf_jbuf_append_json_str(pstB, (NULL != pcV) ? pcV : "");
}

static bool_t bf__hs_ieq(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t uI = 0u, uL = strlen(pcA);
  if (uL != strlen(pcB))
    return DM_FALSE;
  for (uI = 0u; uI < uL; uI++)
    if (bf_ascii_lower(pcA[uI]) != bf_ascii_lower(pcB[uI]))
      return DM_FALSE;
  return DM_TRUE;
}

static bool_t bf__hs_secret(dm_in const char *pcK, dm_in const char *pcV)
{
  static const char *const s_apcK[] = {"key",  "token",  "secret",  "pass", "auth", "cookie",
                                       "cred", "bearer", "private", "pat",  "jwt"};
  static const char *const s_apcV[] = {"Bearer ", "sk-", "ghp_", "xox", "AIza", "AKIA"};
  uint32 uI = 0u;
  for (uI = 0u; uI < 11u; uI++)
    if ((NULL != pcK) && bf_contains_ci(pcK, s_apcK[uI]))
      return DM_TRUE;
  for (uI = 0u; (NULL != pcV) && (uI < 6u); uI++)
    if (NULL != strstr(pcV, s_apcV[uI]))
      return DM_TRUE;
  return DM_FALSE;
}

static void bf__hs_add_src(dm_io bf__hscan_st *pstS, dm_in const char *pcSrc)
{
  uint32 uI = 0u;
  for (uI = 0u; uI < pstS->u32Src; uI++)
    if (0 == strcmp(pstS->aacSrc[uI], pcSrc))
      return;
  if (pstS->u32Src < 12u)
    bf_str_copy(pstS->aacSrc[pstS->u32Src++], sizeof(pstS->aacSrc[0]), pcSrc);
}

static void bf__hs_add_red(dm_io bf__hscan_mcp_st *pstM, dm_in const char *pcK)
{
  uint32 uI = 0u;
  if ((NULL == pcK) || ('\0' == pcK[0]) || (pstM->u32RedCnt >= BF_HSCAN_MAX_REDACT))
    return;
  for (uI = 0u; uI < pstM->u32RedCnt; uI++)
    if (0 == strcmp(pstM->aacRed[uI], pcK))
      return;
  bf_str_copy(pstM->aacRed[pstM->u32RedCnt++], sizeof(pstM->aacRed[0]), pcK);
}

static size_t bf__hs_ws(dm_in const char *pcS, dm_in size_t uP, dm_in size_t uL)
{
  while ((uP < uL) &&
         ((' ' == pcS[uP]) || ('\t' == pcS[uP]) || ('\r' == pcS[uP]) || ('\n' == pcS[uP])))
    uP++;
  return uP;
}

static bool_t bf__hs_str(dm_in const char *pcS, dm_in size_t uL, dm_in size_t uP,
                         dm_out size_t *puEnd)
{
  if ((uP >= uL) || ('"' != pcS[uP]))
    return DM_FALSE;
  for (uP++; uP < uL; uP++)
    if ('\\' == pcS[uP])
      uP++;
    else if ('"' == pcS[uP])
      return (*puEnd = uP + 1u), DM_TRUE;
  return DM_FALSE;
}

static bool_t bf__hs_val(dm_in const char *pcS, dm_in size_t uL, dm_in size_t uP,
                         dm_out size_t *puEnd)
{
  int iD = 0;
  uP = bf__hs_ws(pcS, uP, uL);
  if (uP >= uL)
    return DM_FALSE;
  if ('"' == pcS[uP])
    return bf__hs_str(pcS, uL, uP, puEnd);
  if (('{' != pcS[uP]) && ('[' != pcS[uP]))
  {
    while ((uP < uL) && (',' != pcS[uP]) && ('}' != pcS[uP]) && (']' != pcS[uP]))
      uP++;
    return (*puEnd = uP), DM_TRUE;
  }
  while (uP < uL)
  {
    if ('"' == pcS[uP])
    {
      if (!bf__hs_str(pcS, uL, uP, &uP))
        return DM_FALSE;
      continue;
    }
    if (('{' == pcS[uP]) || ('[' == pcS[uP]))
      iD++;
    else if ((('}' == pcS[uP]) || (']' == pcS[uP])) && (0 == --iD))
      return (*puEnd = uP + 1u), DM_TRUE;
    uP++;
  }
  return DM_FALSE;
}

static bool_t bf__hs_extract_top_key(dm_in const char *pcJson, dm_in size_t uLen,
                                     dm_in const char *pcKey, dm_out const char **ppcVal,
                                     dm_out size_t *puValLen)
{
  size_t uP = 0u, uKeyLen = 0u;
  *ppcVal = NULL;
  *puValLen = 0u;
  if ((NULL == pcJson) || (NULL == pcKey))
    return DM_FALSE;
  uKeyLen = strlen(pcKey);
  uP = bf__hs_ws(pcJson, 0u, uLen);
  if ((uP >= uLen) || ('{' != pcJson[uP]))
    return DM_FALSE;
  for (uP++; uP < uLen;)
  {
    size_t uKE = 0u, uVS = 0u, uVE = 0u;
    uP = bf__hs_ws(pcJson, uP, uLen);
    if ((uP >= uLen) || ('}' == pcJson[uP]))
      break;
    if (',' == pcJson[uP])
    {
      uP++;
      continue;
    }
    if (!bf__hs_str(pcJson, uLen, uP, &uKE))
      break;
    uVS = bf__hs_ws(pcJson, uKE, uLen);
    if ((uVS >= uLen) || (':' != pcJson[uVS]))
      break;
    uVS = bf__hs_ws(pcJson, uVS + 1u, uLen);
    if (!bf__hs_val(pcJson, uLen, uVS, &uVE))
      break;
    if (((uKE - uP - 2u) == uKeyLen) && (0 == memcmp(pcJson + uP + 1u, pcKey, uKeyLen)))
    {
      *ppcVal = pcJson + uVS;
      *puValLen = uVE - uVS;
      return DM_TRUE;
    }
    uP = uVE;
  }
  return DM_FALSE;
}

static void bf__hs_walk_obj(dm_in const char *pcO, dm_in size_t uL, dm_in const char *pcSrc,
                            dm_io bf__hscan_st *pstS, dm_io bf__hscan_mcp_st *pstRed);

static void bf__hs_parse_mcp(dm_in const char *pcName, dm_in const char *pcSrc,
                             dm_in const char *pcObj, dm_in size_t uOL, dm_io bf__hscan_st *pstS)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  bf__hscan_mcp_st *pstM = NULL;
  const char *pcSub = NULL;
  size_t uSL = 0u;
  bf_jbuf_st stA;
  uint32 uI = 0u;
  int iErr = DM_OK;
  for (uI = 0u; uI < pstS->u32Mcp; uI++)
    if (bf__hs_ieq(pstS->pastMcp[uI].acName, pcName))
      return;
  if ((pstS->u32Mcp >= BF_HSCAN_MAX_ITEMS) ||
      (NULL == (pstDoc = dm_json_read(pcObj, uOL, 65536u, &iErr))))
    return;
  pstR = dm_json_doc_root(pstDoc);
  pstM = &pstS->pastMcp[pstS->u32Mcp++];
  memset(pstM, 0, sizeof(*pstM));
  bf_str_copy(pstM->acName, sizeof(pstM->acName), pcName);
  bf_str_copy(pstM->acSrc, sizeof(pstM->acSrc), pcSrc);
  bf_str_copy(pstM->acCmd, sizeof(pstM->acCmd), dm_json_str(pstR, "/command", ""));
  bf_str_copy(pstM->acUrl, sizeof(pstM->acUrl),
              dm_json_str(pstR, "/url", dm_json_str(pstR, "/serverUrl", "")));
  bf_str_copy(pstM->acTr, sizeof(pstM->acTr), ('\0' != pstM->acUrl[0]) ? "http" : "stdio");
  (void)bf_jbuf_init(&stA, 128u, BF_HSCAN_MEM_TAG);
  (void)bf_jbuf_append_c(&stA, '[');
  for (uI = 0u; uI < 12u; uI++)
  {
    char acPtr[24];
    const char *pcA = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/args/%u", (unsigned)uI);
    if (NULL == (pcA = dm_json_str(pstR, acPtr, NULL)))
      break;
    if (uI > 0u)
      (void)bf_jbuf_append_c(&stA, ',');
    (void)bf_jbuf_append_json_str(&stA, bf__hs_secret("", pcA) ? "[REDACTED]" : pcA);
  }
  (void)bf_jbuf_append_c(&stA, ']');
  bf_str_copy(pstM->acArgs, sizeof(pstM->acArgs), (NULL != stA.pcBuf) ? stA.pcBuf : "[]");
  bf_jbuf_fini(&stA);
  dm_json_doc_free(pstDoc);
  if (DM_TRUE == bf__hs_extract_top_key(pcObj, uOL, "env", &pcSub, &uSL))
    bf__hs_walk_obj(pcSub, uSL, pcSrc, pstS, pstM);
  if (DM_TRUE == bf__hs_extract_top_key(pcObj, uOL, "headers", &pcSub, &uSL))
    bf__hs_walk_obj(pcSub, uSL, pcSrc, pstS, pstM);
}

static void bf__hs_walk_obj(dm_in const char *pcO, dm_in size_t uL, dm_in const char *pcSrc,
                            dm_io bf__hscan_st *pstS, dm_io bf__hscan_mcp_st *pstRed)
{
  size_t uP = bf__hs_ws(pcO, 0u, uL);
  if ((uP >= uL) || ('{' != pcO[uP]))
    return;
  for (uP++; uP < uL;)
  {
    size_t uKE = 0u, uVS = 0u, uVE = 0u, uKL = 0u;
    char acK[96];
    uP = bf__hs_ws(pcO, uP, uL);
    if ((uP >= uL) || ('}' == pcO[uP]))
      break;
    if (',' == pcO[uP])
    {
      uP++;
      continue;
    }
    if (!bf__hs_str(pcO, uL, uP, &uKE))
      break;
    uKL = ((uKE - uP - 2u) < 95u) ? (uKE - uP - 2u) : 95u;
    memcpy(acK, pcO + uP + 1u, uKL);
    acK[uKL] = '\0';
    uP = bf__hs_ws(pcO, uKE, uL);
    if ((uP >= uL) || (':' != pcO[uP]))
      break;
    uVS = bf__hs_ws(pcO, uP + 1u, uL);
    if (!bf__hs_val(pcO, uL, uVS, &uVE))
      break;
    if (NULL != pstRed)
    {
      char acV[128];
      size_t uVL = ((uVE - uVS) < 127u) ? (uVE - uVS) : 127u;
      memcpy(acV, pcO + uVS, uVL);
      acV[uVL] = '\0';
      if (bf__hs_secret(acK, acV))
        bf__hs_add_red(pstRed, acK);
    }
    else
      bf__hs_parse_mcp(acK, pcSrc, pcO + uVS, uVE - uVS, pstS);
    uP = uVE;
  }
}

static void bf__hs_json_file(dm_in const char *pcPath, dm_in const char *pcSrc,
                             dm_io bf__hscan_st *pstS)
{
  char *pcRaw = NULL;
  const char *pcSub = NULL;
  size_t uL = 0u, uSL = 0u;
  if ((DM_OK != dm_fs_read_file(pcPath, BF_HSCAN_MAX_FILE, &pcRaw, &uL)) || (NULL == pcRaw))
    return;
  if (DM_TRUE == bf__hs_extract_top_key(pcRaw, uL, "mcpServers", &pcSub, &uSL))
  {
    bf__hs_add_src(pstS, pcSrc);
    bf__hs_walk_obj(pcSub, uSL, pcSrc, pstS, NULL);
  }
  dm_crypto_zero(pcRaw, uL);
  dm_free(pcRaw);
}

static bf__hscan_mcp_st *bf__hs_toml_sec(dm_in const char *pcP, dm_io bf__hscan_st *pstS,
                                         dm_out bool_t *pbSec)
{
  char acN[96];
  const char *pcN = NULL;
  size_t uNL = 0u;
  uint32 uI = 0u;
  *pbSec = DM_FALSE;
  if (0 != strncmp(pcP, "[mcp_servers.", 13u))
    return NULL;
  pcN = pcP + 13u;
  if (('"' == *pcN) || ('\'' == *pcN))
    pcN++;
  while (('\0' != *pcN) && (']' != *pcN) && ('.' != *pcN) && ('"' != *pcN) && ('\'' != *pcN) &&
         (uNL < 95u))
    acN[uNL++] = *pcN++;
  acN[uNL] = '\0';
  if (0u == uNL)
    return NULL;
  if ((NULL != strstr(pcP, ".env]")) || (NULL != strstr(pcP, ".http_headers]")))
  {
    *pbSec = DM_TRUE;
    for (uI = 0u; uI < pstS->u32Mcp; uI++)
      if (0 == strcmp(pstS->pastMcp[uI].acName, acN))
        return &pstS->pastMcp[uI];
    return NULL;
  }
  for (uI = 0u; uI < pstS->u32Mcp; uI++)
    if (bf__hs_ieq(pstS->pastMcp[uI].acName, acN))
      return NULL;
  if (pstS->u32Mcp >= BF_HSCAN_MAX_ITEMS)
    return NULL;
  {
    bf__hscan_mcp_st *pstM = &pstS->pastMcp[pstS->u32Mcp++];
    memset(pstM, 0, sizeof(*pstM));
    bf_str_copy(pstM->acName, sizeof(pstM->acName), acN);
    bf_str_copy(pstM->acSrc, sizeof(pstM->acSrc), "codex");
    bf_str_copy(pstM->acTr, sizeof(pstM->acTr), "stdio");
    bf_str_copy(pstM->acArgs, sizeof(pstM->acArgs), "[]");
    return pstM;
  }
}

static void bf__hs_toml_q(dm_in const char *pcV, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pc1 = strchr(pcV, '"'), *pc2 = (NULL != pc1) ? strchr(pc1 + 1, '"') : NULL;
  if ((NULL != pc1) && (NULL != pc2))
  {
    size_t uL = ((size_t)(pc2 - (pc1 + 1)) < (uCap - 1u)) ? (size_t)(pc2 - (pc1 + 1)) : (uCap - 1u);
    memcpy(pcOut, pc1 + 1, uL);
    pcOut[uL] = '\0';
  }
}

static void bf__hs_toml_args(dm_in const char *pcV, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcP = strchr(pcV, '['), *pcEnd = (NULL != pcP) ? strchr(pcP + 1, ']') : NULL;
  bf_jbuf_st stA;
  uint32 uCnt = 0u;
  if ((NULL == pcP) || (NULL == pcEnd))
    return;
  (void)bf_jbuf_init(&stA, 128u, BF_HSCAN_MEM_TAG);
  (void)bf_jbuf_append_c(&stA, '[');
  for (pcP++; (pcP < pcEnd) && (uCnt < 12u);)
  {
    char cQ = 0, acArg[192];
    const char *pcQ2 = NULL;
    size_t uAL = 0u;
    while ((pcP < pcEnd) && ('"' != *pcP) && ('\'' != *pcP))
      pcP++;
    if (pcP >= pcEnd)
      break;
    cQ = *pcP++;
    pcQ2 = strchr(pcP, cQ);
    if ((NULL == pcQ2) || (pcQ2 > pcEnd))
      break;
    uAL =
        ((size_t)(pcQ2 - pcP) < (sizeof(acArg) - 1u)) ? (size_t)(pcQ2 - pcP) : (sizeof(acArg) - 1u);
    memcpy(acArg, pcP, uAL);
    acArg[uAL] = '\0';
    if (uCnt > 0u)
      (void)bf_jbuf_append_c(&stA, ',');
    (void)bf_jbuf_append_json_str(&stA, bf__hs_secret("", acArg) ? "[REDACTED]" : acArg);
    uCnt++;
    pcP = pcQ2 + 1;
  }
  (void)bf_jbuf_append_c(&stA, ']');
  bf_str_copy(pcOut, uCap, (NULL != stA.pcBuf) ? stA.pcBuf : "[]");
  bf_jbuf_fini(&stA);
}

static void bf__hs_codex_toml(dm_in const char *pcPath, dm_io bf__hscan_st *pstS)
{
  char *pcRaw = NULL;
  size_t uL = 0u;
  const char *pcLn = NULL;
  bf__hscan_mcp_st *pstC = NULL;
  bool_t bSec = DM_FALSE;
  if ((DM_OK != dm_fs_read_file(pcPath, BF_HSCAN_MAX_FILE, &pcRaw, &uL)) || (NULL == pcRaw))
    return;
  bf__hs_add_src(pstS, "codex");
  for (pcLn = pcRaw; '\0' != *pcLn;)
  {
    const char *pcNl = strchr(pcLn, '\n'), *pcP = NULL, *pcEq = NULL;
    size_t uLL = (NULL != pcNl) ? (size_t)(pcNl - pcLn) : strlen(pcLn),
           uC = (uLL < 511u) ? uLL : 511u;
    char acLn[512];
    memcpy(acLn, pcLn, uC);
    acLn[uC] = '\0';
    pcLn = (NULL != pcNl) ? (pcNl + 1) : (pcLn + uLL);
    for (pcP = acLn; (' ' == *pcP) || ('\t' == *pcP); pcP++)
      ;
    if (('#' == *pcP) || ('\0' == *pcP) || ('\r' == *pcP))
      continue;
    if ('[' == *pcP)
    {
      pstC = bf__hs_toml_sec(pcP, pstS, &bSec);
      continue;
    }
    if ((NULL == pstC) || (NULL == (pcEq = strchr(pcP, '='))))
      continue;
    if (bSec)
    {
      char acK[64];
      size_t uKL = (size_t)(pcEq - pcP);
      while ((uKL > 0u) && ((' ' == pcP[uKL - 1u]) || ('\t' == pcP[uKL - 1u])))
        uKL--;
      if (uKL > 63u)
        uKL = 63u;
      memcpy(acK, pcP, uKL);
      acK[uKL] = '\0';
      if (bf__hs_secret(acK, pcEq + 1))
        bf__hs_add_red(pstC, acK);
    }
    else if (0 == strncmp(pcP, "command", 7u))
      bf__hs_toml_q(pcEq + 1, pstC->acCmd, sizeof(pstC->acCmd));
    else if (0 == strncmp(pcP, "args", 4u))
      bf__hs_toml_args(pcEq + 1, pstC->acArgs, sizeof(pstC->acArgs));
    else if (0 == strncmp(pcP, "url", 3u))
    {
      bf__hs_toml_q(pcEq + 1, pstC->acUrl, sizeof(pstC->acUrl));
      if ('\0' != pstC->acUrl[0])
        bf_str_copy(pstC->acTr, sizeof(pstC->acTr), "http");
    }
  }
  dm_crypto_zero(pcRaw, uL);
  dm_free(pcRaw);
}

static void bf__hs_trim(dm_in const char *pcV, dm_in size_t uVL, dm_out char *pcO,
                        dm_in size_t uCap)
{
  while ((uVL > 0u) && ((' ' == *pcV) || ('"' == *pcV) || ('\'' == *pcV)))
    pcV++, uVL--;
  while ((uVL > 0u) &&
         (('"' == pcV[uVL - 1u]) || ('\'' == pcV[uVL - 1u]) || ('\r' == pcV[uVL - 1u])))
    uVL--;
  if (uVL >= uCap)
    uVL = uCap - 1u;
  memcpy(pcO, pcV, uVL);
  pcO[uVL] = '\0';
}

static void bf__hs_skills(dm_in const char *pcDir, dm_in const char *pcSrc,
                          dm_io bf__hscan_st *pstS)
{
  dm_fs_st stSc;
  dm_dirent_st stEnt;
  memset(&stSc, 0, sizeof(stSc));
  if (dm_fs_scandir(NULL, &stSc, pcDir, 0, NULL) < 0)
  {
    dm_fs_req_cleanup(&stSc);
    return;
  }
  bf__hs_add_src(pstS, pcSrc);
  while ((pstS->u32Sk < BF_HSCAN_MAX_ITEMS) && (0 == dm_fs_scandir_next(&stSc, &stEnt)))
  {
    char acP[1024], acN[96], acD[256], *pcRaw = NULL;
    size_t uL = 0u;
    const char *pcLn = NULL;
    uint32 uI = 0u;
    bool_t bDup = DM_FALSE;
    if ((NULL == stEnt.name) || ('.' == stEnt.name[0]))
      continue;
    (void)snprintf(acP, sizeof(acP), "%s/%s/SKILL.md", pcDir, stEnt.name);
    if ((DM_OK != dm_fs_read_file(acP, 4096u, &pcRaw, &uL)) || (NULL == pcRaw))
      continue;
    bf_str_copy(acN, sizeof(acN), stEnt.name);
    acD[0] = '\0';
    for (pcLn = pcRaw; '\0' != *pcLn;)
    {
      const char *pcNl = strchr(pcLn, '\n');
      size_t uLL = (NULL != pcNl) ? (size_t)(pcNl - pcLn) : strlen(pcLn);
      if ((0 == strncmp(pcLn, "name:", 5u)) && (uLL > 5u))
        bf__hs_trim(pcLn + 5u, uLL - 5u, acN, sizeof(acN));
      else if ((0 == strncmp(pcLn, "description:", 12u)) && (uLL > 12u))
        bf__hs_trim(pcLn + 12u, uLL - 12u, acD, sizeof(acD));
      else if (('\0' == acD[0]) && ('#' == pcLn[0]) && (uLL > 2u))
        bf__hs_trim(pcLn + 2u, uLL - 2u, acD, sizeof(acD));
      pcLn = (NULL != pcNl) ? (pcNl + 1) : (pcLn + uLL);
    }
    dm_free(pcRaw);
    for (uI = 0u; uI < pstS->u32Sk; uI++)
      if (bf__hs_ieq(pstS->pastSk[uI].acName, acN))
        bDup = DM_TRUE;
    if (!bDup)
    {
      bf__hscan_skill_st *pstK = &pstS->pastSk[pstS->u32Sk++];
      memset(pstK, 0, sizeof(*pstK));
      bf_str_copy(pstK->acName, sizeof(pstK->acName), acN);
      bf_str_copy(pstK->acSrc, sizeof(pstK->acSrc), pcSrc);
      bf_str_copy(pstK->acDesc, sizeof(pstK->acDesc), acD);
      bf_str_copy(pstK->acPath, sizeof(pstK->acPath), acP);
    }
  }
  dm_fs_req_cleanup(&stSc);
}

static bool_t bf__hs_is_generic_runner(dm_in const char *pcCmd)
{
  static const char *const s_apcR[] = {"uvx", "npx", "node", "python", "python3",    "deno",
                                       "bun", "sh",  "bash", "cmd",    "powershell", "pwsh"};
  size_t uI = 0u;
  if ((NULL == pcCmd) || ('\0' == pcCmd[0]))
    return DM_TRUE;
  for (uI = 0u; uI < (sizeof(s_apcR) / sizeof(s_apcR[0])); uI++)
    if (0 == strcmp(pcCmd, s_apcR[uI]))
      return DM_TRUE;
  return DM_FALSE;
}

static bool_t bf__hs_mcp_same_endpoint(dm_in const bf__hscan_mcp_st *pstA,
                                       dm_in const bf__hscan_mcp_st *pstB)
{
  if (bf__hs_ieq(pstA->acName, pstB->acName))
    return DM_TRUE;
  if (0 != strcmp(pstA->acTr, pstB->acTr))
    return DM_FALSE;
  if (0 == strcmp(pstA->acTr, "stdio"))
    return (('\0' != pstA->acCmd[0]) && (0 == strcmp(pstA->acCmd, pstB->acCmd)) &&
            (0 == strcmp(pstA->acArgs, pstB->acArgs)) &&
            !((0 == strcmp(pstA->acArgs, "[]")) && bf__hs_is_generic_runner(pstA->acCmd)))
               ? DM_TRUE
               : DM_FALSE;
  return (('\0' != pstA->acUrl[0]) && (0 == strcmp(pstA->acUrl, pstB->acUrl))) ? DM_TRUE : DM_FALSE;
}

static void bf__hs_dedup_mcp(dm_io bf__hscan_st *pstS)
{
  uint32 uI = 0u, uJ = 0u, uOut = 0u;
  for (uI = 0u; uI < pstS->u32Mcp; uI++)
  {
    bool_t bDup = DM_FALSE;
    for (uJ = 0u; (uJ < uOut) && (DM_FALSE == bDup); uJ++)
      if (bf__hs_mcp_same_endpoint(&pstS->pastMcp[uJ], &pstS->pastMcp[uI]))
        bDup = DM_TRUE;
    if (DM_FALSE == bDup)
      pstS->pastMcp[uOut++] = pstS->pastMcp[uI];
  }
  pstS->u32Mcp = uOut;
}

static void bf__hs_serialize(dm_in const bf__hscan_st *pstS, dm_io bf_jbuf_st *pstOut)
{
  uint32 uI = 0u, uK = 0u;
  (void)bf_jbuf_append_s(pstOut, "{\"mcp\":[");
  for (uI = 0u; uI < pstS->u32Mcp; uI++)
  {
    const bf__hscan_mcp_st *pstM = &pstS->pastMcp[uI];
    (void)bf_jbuf_append_s(pstOut, (uI > 0u) ? ",{" : "{");
    bf__hs_kv(pstOut, DM_FALSE, "name", pstM->acName, DM_FALSE);
    bf__hs_kv(pstOut, DM_TRUE, "source", pstM->acSrc, DM_FALSE);
    bf__hs_kv(pstOut, DM_TRUE, "transport", pstM->acTr, DM_FALSE);
    bf__hs_kv(pstOut, DM_TRUE, "command", pstM->acCmd, DM_FALSE);
    bf__hs_kv(pstOut, DM_TRUE, "url", pstM->acUrl, DM_FALSE);
    bf__hs_kv(pstOut, DM_TRUE, "args", pstM->acArgs, DM_TRUE);
    (void)bf_jbuf_append_s(pstOut, ",\"redacted_keys\":[");
    for (uK = 0u; uK < pstM->u32RedCnt; uK++)
    {
      if (uK > 0u)
        (void)bf_jbuf_append_c(pstOut, ',');
      (void)bf_jbuf_append_json_str(pstOut, pstM->aacRed[uK]);
    }
    (void)bf_jbuf_append_s(pstOut, "]}");
  }
  (void)bf_jbuf_append_s(pstOut, "],\"skills\":[");
  for (uI = 0u; uI < pstS->u32Sk; uI++)
  {
    (void)bf_jbuf_append_s(pstOut, (uI > 0u) ? ",{" : "{");
    bf__hs_kv(pstOut, DM_FALSE, "name", pstS->pastSk[uI].acName, DM_FALSE);
    bf__hs_kv(pstOut, DM_TRUE, "source", pstS->pastSk[uI].acSrc, DM_FALSE);
    bf__hs_kv(pstOut, DM_TRUE, "description", pstS->pastSk[uI].acDesc, DM_FALSE);
    bf__hs_kv(pstOut, DM_TRUE, "path", pstS->pastSk[uI].acPath, DM_FALSE);
    (void)bf_jbuf_append_c(pstOut, '}');
  }
  (void)bf_jbuf_append_s(pstOut, "],\"scanned_sources\":[");
  for (uI = 0u; uI < pstS->u32Src; uI++)
  {
    if (uI > 0u)
      (void)bf_jbuf_append_c(pstOut, ',');
    (void)bf_jbuf_append_json_str(pstOut, pstS->aacSrc[uI]);
  }
  (void)bf_jbuf_append_s(pstOut, "]}");
}

int bf_biz_tool_host_scan_build_json(dm_in const char *pcHome, dm_in const char *pcKind,
                                     dm_io bf_jbuf_st *pstOut)
{
  static const char *const s_apcJson[][2] = {
      {".gemini/config/mcp_config.json", "gemini"},
      {".gemini/antigravity/mcp_config.json", "antigravity"},
      {".claude.json", "claude"},
      {".cursor/mcp.json", "cursor"},
  };
  static const char *const s_apcSk[][2] = {
      {".gemini/config/skills", "gemini"},
      {".codex/skills", "codex"},
      {".claude/skills", "claude"},
  };
  bf__hscan_st stS;
  char acP[640];
  uint32 uI = 0u;
  bool_t bMcp = ((NULL == pcKind) || (0 == strcmp(pcKind, "all")) || (0 == strcmp(pcKind, "mcp")));
  bool_t bSk = ((NULL == pcKind) || (0 == strcmp(pcKind, "all")) || (0 == strcmp(pcKind, "skill")));
  if ((NULL == pcHome) || ('\0' == pcHome[0]) || (NULL == pstOut))
    return DM_INVALID;
  memset(&stS, 0, sizeof(stS));
  stS.pastMcp =
      (bf__hscan_mcp_st *)dm_calloc_tag(BF_HSCAN_MAX_ITEMS, sizeof(*stS.pastMcp), BF_HSCAN_MEM_TAG);
  stS.pastSk = (bf__hscan_skill_st *)dm_calloc_tag(BF_HSCAN_MAX_ITEMS, sizeof(*stS.pastSk),
                                                   BF_HSCAN_MEM_TAG);
  if ((NULL == stS.pastMcp) || (NULL == stS.pastSk))
  {
    if (NULL != stS.pastMcp)
      dm_free_tag(stS.pastMcp);
    if (NULL != stS.pastSk)
      dm_free_tag(stS.pastSk);
    return DM_ALLOC;
  }
  if (bMcp)
  {
    for (uI = 0u; uI < 2u; uI++)
    {
      (void)snprintf(acP, sizeof(acP), "%s/%s", pcHome, s_apcJson[uI][0]);
      bf__hs_json_file(acP, s_apcJson[uI][1], &stS);
    }
    (void)snprintf(acP, sizeof(acP), "%s/.codex/config.toml", pcHome);
    bf__hs_codex_toml(acP, &stS);
    for (uI = 2u; uI < 4u; uI++)
    {
      (void)snprintf(acP, sizeof(acP), "%s/%s", pcHome, s_apcJson[uI][0]);
      bf__hs_json_file(acP, s_apcJson[uI][1], &stS);
    }
    bf__hs_dedup_mcp(&stS);
  }
  for (uI = 0u; bSk && (uI < 3u); uI++)
  {
    (void)snprintf(acP, sizeof(acP), "%s/%s", pcHome, s_apcSk[uI][0]);
    bf__hs_skills(acP, s_apcSk[uI][1], &stS);
  }
  bf__hs_serialize(&stS, pstOut);
  dm_free_tag(stS.pastMcp);
  dm_free_tag(stS.pastSk);
  return DM_OK;
}

static void bf__hs_work(dm_io dm_work_st *pstW)
{
  bf__hscan_work_st *pstC = container_of(pstW, bf__hscan_work_st, stWork);
  (void)bf_jbuf_init(&pstC->stOut, 1024u, BF_HSCAN_MEM_TAG);
  pstC->iRc = (NULL != pstC->pfBuild)
                  ? pstC->pfBuild(pstC->acHome, pstC->acKind, &pstC->stOut)
                  : bf_biz_tool_host_scan_build_json(pstC->acHome, pstC->acKind, &pstC->stOut);
}

static void bf__hs_after(dm_io dm_work_st *pstW, dm_in int iSt)
{
  bf__hscan_work_st *pstC = container_of(pstW, bf__hscan_work_st, stWork);
  int iRc = (0 == iSt) ? pstC->iRc : DM_IO;
  if (DM_OK != iRc)
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "HOST_SCAN_FAIL", .i32Rc = iRc};
    BF_DFX_WARN_RL(&s_stHostScanRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "kind=%s", pstC->acKind);
  }
  if (NULL != pstC->pfDone)
    pstC->pfDone(iRc, &pstC->stOut, pstC->pvUser);
  else
    bf_jbuf_fini(&pstC->stOut);
  dm_free_tag(pstC);
}

int bf_biz_tool_host_scan_async(dm_in const char *pcKind,
                                dm_in bf_tool_host_scan_build_cb pfBuildOpt,
                                dm_in bf_tool_host_scan_done_cb pfDone, dm_io void *pvUser)
{
  bf__hscan_work_st *pstW = NULL;
  size_t uCap = 0u;
  if (NULL == pfDone)
    return DM_INVALID;
  pstW = (bf__hscan_work_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_HSCAN_MEM_TAG);
  if (NULL == pstW)
    return DM_ALLOC;
  bf_str_copy(pstW->acKind, sizeof(pstW->acKind),
              ((NULL != pcKind) && ('\0' != pcKind[0])) ? pcKind : "all");
  uCap = sizeof(pstW->acHome);
  if (0 != dm_os_homedir(pstW->acHome, &uCap))
    return dm_free_tag(pstW), DM_IO;
  pstW->pfBuild = pfBuildOpt;
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  if (0 != dm_queue_work(dm_default_loop(), &pstW->stWork, bf__hs_work, bf__hs_after))
    return dm_free_tag(pstW), DM_IO;
  return DM_OK;
}
