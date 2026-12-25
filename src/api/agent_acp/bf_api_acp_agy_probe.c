/**
 ******************************************************************************
 * @file    bf_api_acp_agy_probe.c
 * @brief   BF-533 跨平台纯 C11 压缩水位探针（0 OS 宏、0 裸 malloc）：
 *          扫描 agy transcript.jsonl 真实 CHECKPOINT 节点与 codex compacted 节点，
 *          并通过 bf_chat_handoff_compact_sync 回写 chat_session_ref.compact_count。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.probe.agy"

#include "bf_api_acp_priv.h"

#include <dm/fs_util.h>
#include <dm/json.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_ACP_PROBE_CHUNK_BYTES (64u * 1024u)
#define BF_ACP_PROBE_LINE_CAP (64u * 1024u)

static bool_t bf_acp__probe_mem_contains(dm_in const char *pcHay, dm_in size_t uHayLen,
                                         dm_in const char *pcNeedle, dm_in size_t uNeedleLen)
{
  size_t uPos = 0u;
  if ((0u == uNeedleLen) || (uHayLen < uNeedleLen))
  {
    return DM_FALSE;
  }
  while (uPos <= (uHayLen - uNeedleLen))
  {
    const char *pcHit =
        (const char *)memchr(pcHay + uPos, pcNeedle[0], (uHayLen - uNeedleLen) - uPos + 1u);
    if (NULL == pcHit)
    {
      return DM_FALSE;
    }
    if (0 == memcmp(pcHit, pcNeedle, uNeedleLen))
    {
      return DM_TRUE;
    }
    uPos = (size_t)(pcHit - pcHay) + 1u;
  }
  return DM_FALSE;
}

static bool_t bf_acp__probe_has_marker(dm_in const char *pcLine, dm_in size_t uLen)
{
  return (bf_acp__probe_mem_contains(pcLine, uLen, "CHECKPOINT", 10u) ||
          bf_acp__probe_mem_contains(pcLine, uLen, "compacted", 9u) ||
          bf_acp__probe_mem_contains(pcLine, uLen, "compact_boundary", 16u) ||
          bf_acp__probe_mem_contains(pcLine, uLen, "compact_count", 13u))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_acp__probe_sess_id_safe(dm_in const char *pcSessID)
{
  size_t uI = 0u;
  if ((NULL == pcSessID) || ('\0' == pcSessID[0]))
  {
    return DM_FALSE;
  }
  for (uI = 0u; '\0' != pcSessID[uI]; uI++)
  {
    unsigned char uc = (unsigned char)pcSessID[uI];
    bool_t bOk = (isalnum(uc) || ('_' == uc) || ('-' == uc)) ? DM_TRUE : DM_FALSE;
    if (DM_FALSE == bOk)
    {
      return DM_FALSE;
    }
  }
  return (uI <= 128u) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_acp__probe_eq_ci(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t uI = 0u;
  if ((NULL == pcA) || (NULL == pcB))
  {
    return DM_FALSE;
  }
  while (('\0' != pcA[uI]) && ('\0' != pcB[uI]))
  {
    if (tolower((unsigned char)pcA[uI]) != tolower((unsigned char)pcB[uI]))
    {
      return DM_FALSE;
    }
    uI++;
  }
  return (pcA[uI] == pcB[uI]) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_acp__probe_is_err_status(dm_in const char *pcStatus)
{
  if ((NULL == pcStatus) || ('\0' == pcStatus[0]))
  {
    return DM_FALSE;
  }
  return (bf_acp__probe_eq_ci(pcStatus, "ERROR") || bf_acp__probe_eq_ci(pcStatus, "FAILED") ||
          bf_acp__probe_eq_ci(pcStatus, "CANCELLED"))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_acp__probe_path_exists(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL))
  {
    bOk = DM_TRUE;
  }
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

bool_t bf_acp__probe_resolve_path(dm_in const char *pcVendor, dm_in const char *pcSessID,
                                  dm_out char *pcPath, dm_in size_t uCap)
{
  const char *pcEnv = NULL;
  const char *pcHome = NULL;
  int iN = 0;

  if ((NULL == pcPath) || (0u == uCap) || (DM_FALSE == bf_acp__probe_sess_id_safe(pcSessID)))
  {
    return DM_FALSE;
  }
  pcPath[0] = '\0';
  if ((NULL != pcVendor) && (0 == strcmp(pcVendor, "codex")))
  {
    pcEnv = getenv("CODEX_HOME");
    if ((NULL != pcEnv) && ('\0' != pcEnv[0]))
    {
      iN = snprintf(pcPath, uCap, "%s/sessions/%s.jsonl", pcEnv, pcSessID);
      return ((iN > 0) && ((size_t)iN < uCap)) ? DM_TRUE : DM_FALSE;
    }
    pcEnv = getenv("HOME");
    if ((NULL == pcEnv) || ('\0' == pcEnv[0]))
    {
      pcEnv = getenv("USERPROFILE");
    }
    if ((NULL == pcEnv) || ('\0' == pcEnv[0]))
    {
      return DM_FALSE;
    }
    iN = snprintf(pcPath, uCap, "%s/.codex/sessions/%s.jsonl", pcEnv, pcSessID);
    return ((iN > 0) && ((size_t)iN < uCap)) ? DM_TRUE : DM_FALSE;
  }

  /* P1: 显式环境变量覆盖目录 */
  pcEnv = getenv("ANTIGRAVITY_APP_DATA_DIR");
  if ((NULL != pcEnv) && ('\0' != pcEnv[0]))
  {
    iN = snprintf(pcPath, uCap, "%s/brain/%s/.system_generated/logs/transcript.jsonl", pcEnv,
                  pcSessID);
    return ((iN > 0) && ((size_t)iN < uCap)) ? DM_TRUE : DM_FALSE;
  }

  pcHome = getenv("HOME");
  if ((NULL == pcHome) || ('\0' == pcHome[0]))
  {
    pcHome = getenv("USERPROFILE");
  }
  /* P2: 宿主原生 ~/.gemini/antigravity-cli/brain/<sess>（BF-642 优先） */
  if ((NULL != pcHome) && ('\0' != pcHome[0]))
  {
    iN = snprintf(pcPath, uCap,
                  "%s/.gemini/antigravity-cli/brain/%s/.system_generated/logs/transcript.jsonl",
                  pcHome, pcSessID);
    if ((iN > 0) && ((size_t)iN < uCap) && (DM_TRUE == bf_acp__probe_path_exists(pcPath)))
    {
      return DM_TRUE;
    }
    /* P3: 宿主原生 ~/.gemini/antigravity/brain/<sess> */
    iN = snprintf(pcPath, uCap,
                  "%s/.gemini/antigravity/brain/%s/.system_generated/logs/transcript.jsonl", pcHome,
                  pcSessID);
    if ((iN > 0) && ((size_t)iN < uCap) && (DM_TRUE == bf_acp__probe_path_exists(pcPath)))
    {
      return DM_TRUE;
    }
  }
  /* P4: 历史隔离目录只读兼容回退（即使 HOME/USERPROFILE 均未设置亦可执行） */
  if ('\0' != g_stAcpMgr.acDataDir[0])
  {
    static const char *const s_apcProfs[] = {"code", "minimal"};
    uint32 u32P = 0u;
    for (u32P = 0u; u32P < (uint32)ARRAY_SIZE(s_apcProfs); u32P++)
    {
      iN = snprintf(pcPath, uCap,
                    "%s/agy_profiles/%s/antigravity-cli/brain/%s/.system_generated/logs/"
                    "transcript.jsonl",
                    g_stAcpMgr.acDataDir, s_apcProfs[u32P], pcSessID);
      if ((iN > 0) && ((size_t)iN < uCap) && (DM_TRUE == bf_acp__probe_path_exists(pcPath)))
      {
        return DM_TRUE;
      }
    }
  }
  /* 默认回退至 P2 规范路径 */
  if ((NULL != pcHome) && ('\0' != pcHome[0]))
  {
    iN = snprintf(pcPath, uCap,
                  "%s/.gemini/antigravity-cli/brain/%s/.system_generated/logs/transcript.jsonl",
                  pcHome, pcSessID);
    return ((iN > 0) && ((size_t)iN < uCap)) ? DM_TRUE : DM_FALSE;
  }
  pcPath[0] = '\0';
  return DM_FALSE;
}

static void bf_acp__probe_scan_line(dm_in const char *pcLine, dm_in size_t uLen,
                                    dm_io uint32 *pu32Nodes, dm_io uint32 *pu32Explicit)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcType = NULL;
  uint64 u64Exp = 0u;

  while ((uLen > 0u) && ((' ' == *pcLine) || ('\t' == *pcLine)))
  {
    pcLine++;
    uLen--;
  }
  if ((0u == uLen) || ('{' != pcLine[0]) || (DM_FALSE == bf_acp__probe_has_marker(pcLine, uLen)))
  {
    return;
  }
  pstDoc = dm_json_read(pcLine, uLen, 0u, NULL);
  if (NULL == pstDoc)
  {
    return;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcType = dm_json_str(pstR, "/type", "");
  if (0 == strcmp(pcType, "CHECKPOINT"))
  {
    const char *pcSt = dm_json_str(pstR, "/status", "");
    if (DM_FALSE == bf_acp__probe_is_err_status(pcSt))
    {
      (*pu32Nodes)++;
    }
  }
  else if ((0 == strcmp(pcType, "compacted")) || (0 == strcmp(pcType, "compact_boundary")))
  {
    (*pu32Nodes)++;
  }
  u64Exp = dm_json_u64(pstR, "/compact_count", 0u);
  if ((uint32)u64Exp > *pu32Explicit)
  {
    *pu32Explicit = (uint32)u64Exp;
  }
  dm_json_doc_free(pstDoc);
}

typedef struct bf_acp_probe_scan_st
{
  char *pcLine;
  size_t uLineLen;
  bool_t bLineTooLong;
  uint64 u64LineStartOff;
  uint32 *pu32Nodes;
  uint32 *pu32Explicit;
} bf_acp_probe_scan_st;

static void bf_acp__probe_feed_chunk(dm_io bf_acp_probe_scan_st *pstS, dm_in const char *pcChunk,
                                     dm_in size_t uRead, dm_in uint64 u64ChunkOff)
{
  size_t uI = 0u;

  for (uI = 0u; uI < uRead; uI++)
  {
    char cCh = pcChunk[uI];
    if ('\n' == cCh)
    {
      if (DM_FALSE == pstS->bLineTooLong)
      {
        while ((pstS->uLineLen > 0u) && ('\r' == pstS->pcLine[pstS->uLineLen - 1u]))
        {
          pstS->uLineLen--;
        }
        if (pstS->uLineLen > 0u)
        {
          pstS->pcLine[pstS->uLineLen] = '\0';
          bf_acp__probe_scan_line(pstS->pcLine, pstS->uLineLen, pstS->pu32Nodes,
                                  pstS->pu32Explicit);
        }
      }
      pstS->uLineLen = 0u;
      pstS->bLineTooLong = DM_FALSE;
      pstS->u64LineStartOff = u64ChunkOff + (uint64)uI + 1u;
    }
    else if (DM_FALSE == pstS->bLineTooLong)
    {
      if (pstS->uLineLen < BF_ACP_PROBE_LINE_CAP)
      {
        pstS->pcLine[pstS->uLineLen++] = cCh;
      }
      else
      {
        pstS->bLineTooLong = DM_TRUE;
      }
    }
  }
}

static void bf_acp__probe_scan_file_incremental(dm_in const char *pcPath, dm_io uint64 *pu64Offset,
                                                dm_io uint32 *pu32Nodes, dm_io uint32 *pu32Explicit)
{
  dm_fs_st stFs;
  dm_file iFd = -1;
  char *pcChunk = NULL;
  bf_acp_probe_scan_st stS;
  uint64 u64FileSize = 0u;
  uint64 u64ReadOff = 0u;
  int iOpenRc = 0;

  if ((NULL == pcPath) || ('\0' == pcPath[0]) || (NULL == pu64Offset) || (NULL == pu32Nodes) ||
      (NULL == pu32Explicit))
  {
    return;
  }
  memset(&stFs, 0, sizeof(stFs));
  if (0 != dm_fs_stat(NULL, &stFs, pcPath, NULL))
  {
    dm_fs_req_cleanup(&stFs);
    return;
  }
  u64FileSize = stFs.statbuf.st_size;
  dm_fs_req_cleanup(&stFs);

  if (u64FileSize < *pu64Offset)
  {
    *pu64Offset = 0u;
    *pu32Nodes = 0u;
    *pu32Explicit = 0u;
  }
  if (u64FileSize == *pu64Offset)
  {
    return;
  }

  memset(&stFs, 0, sizeof(stFs));
  iOpenRc = dm_fs_open(NULL, &stFs, pcPath, UV_FS_O_RDONLY, 0, NULL);
  dm_fs_req_cleanup(&stFs);
  if (iOpenRc < 0)
  {
    return;
  }
  iFd = (dm_file)iOpenRc;

  memset(&stS, 0, sizeof(stS));
  pcChunk = (char *)dm_malloc_tag(BF_ACP_PROBE_CHUNK_BYTES, DM_MEM_TAG_SCENARIO);
  stS.pcLine = (char *)dm_malloc_tag(BF_ACP_PROBE_LINE_CAP + 1u, DM_MEM_TAG_SCENARIO);
  if ((NULL == pcChunk) || (NULL == stS.pcLine))
  {
    goto cleanup;
  }

  u64ReadOff = *pu64Offset;
  stS.u64LineStartOff = u64ReadOff;
  stS.pu32Nodes = pu32Nodes;
  stS.pu32Explicit = pu32Explicit;
  for (;;)
  {
    dm_buf_st stBuf = dm_buf_init(pcChunk, BF_ACP_PROBE_CHUNK_BYTES);
    int iRead = 0;
    memset(&stFs, 0, sizeof(stFs));
    iRead = dm_fs_read(NULL, &stFs, iFd, &stBuf, 1u, (int64)u64ReadOff, NULL);
    dm_fs_req_cleanup(&stFs);
    if (iRead <= 0)
    {
      break;
    }
    bf_acp__probe_feed_chunk(&stS, pcChunk, (size_t)iRead, u64ReadOff);
    u64ReadOff += (uint64)iRead;
  }

  if ((DM_FALSE == stS.bLineTooLong) && (stS.uLineLen > 0u))
  {
    while ((stS.uLineLen > 0u) &&
           (('\r' == stS.pcLine[stS.uLineLen - 1u]) || (' ' == stS.pcLine[stS.uLineLen - 1u]) ||
            ('\t' == stS.pcLine[stS.uLineLen - 1u])))
    {
      stS.uLineLen--;
    }
    if ((stS.uLineLen > 0u) && ('}' == stS.pcLine[stS.uLineLen - 1u]))
    {
      stS.pcLine[stS.uLineLen] = '\0';
      bf_acp__probe_scan_line(stS.pcLine, stS.uLineLen, pu32Nodes, pu32Explicit);
      stS.u64LineStartOff = u64ReadOff;
    }
  }
  *pu64Offset = stS.u64LineStartOff;

cleanup:
  if (NULL != stS.pcLine)
  {
    dm_free_tag(stS.pcLine);
  }
  if (NULL != pcChunk)
  {
    dm_free_tag(pcChunk);
  }
  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_close(NULL, &stFs, iFd, NULL);
  dm_fs_req_cleanup(&stFs);
}

#define BF_ACP_PROBE_CACHE_MAX 16u

typedef struct bf_acp_probe_cache_ent
{
  bool_t bUsed;
  char acPath[1024];
  uint64 u64Offset;
  uint64 u64MtimeSec;
  uint64 u64MtimeNsec;
  uint32 u32Nodes;
  uint32 u32Explicit;
  uint64 u64LastTick;
} bf_acp_probe_cache_ent_st;

static bf_acp_probe_cache_ent_st s_astProbeCache[BF_ACP_PROBE_CACHE_MAX];
static uint64 s_u64ProbeCacheTick = 0u;

static bf_acp_probe_cache_ent_st *bf_acp__probe_cache_get(dm_in const char *pcPath)
{
  uint32 u32I = 0u;
  uint32 u32Victim = 0u;
  uint64 u64MinTick = UINT64_MAX;

  s_u64ProbeCacheTick++;
  for (u32I = 0u; u32I < BF_ACP_PROBE_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == s_astProbeCache[u32I].bUsed) &&
        (0 == strcmp(s_astProbeCache[u32I].acPath, pcPath)))
    {
      s_astProbeCache[u32I].u64LastTick = s_u64ProbeCacheTick;
      return &s_astProbeCache[u32I];
    }
    if (DM_FALSE == s_astProbeCache[u32I].bUsed)
    {
      u32Victim = u32I;
      u64MinTick = 0u;
    }
    else if (s_astProbeCache[u32I].u64LastTick < u64MinTick)
    {
      u64MinTick = s_astProbeCache[u32I].u64LastTick;
      u32Victim = u32I;
    }
  }
  memset(&s_astProbeCache[u32Victim], 0, sizeof(s_astProbeCache[u32Victim]));
  s_astProbeCache[u32Victim].bUsed = DM_TRUE;
  bf_acp__copy_str(s_astProbeCache[u32Victim].acPath, sizeof(s_astProbeCache[u32Victim].acPath),
                   pcPath);
  s_astProbeCache[u32Victim].u64LastTick = s_u64ProbeCacheTick;
  return &s_astProbeCache[u32Victim];
}

uint32 bf_acp_probe_agy_compacts(dm_in const char *pcVendor, dm_in const char *pcNativeSessID)
{
  char acPath[1024];
  dm_fs_st stFs;
  bf_acp_probe_cache_ent_st *pstEnt = NULL;
  uint64 u64Size = 0u;
  uint64 u64MSec = 0u;
  uint64 u64MNsec = 0u;

  if (DM_FALSE == bf_acp__probe_resolve_path(pcVendor, pcNativeSessID, acPath, sizeof(acPath)))
  {
    return 0u;
  }
  memset(&stFs, 0, sizeof(stFs));
  if (0 != dm_fs_stat(NULL, &stFs, acPath, NULL))
  {
    dm_fs_req_cleanup(&stFs);
    return 0u;
  }
  u64Size = stFs.statbuf.st_size;
  u64MSec = (uint64)stFs.statbuf.st_mtim.tv_sec;
  u64MNsec = (uint64)stFs.statbuf.st_mtim.tv_nsec;
  dm_fs_req_cleanup(&stFs);

  pstEnt = bf_acp__probe_cache_get(acPath);
  if ((u64Size == pstEnt->u64Offset) && (u64MSec == pstEnt->u64MtimeSec) &&
      (u64MNsec == pstEnt->u64MtimeNsec))
  {
    return (pstEnt->u32Explicit > pstEnt->u32Nodes) ? pstEnt->u32Explicit : pstEnt->u32Nodes;
  }
  if ((u64Size < pstEnt->u64Offset) || (u64Size == pstEnt->u64Offset))
  {
    pstEnt->u64Offset = 0u;
    pstEnt->u32Nodes = 0u;
    pstEnt->u32Explicit = 0u;
  }
  bf_acp__probe_scan_file_incremental(acPath, &pstEnt->u64Offset, &pstEnt->u32Nodes,
                                      &pstEnt->u32Explicit);
  pstEnt->u64MtimeSec = u64MSec;
  pstEnt->u64MtimeNsec = u64MNsec;
  return (pstEnt->u32Explicit > pstEnt->u32Nodes) ? pstEnt->u32Explicit : pstEnt->u32Nodes;
}

void bf_acp_probe_slot_compacts(dm_io bf_acp_slot_st *pstSlot)
{
  uint32 u32Probed = 0u;

  if ((NULL == pstSlot) || ('\0' == pstSlot->acNativeSessID[0]))
  {
    return;
  }
  if ((0 != strcmp(pstSlot->acVendor, "agy")) && (0 != strcmp(pstSlot->acVendor, "codex")))
  {
    return;
  }
  u32Probed = bf_acp_probe_agy_compacts(pstSlot->acVendor, pstSlot->acNativeSessID);
  if (u32Probed > pstSlot->u32CompactCount)
  {
    pstSlot->u32CompactCount = u32Probed;
    pstSlot->u32RedPctStreak = 0u;
    pstSlot->bPreCompactSynced = DM_FALSE;
    pstSlot->u8WatermarkZone = bf_acp__watermark_calc_zone(pstSlot);
    if (pstSlot->i64BotID > 0)
    {
      (void)bf_chat_handoff_compact_sync(pstSlot->i64BotID, pstSlot->i64ConvID, u32Probed);
    }
  }
}
