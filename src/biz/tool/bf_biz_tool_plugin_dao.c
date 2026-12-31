/**
 ******************************************************************************
 * @file    bf_biz_tool_plugin_dao.c
 * @brief   B4 插件 dao 运行时根路径与 serve-<port>.json 口令读取（跨平台对齐 dao_serve_auth）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.plugin_dao"

#include "bf_biz_tool_priv.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define BF_PLUG_DAO_MEM_TAG DM_MEM_TAG_SCENARIO
#define BF_PLUG_DAO_ENV_VAL_MAX (32u * 1024u)
/* UTF-8 "用户" role key in dao serve-<port>.json */
#define BF_PLUG_DAO_USER_KEY "\xe7\x94\xa8\xe6\x88\xb7"

static bool_t bf__plug_dao_stat_reg(dm_in const char *pcPath)
{
  dm_fs_st stR;
  bool_t bOk = DM_FALSE;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_FALSE;
  memset(&stR, 0, sizeof(stR));
  if (0 == dm_fs_stat(NULL, &stR, pcPath, NULL))
    bOk = (0100000u == ((uint64)stR.statbuf.st_mode & 0170000u)) ? DM_TRUE : DM_FALSE;
  dm_fs_req_cleanup(&stR);
  return bOk;
}

static bool_t bf__plug_dao_valid_root(dm_in const char *pcDir)
{
  char acCfg[576];
  int iN = ((NULL != pcDir) && ('\0' != pcDir[0]))
               ? snprintf(acCfg, sizeof(acCfg), "%s/ti/config.toml", pcDir)
               : -1;
  return ((iN > 0) && ((size_t)iN < sizeof(acCfg))) ? bf__plug_dao_stat_reg(acCfg) : DM_FALSE;
}

static char *bf__plug_dao_getenv_alloc(dm_in const char *pcKey)
{
  size_t uCap = 512u, uSz = uCap;
  char *pcBuf = (char *)dm_malloc_tag(uCap, BF_PLUG_DAO_MEM_TAG), *pcBig = NULL;
  int iRc = (NULL != pcBuf) ? dm_os_getenv(pcKey, pcBuf, &uSz) : -1;
  if ((NULL != pcBuf) && (0 != iRc) && (uSz > uCap) && (uSz <= BF_PLUG_DAO_ENV_VAL_MAX))
  {
    pcBig = (char *)dm_realloc_tag(pcBuf, uSz);
    if (NULL == pcBig)
      return dm_free_tag(pcBuf), NULL;
    pcBuf = pcBig;
    iRc = dm_os_getenv(pcKey, pcBuf, &uSz);
  }
  if ((NULL == pcBuf) || (0 != iRc) || ('\0' == pcBuf[0]))
    return (NULL != pcBuf) ? (dm_free_tag(pcBuf), (char *)NULL) : NULL;
  return pcBuf;
}

static bool_t bf__plug_dao_json_find_root(dm_in const dm_json_val_t *pstV, dm_in uint32 u32D,
                                          dm_out char *pcOut, dm_in size_t uCap)
{
  dm_json_type_et eT = (NULL != pstV) ? dm_json_val_type(pstV) : DM_JSON_NONE;
  if ((NULL == pstV) || (u32D > 6u))
    return DM_FALSE;
  if (DM_JSON_OBJ == eT)
  {
    dm_json_obj_iter_st stIt;
    const char *pcK = NULL;
    size_t uKL = 0u, uSL = 0u;
    const dm_json_val_t *pstC = NULL;
    dm_json_obj_iter_init(pstV, &stIt);
    while (DM_TRUE == dm_json_obj_iter_next(&stIt, &pcK, &uKL, &pstC))
    {
      const char *pcS =
          ((8u == uKL) && (0 == memcmp(pcK, "DAO_ROOT", 8u))) ? dm_json_val_str(pstC, &uSL) : NULL;
      if ((NULL != pcS) && (uSL > 0u) && (uSL < uCap) && bf__plug_dao_valid_root(pcS))
        return bf_str_copy(pcOut, uCap, pcS), DM_TRUE;
      if (bf__plug_dao_json_find_root(pstC, u32D + 1u, pcOut, uCap))
        return DM_TRUE;
    }
  }
  else if (DM_JSON_ARR == eT)
  {
    for (size_t uI = 0u, uN = dm_json_arr_size(pstV); uI < uN; uI++)
      if (bf__plug_dao_json_find_root(dm_json_arr_get(pstV, uI), u32D + 1u, pcOut, uCap))
        return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf__plug_dao_toml_line_root(dm_in const char *pcL, dm_in const char *pcE,
                                          dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcP = pcL;
  while ((pcP < pcE) && ((' ' == *pcP) || ('\t' == *pcP)))
    pcP++;
  if ((pcP >= pcE) || ('#' == *pcP))
    return DM_FALSE;
  for (; (pcP + 8) < pcE; pcP++)
  {
    const char *pcQ = pcP + 8, *pcEnd = NULL;
    char cQ = '\0', acCand[512];
    size_t uW = 0u;
    if ((0 != memcmp(pcP, "DAO_ROOT", 8u)) ||
        ((pcP > pcL) && (isalnum((unsigned char)pcP[-1]) || ('_' == pcP[-1]))))
      continue;
    while ((pcQ < pcE) && ((' ' == *pcQ) || ('\t' == *pcQ)))
      pcQ++;
    if ((pcQ >= pcE) || ('=' != *pcQ++))
      continue;
    while ((pcQ < pcE) && ((' ' == *pcQ) || ('\t' == *pcQ)))
      pcQ++;
    if ((pcQ >= pcE) || (('"' != *pcQ) && ('\'' != *pcQ)))
      continue;
    for (cQ = *pcQ++, pcEnd = pcQ; (pcEnd < pcE) && (cQ != *pcEnd) && ((uW + 1u) < sizeof(acCand));
         pcEnd++)
      acCand[uW++] = (('"' == cQ) && ('\\' == *pcEnd) && ((pcEnd + 1) < pcE)) ? *(++pcEnd) : *pcEnd;
    acCand[uW] = '\0';
    if ((pcEnd < pcE) && (cQ == *pcEnd) && bf__plug_dao_valid_root(acCand))
      return bf_str_copy(pcOut, uCap, acCand), DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf__plug_dao_scan_file(dm_in const char *pcPath, dm_in uint8 u8Kind,
                                     dm_out char *pcOut, dm_in size_t uCap)
{
  char *pcRaw = NULL;
  size_t uLen = 0u;
  bool_t bFound = DM_FALSE;
  if ((DM_OK != dm_fs_read_file(pcPath, 1024u * 1024u, &pcRaw, &uLen)) || (NULL == pcRaw))
    return DM_FALSE;
  if (2u == u8Kind)
  {
    const char *pcL = pcRaw;
    while ((NULL != pcL) && ('\0' != *pcL) && !bFound)
    {
      const char *pcNl = strchr(pcL, '\n');
      bFound = bf__plug_dao_toml_line_root(pcL, pcNl ? pcNl : (pcRaw + uLen), pcOut, uCap);
      pcL = pcNl ? (pcNl + 1) : NULL;
    }
    return dm_crypto_zero(pcRaw, uLen), dm_free(pcRaw), bFound;
  }
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read_sensitive(pcRaw, uLen, 1024u * 1024u, &iErr);
    const dm_json_val_t *pstR = pstDoc ? dm_json_doc_root(pstDoc) : NULL;
    dm_crypto_zero(pcRaw, uLen), dm_free(pcRaw);
    if (NULL == pstDoc)
      return DM_FALSE;
    if (1u == u8Kind)
      bFound = bf__plug_dao_json_find_root(pstR, 0u, pcOut, uCap);
    else
    {
      const char *pcC = dm_json_str(pstR, "/dao_root", "");
      if (!bf__plug_dao_valid_root(pcC))
        pcC = dm_json_str(pstR, "/root", "");
      if (bf__plug_dao_valid_root(pcC))
        bf_str_copy(pcOut, uCap, pcC), bFound = DM_TRUE;
    }
    return dm_json_doc_free(pstDoc), bFound;
  }
}

bool_t bf__plug_dao_resolve_root(dm_in const char *pcSlotDaoRoot, dm_out char *pcOut,
                                 dm_in size_t uCap)
{
  static const struct
  {
    const char *pcRel;
    uint8 u8Kind; /* 0=hub_json 1=walk_json 2=toml */
  } s_astSrc[] = {{".dao-local/hub.json", 0u},
                  {".gemini/config/plugins/dao/mcp_config.json", 1u},
                  {".codex/config.toml", 2u},
                  {".claude.json", 1u}};
  char *pcOs = bf__plug_dao_getenv_alloc("DAO_ROOT"), acH[384], acP[576];
  size_t uSz = sizeof(acH);
  uint32 uI = 0u;
  if (NULL != pcOs)
  {
    bool_t bOk = bf__plug_dao_valid_root(pcOs);
    if (bOk)
      bf_str_copy(pcOut, uCap, pcOs);
    dm_free_tag(pcOs);
    if (bOk)
      return DM_TRUE;
  }
  if ((NULL != pcSlotDaoRoot) && bf__plug_dao_valid_root(pcSlotDaoRoot))
    return bf_str_copy(pcOut, uCap, pcSlotDaoRoot), DM_TRUE;
  if (0 != dm_os_homedir(acH, &uSz))
    return DM_FALSE;
  (void)snprintf(acP, sizeof(acP), "%s/.dao-local/root", acH);
  if (bf__plug_dao_valid_root(acP))
    return bf_str_copy(pcOut, uCap, acP), DM_TRUE;
  for (uI = 0u; uI < (uint32)ARRAY_SIZE(s_astSrc); uI++)
  {
    (void)snprintf(acP, sizeof(acP), "%s/%s", acH, s_astSrc[uI].pcRel);
    if (bf__plug_dao_scan_file(acP, s_astSrc[uI].u8Kind, pcOut, uCap))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf__plug_dao_extract_val(dm_in const dm_json_val_t *pstVal, dm_out char *pcOut,
                                       dm_in size_t uCap)
{
  size_t uLen = 0u, uBeg = 0u, uEnd = 0u, uI = 0u;
  const char *pcRaw = (NULL != pstVal) ? dm_json_val_str(pstVal, &uLen) : NULL;
  if ((NULL == pcRaw) || (0u == uLen))
    return DM_FALSE;
  while ((uBeg < uLen) && ((' ' == pcRaw[uBeg]) || ('\t' == pcRaw[uBeg])))
    uBeg++;
  uEnd = uLen;
  while ((uEnd > uBeg) && ((' ' == pcRaw[uEnd - 1u]) || ('\t' == pcRaw[uEnd - 1u])))
    uEnd--;
  if ((uEnd <= uBeg) || ((uEnd - uBeg) >= uCap))
    return DM_FALSE;
  for (uI = uBeg; uI < uEnd; uI++)
    if (((unsigned char)pcRaw[uI] < 0x20u) || (0x7Fu == (unsigned char)pcRaw[uI]))
      return DM_FALSE;
  memcpy(pcOut, pcRaw + uBeg, uEnd - uBeg);
  pcOut[uEnd - uBeg] = '\0';
  return DM_TRUE;
}

static bool_t bf__plug_dao_try_tok_file(dm_in uint16 u16Port, dm_in const char *pcDir,
                                        dm_in const char *pcSub, dm_out char *pcOut,
                                        dm_in size_t uCap)
{
  char acPath[640], *pcRaw = NULL;
  size_t uLen = 0u;
  int iN = 0, iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL, *pstRoles = NULL;
  bool_t bOk = DM_FALSE;
  if ((NULL == pcDir) || ('\0' == pcDir[0]))
    return DM_FALSE;
  iN =
      (NULL != pcSub)
          ? snprintf(acPath, sizeof(acPath), "%s/%s/serve-%u.json", pcDir, pcSub, (unsigned)u16Port)
          : snprintf(acPath, sizeof(acPath), "%s/serve-%u.json", pcDir, (unsigned)u16Port);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acPath)))
    return DM_FALSE;
  if ((DM_OK != dm_fs_read_file(acPath, 32768u, &pcRaw, &uLen)) || (NULL == pcRaw))
    return DM_FALSE;
  pstDoc = dm_json_read_sensitive(pcRaw, uLen, 32768u, &iErr);
  dm_crypto_zero(pcRaw, uLen), dm_free(pcRaw);
  if (NULL == pstDoc)
    return DM_FALSE;
  pstR = dm_json_doc_root(pstDoc);
  pstRoles = dm_json_obj_get(pstR, "roles");
  bOk = bf__plug_dao_extract_val(dm_json_obj_get(pstR, BF_PLUG_DAO_USER_KEY), pcOut, uCap);
  if ((DM_FALSE == bOk) && (NULL != pstRoles))
    bOk = bf__plug_dao_extract_val(dm_json_obj_get(pstRoles, BF_PLUG_DAO_USER_KEY), pcOut, uCap);
  if (DM_FALSE == bOk)
    bOk = bf__plug_dao_extract_val(dm_json_obj_get(pstR, "token"), pcOut, uCap);
  dm_json_doc_free(pstDoc);
  return bOk;
}

bool_t bf__plug_dao_read_token(dm_in uint16 u16Port, dm_in const char *pcSlotLocalDir,
                               dm_out char *pcOut, dm_in size_t uCap)
{
  static const struct
  {
    const char *pcEnv;
    const char *pcSub;
  } s_astDirs[] = {{"DAO_LOCAL_DIR", NULL},
                   {"LOCALAPPDATA", "dao"},
                   {"HOME", ".dao-local"},
                   {"USERPROFILE", ".dao-local"}};
  char acBuf[512];
  size_t uSz = sizeof(acBuf);
  uint32 uI = 0u;
  if ((0u == u16Port) || (NULL == pcOut) || (uCap < 2u))
    return DM_FALSE;
  if ((NULL != pcSlotLocalDir) && ('\0' != pcSlotLocalDir[0]) &&
      bf__plug_dao_try_tok_file(u16Port, pcSlotLocalDir, NULL, pcOut, uCap))
    return DM_TRUE;
  for (uI = 0u; uI < (uint32)ARRAY_SIZE(s_astDirs); uI++)
  {
    uSz = sizeof(acBuf);
    if ((0 == dm_os_getenv(s_astDirs[uI].pcEnv, acBuf, &uSz)) &&
        bf__plug_dao_try_tok_file(u16Port, acBuf, s_astDirs[uI].pcSub, pcOut, uCap))
      return DM_TRUE;
  }
  uSz = sizeof(acBuf);
  if ((0 == dm_os_homedir(acBuf, &uSz)) &&
      bf__plug_dao_try_tok_file(u16Port, acBuf, ".dao-local", pcOut, uCap))
    return DM_TRUE;
  uSz = sizeof(acBuf);
  if ((0 == dm_os_tmpdir(acBuf, &uSz)) &&
      bf__plug_dao_try_tok_file(u16Port, acBuf, "dao-local", pcOut, uCap))
    return DM_TRUE;
  return DM_FALSE;
}
