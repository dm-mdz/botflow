/**
 ******************************************************************************
 * @file    bf_biz_tool_pty.c
 * @brief   B4 PTY 终端双缓冲实现（BF-260：256KB 环形原文 + Clean 行解析与推送）。
 *          从 bf_biz_tool.c 按聚合边界拆出，严守 BF-ARCH-01/03/04/05。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.pty"

#include "bf_biz_tool_output_filter.h"
#include "bf_biz_tool_priv.h"
#include "bf_mem_tags.h"
#include "common/bf_jbuf.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/pty.h>

#include <stdio.h>
#include <string.h>

/* ============================ PTY 终端（BF-260） ============================ */

#define BF_TERM_SECRET_RING_MAX 16u

typedef struct bf__tool_term_sec_entry
{
  char *pcSecret; /* dm_malloc_tag(BF_MEM_TAG_CRYPTO), dm_crypto_zero before free */
  size_t uLen;
} bf__tool_term_sec_entry_st;

typedef struct bf__tool_term_slot
{
  bool_t bUsed;
  bool_t bExited;
  uint32 u32TermID;
  int64 i64ProjID;
  bf_proc_h hProc;
  int iPid;
  uint8 *pu8RawRing; /* 固定 256 KB 环形缓冲，零热路径 realloc */
  uint64 u64ByteOffset;
  uint32 u32CleanCount;
  uint32 u32CleanHead;
  char aacCleanCmds[BF_TERM_CLEAN_CMD_SLOTS][BF_TERM_CLEAN_CMD_CAP];
  char acCurLine[BF_TERM_CLEAN_CMD_CAP];
  size_t uCurLineLen;
  uint8 u8EscState; /* 0=normal, 1=ESC, 2=CSI, 3=OSC, 4=OSC_ESC */
  bool_t bAltScreen;
  char acCsiBuf[32];
  size_t uCsiLen;
  char acOscBuf[32];
  size_t uOscLen;
  bool_t bHasExitCode;
  int32 i32LastExitCode;
  bool_t bLastCmdIsDiff;
  bool_t bHasScrubber;
  bf_vault_scrubber_st stScrubber;
  bf__tool_term_sec_entry_st astSecretRing[BF_TERM_SECRET_RING_MAX];
  uint32 u32SecretRingHead;
  uint32 u32SecretRingCount;
} bf__tool_term_slot_st;

static bf__tool_term_slot_st g_astTerms[BF_TERM_MAX];
static uint32 g_u32NextTermID = 1u;

static void bf__tool_term_commit_clean_line(dm_io bf__tool_term_slot_st *pstS)
{
  size_t uLen = pstS->uCurLineLen;

  while ((uLen > 0u) &&
         ((' ' == pstS->acCurLine[uLen - 1u]) || ('\r' == pstS->acCurLine[uLen - 1u]) ||
          ('\t' == pstS->acCurLine[uLen - 1u])))
  {
    uLen--;
  }
  pstS->acCurLine[uLen] = '\0';
  if (uLen > 0u)
  {
    uint32 u32Idx = (pstS->u32CleanHead + pstS->u32CleanCount) % BF_TERM_CLEAN_CMD_SLOTS;
    if (pstS->u32CleanCount == BF_TERM_CLEAN_CMD_SLOTS)
    {
      u32Idx = pstS->u32CleanHead;
      pstS->u32CleanHead = (pstS->u32CleanHead + 1u) % BF_TERM_CLEAN_CMD_SLOTS;
    }
    else
    {
      pstS->u32CleanCount++;
    }
    bf_str_copy(pstS->aacCleanCmds[u32Idx], sizeof(pstS->aacCleanCmds[u32Idx]), pstS->acCurLine);
  }
  pstS->uCurLineLen = 0u;
  pstS->acCurLine[0] = '\0';
}

static void bf__tool_term_handle_osc(dm_io bf__tool_term_slot_st *pstS)
{
  pstS->acOscBuf[pstS->uOscLen] = '\0';
  if (0 != strncmp(pstS->acOscBuf, "133;", 4u))
  {
    return;
  }
  if ('C' == pstS->acOscBuf[4])
  {
    pstS->bHasExitCode = DM_FALSE;
  }
  else if (('D' == pstS->acOscBuf[4]) && (';' == pstS->acOscBuf[5]))
  {
    pstS->bHasExitCode = DM_TRUE;
    pstS->i32LastExitCode = (int32)strtol(pstS->acOscBuf + 6, NULL, 10);
  }
  bf__tool_term_commit_clean_line(pstS);
}

static void bf__tool_term_parse_clean(dm_io bf__tool_term_slot_st *pstS, dm_in const uint8 *pu8Data,
                                      dm_in uint32 u32Len)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < u32Len; u32I++)
  {
    uint8 u8C = pu8Data[u32I];

    if (0u == pstS->u8EscState)
    {
      if (0x1Bu == u8C)
      {
        pstS->u8EscState = 1u;
      }
      else if ('\n' == u8C)
      {
        if (DM_FALSE == pstS->bAltScreen)
        {
          bf__tool_term_commit_clean_line(pstS);
        }
      }
      else if (('\r' != u8C) && (u8C >= 0x20u) && (0x7Fu != u8C))
      {
        if ((DM_FALSE == pstS->bAltScreen) && (pstS->uCurLineLen + 1u < sizeof(pstS->acCurLine)))
        {
          pstS->acCurLine[pstS->uCurLineLen++] = (char)u8C;
          pstS->acCurLine[pstS->uCurLineLen] = '\0';
        }
      }
    }
    else if (1u == pstS->u8EscState)
    {
      if ('[' == u8C)
      {
        pstS->u8EscState = 2u;
        pstS->uCsiLen = 0u;
      }
      else if (']' == u8C)
      {
        pstS->u8EscState = 3u;
        pstS->uOscLen = 0u;
      }
      else
      {
        pstS->u8EscState = 0u;
      }
    }
    else if (2u == pstS->u8EscState)
    {
      if ((u8C >= 0x40u) && (u8C <= 0x7Eu))
      {
        pstS->acCsiBuf[pstS->uCsiLen] = '\0';
        if ((0 == strcmp(pstS->acCsiBuf, "?1049")) && ('h' == u8C))
        {
          pstS->bAltScreen = DM_TRUE;
        }
        else if ((0 == strcmp(pstS->acCsiBuf, "?1049")) && ('l' == u8C))
        {
          pstS->bAltScreen = DM_FALSE;
        }
        pstS->u8EscState = 0u;
      }
      else if (pstS->uCsiLen + 1u < sizeof(pstS->acCsiBuf))
      {
        pstS->acCsiBuf[pstS->uCsiLen++] = (char)u8C;
      }
    }
    else if (3u == pstS->u8EscState)
    {
      if (0x07u == u8C)
      {
        bf__tool_term_handle_osc(pstS);
        pstS->u8EscState = 0u;
      }
      else if (0x1Bu == u8C)
      {
        pstS->u8EscState = 4u;
      }
      else if (pstS->uOscLen + 1u < sizeof(pstS->acOscBuf))
      {
        pstS->acOscBuf[pstS->uOscLen++] = (char)u8C;
      }
    }
    else
    {
      if ('\\' == u8C)
      {
        bf__tool_term_handle_osc(pstS);
      }
      pstS->u8EscState = 0u;
    }
  }
}

static void bf__tool_term_on_out(dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                                 dm_io void *pvUser)
{
  uint32 u32TermID = (uint32)(uintptr_t)pvUser;
  (void)bf_biz_tool_term_feed_output(u32TermID, pu8Data, u32Len);
}

#define BF_TOOL_TOPIC_TERM_STREAM 10u

static void bf__tool_term_emit_chunk_push(dm_in uint32 u32TermID, dm_in int64 i64ProjID,
                                          dm_in uint64 u64ByteOffset, dm_in const uint8 *pu8Data,
                                          dm_in uint32 u32Len)
{
  /* 逐字节安全 JSON 字符串转义：最大 6x 膨胀（\u00xx），外加固定 JSON 包装头尾 128B */
  size_t uMaxCap = ((size_t)u32Len * 6u) + 160u;
  char *pcJson = NULL;
  size_t uPos = 0u;
  uint32 u32I = 0u;
  int iHead = 0;

  if ((0u == u32TermID) || (NULL == pu8Data) || (0u == u32Len))
  {
    return;
  }
  pcJson = (char *)dm_malloc_tag(uMaxCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcJson)
  {
    return;
  }
  iHead =
      snprintf(pcJson, uMaxCap,
               "{\"term_id\":%u,\"proj_id\":%lld,\"offset\":%llu,\"byte_offset\":%llu,\"data\":\"",
               (unsigned)u32TermID, (long long)i64ProjID, (unsigned long long)u64ByteOffset,
               (unsigned long long)u64ByteOffset);
  if ((iHead <= 0) || ((size_t)iHead >= uMaxCap))
  {
    dm_free_tag(pcJson);
    return;
  }
  uPos = (size_t)iHead;
  for (u32I = 0u; (u32I < u32Len) && ((uPos + 8u) < uMaxCap); u32I++)
  {
    uint8 u8Ch = pu8Data[u32I];
    if ('"' == u8Ch)
    {
      pcJson[uPos++] = '\\';
      pcJson[uPos++] = '"';
    }
    else if ('\\' == u8Ch)
    {
      pcJson[uPos++] = '\\';
      pcJson[uPos++] = '\\';
    }
    else if ('\n' == u8Ch)
    {
      pcJson[uPos++] = '\\';
      pcJson[uPos++] = 'n';
    }
    else if ('\r' == u8Ch)
    {
      pcJson[uPos++] = '\\';
      pcJson[uPos++] = 'r';
    }
    else if ('\t' == u8Ch)
    {
      pcJson[uPos++] = '\\';
      pcJson[uPos++] = 't';
    }
    else if (u8Ch < 0x20u)
    {
      static const char s_acHex[] = "0123456789abcdef";
      pcJson[uPos++] = '\\';
      pcJson[uPos++] = 'u';
      pcJson[uPos++] = '0';
      pcJson[uPos++] = '0';
      pcJson[uPos++] = s_acHex[(u8Ch >> 4u) & 0x0Fu];
      pcJson[uPos++] = s_acHex[u8Ch & 0x0Fu];
    }
    else
    {
      pcJson[uPos++] = (char)u8Ch;
    }
  }
  if ((uPos + 3u) < uMaxCap)
  {
    pcJson[uPos++] = '"';
    pcJson[uPos++] = '}';
    pcJson[uPos] = '\0';
    (void)push_emit(BF_TOOL_TOPIC_TERM_STREAM, "term.output", pcJson, (uint32)uPos);
  }
  dm_free_tag(pcJson);
}

static void bf__tool_term_append_ring_locked(dm_io bf__tool_term_slot_st *pstS,
                                             dm_in const uint8 *pu8Data, dm_in uint32 u32Len)
{
  if ((NULL == pstS) || (NULL == pstS->pu8RawRing) || (NULL == pu8Data) || (0u == u32Len))
  {
    return;
  }
  if (u32Len >= BF_TERM_RAW_RING_BYTES)
  {
    const uint8 *pu8Tail = pu8Data + (u32Len - BF_TERM_RAW_RING_BYTES);
    uint32 u32StartPos = (uint32)((pstS->u64ByteOffset + (uint64)u32Len) % BF_TERM_RAW_RING_BYTES);
    uint32 u32First = BF_TERM_RAW_RING_BYTES - u32StartPos;
    memcpy(pstS->pu8RawRing + u32StartPos, pu8Tail, u32First);
    if (u32StartPos > 0u)
    {
      memcpy(pstS->pu8RawRing, pu8Tail + u32First, u32StartPos);
    }
    pstS->u64ByteOffset += (uint64)u32Len;
  }
  else
  {
    uint32 u32Pos = (uint32)(pstS->u64ByteOffset % BF_TERM_RAW_RING_BYTES);
    uint32 u32First = BF_TERM_RAW_RING_BYTES - u32Pos;
    if (u32First >= u32Len)
    {
      memcpy(pstS->pu8RawRing + u32Pos, pu8Data, u32Len);
    }
    else
    {
      memcpy(pstS->pu8RawRing + u32Pos, pu8Data, u32First);
      memcpy(pstS->pu8RawRing, pu8Data + u32First, u32Len - u32First);
    }
    pstS->u64ByteOffset += (uint64)u32Len;
  }
  bf__tool_term_parse_clean(pstS, pu8Data, u32Len);
}

static void bf__tool_term_wipe_scrubber_locked(dm_io bf__tool_term_slot_st *pstS)
{
  uint32 u32I = 0u;

  if (NULL == pstS)
  {
    return;
  }
  if (DM_TRUE == pstS->bHasScrubber)
  {
    bf_vault_scrubber_fini(&pstS->stScrubber);
    pstS->bHasScrubber = DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_TERM_SECRET_RING_MAX; u32I++)
  {
    if (NULL != pstS->astSecretRing[u32I].pcSecret)
    {
      dm_crypto_zero(pstS->astSecretRing[u32I].pcSecret, pstS->astSecretRing[u32I].uLen + 1u);
      dm_free_tag(pstS->astSecretRing[u32I].pcSecret);
      pstS->astSecretRing[u32I].pcSecret = NULL;
      pstS->astSecretRing[u32I].uLen = 0u;
    }
  }
  pstS->u32SecretRingHead = 0u;
  pstS->u32SecretRingCount = 0u;
}

static void bf__tool_term_on_exit(dm_in int iExitCode, dm_in int iSig, dm_io void *pvUser)
{
  uint32 u32TermID = (uint32)(uintptr_t)pvUser;
  uint32 u32I = 0u;
  int64 i64ProjID = 0;
  uint64 u64FlushOffset = 0u;
  bf_jbuf_st stTail;
  char acExitJson[160];
  int iEffCode = (0 != iSig) ? (128 + iSig) : iExitCode;

  memset(&stTail, 0, sizeof(stTail));
  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TERM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTerms[u32I].bUsed) && (g_astTerms[u32I].u32TermID == u32TermID))
    {
      bf__tool_term_slot_st *pstS = &g_astTerms[u32I];
      i64ProjID = pstS->i64ProjID;
      if ((DM_TRUE == pstS->bHasScrubber) && (pstS->stScrubber.uTailLen > 0u) &&
          (DM_OK == bf_jbuf_init(&stTail, pstS->stScrubber.uTailLen + 64u, DM_MEM_TAG_SCENARIO)))
      {
        if ((DM_OK == bf_vault_scrubber_flush(&pstS->stScrubber, &stTail)) && (stTail.uLen > 0u))
        {
          bf__tool_term_append_ring_locked(pstS, (const uint8 *)stTail.pcBuf, (uint32)stTail.uLen);
          u64FlushOffset = pstS->u64ByteOffset;
        }
      }
      pstS->bExited = DM_TRUE;
      pstS->bHasExitCode = DM_TRUE;
      pstS->i32LastExitCode = (int32)iEffCode;
      pstS->hProc = BF_PROC_H_INVALID;
      pstS->iPid = 0;
      break;
    }
  }
  dm_mutex_unlock(&g_stBizTool.stLock);

  if ((NULL != stTail.pcBuf) && (stTail.uLen > 0u))
  {
    bf__tool_term_emit_chunk_push(u32TermID, i64ProjID, u64FlushOffset, (const uint8 *)stTail.pcBuf,
                                  (uint32)stTail.uLen);
  }
  bf_jbuf_fini(&stTail);
  (void)snprintf(acExitJson, sizeof(acExitJson),
                 "{\"term_id\":%u,\"proj_id\":%lld,\"exited\":true,\"exit_code\":%d}",
                 (unsigned)u32TermID, (long long)i64ProjID, iEffCode);
  (void)push_emit(BF_TOOL_TOPIC_TERM_STREAM, "term.exit", acExitJson, (uint32)strlen(acExitJson));
}

static bool_t bf__tool_is_managed_ws_path(dm_in const char *pcPath)
{
  char acPref[512];
  size_t uPrefLen = 0u;
  int iN = 0;

  if ((NULL == pcPath) || ('\0' == pcPath[0]) || ('\0' == g_stBizTool.acDataDir[0]))
  {
    return DM_FALSE;
  }
  if (NULL != strstr(pcPath, ".."))
  {
    return DM_FALSE;
  }
  iN = snprintf(acPref, sizeof(acPref), "%s/workspaces", g_stBizTool.acDataDir);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acPref)))
  {
    return DM_FALSE;
  }
  uPrefLen = (size_t)iN;
  if (0 != strncmp(pcPath, acPref, uPrefLen))
  {
    return DM_FALSE;
  }
  return (('\0' == pcPath[uPrefLen]) || ('/' == pcPath[uPrefLen]) || ('\\' == pcPath[uPrefLen]))
             ? DM_TRUE
             : DM_FALSE;
}

static int bf__tool_prepare_term_cwd(dm_in const char *pcReqCwd, dm_out char *pcOutCwd,
                                     dm_in size_t uCap)
{
  if ((NULL == pcOutCwd) || (0u == uCap))
  {
    return DM_INVALID;
  }
  pcOutCwd[0] = '\0';
  if ((NULL == pcReqCwd) || ('\0' == pcReqCwd[0]))
  {
    if ('\0' != g_stBizTool.acDataDir[0])
    {
      int iN = snprintf(pcOutCwd, uCap, "%s/workspaces/demo", g_stBizTool.acDataDir);
      if ((iN > 0) && ((size_t)iN < uCap))
      {
        (void)dm_fs_mkdir_p(pcOutCwd, 0755);
        if (DM_FALSE == bf__tool_path_is_dir(pcOutCwd))
        {
          pcOutCwd[0] = '\0';
        }
      }
    }
    return DM_OK;
  }
  if (DM_TRUE == bf__tool_path_is_dir(pcReqCwd))
  {
    bf_str_copy(pcOutCwd, uCap, pcReqCwd);
    return DM_OK;
  }
  if ((DM_TRUE == bf__tool_is_managed_ws_path(pcReqCwd)) &&
      (DM_OK == dm_fs_mkdir_p(pcReqCwd, 0755)) && (DM_TRUE == bf__tool_path_is_dir(pcReqCwd)))
  {
    bf_str_copy(pcOutCwd, uCap, pcReqCwd);
    return DM_OK;
  }
  return BF_PROC_E_BAD_CWD;
}

int bf_biz_tool_term_open(dm_in const bf_tool_term_open_req_st *pstReq,
                          dm_out bf_tool_term_info_st *pstOut)
{
  uint16 u16Cols = 100u;
  uint16 u16Rows = 24u;
  int32 i32Slot = -1;
  uint32 u32I = 0u;
  uint32 u32TermID = 0u;
  uint8 *pu8Ring = NULL;
  bf_proc_spawn_opt_st stSpawn;
  bf_proc_h hProc = BF_PROC_H_INVALID;
  bf_proc_info_st astList[BF_PROC_MAX];
  uint32 u32ListCnt = 0u;
  int iPid = 0;
  char acEffCwd[512];
  int iRc = DM_OK;

  if ((DM_FALSE == g_stBizTool.bInited) || (NULL == pstReq) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  if (0u != pstReq->u16Cols)
  {
    u16Cols = pstReq->u16Cols;
  }
  if (0u != pstReq->u16Rows)
  {
    u16Rows = pstReq->u16Rows;
  }
  if ((u16Cols < DM_PTY_COLS_MIN) || (u16Cols > DM_PTY_COLS_MAX) || (u16Rows < DM_PTY_ROWS_MIN) ||
      (u16Rows > DM_PTY_ROWS_MAX))
  {
    return DM_INVALID;
  }
  iRc = bf__tool_prepare_term_cwd(pstReq->pcCwd, acEffCwd, sizeof(acEffCwd));
  if (DM_OK != iRc)
  {
    return iRc;
  }

  pu8Ring = (uint8 *)dm_malloc_tag(BF_TERM_RAW_RING_BYTES, DM_MEM_TAG_SCENARIO);
  if (NULL == pu8Ring)
  {
    return DM_ALLOC;
  }

  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TERM_MAX; u32I++)
  {
    if (DM_FALSE == g_astTerms[u32I].bUsed)
    {
      i32Slot = (int32)u32I;
      break;
    }
  }
  if (i32Slot < 0)
  {
    dm_mutex_unlock(&g_stBizTool.stLock);
    dm_free_tag(pu8Ring);
    return BF_PROC_E_FULL;
  }
  u32TermID = g_u32NextTermID++;
  if (0u == u32TermID)
  {
    u32TermID = g_u32NextTermID++;
  }
  memset(&g_astTerms[i32Slot], 0, sizeof(g_astTerms[i32Slot]));
  g_astTerms[i32Slot].bUsed = DM_TRUE;
  g_astTerms[i32Slot].u32TermID = u32TermID;
  g_astTerms[i32Slot].i64ProjID = pstReq->i64ProjID;
  g_astTerms[i32Slot].pu8RawRing = pu8Ring;
  dm_mutex_unlock(&g_stBizTool.stLock);

  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.pcLabel = "tool.term";
  if ((NULL != pstReq->pcProgram) && ('\0' != pstReq->pcProgram[0]) &&
      (0 != strcmp(pstReq->pcProgram, "@shell")))
  {
    stSpawn.pcProgram = pstReq->pcProgram;
  }
  stSpawn.pcCwd = ('\0' != acEffCwd[0]) ? acEffCwd : NULL;
  stSpawn.u8Kind = BF_PROC_OWNED;
  stSpawn.bPty = (DM_FALSE == pstReq->bPty) ? DM_FALSE : DM_TRUE;
  stSpawn.u16Cols = u16Cols;
  stSpawn.u16Rows = u16Rows;
  stSpawn.pfOut = bf__tool_term_on_out;
  stSpawn.pfExit = bf__tool_term_on_exit;
  stSpawn.pvUser = (void *)(uintptr_t)u32TermID;

  iRc = proc_spawn_managed(&stSpawn, &hProc);
  if (DM_OK != iRc)
  {
    dm_mutex_lock(&g_stBizTool.stLock);
    g_astTerms[i32Slot].bUsed = DM_FALSE;
    g_astTerms[i32Slot].pu8RawRing = NULL;
    dm_mutex_unlock(&g_stBizTool.stLock);
    dm_free_tag(pu8Ring);
    return iRc;
  }

  if (DM_OK == proc_list(astList, BF_PROC_MAX, &u32ListCnt))
  {
    for (u32I = 0u; u32I < u32ListCnt; u32I++)
    {
      if (astList[u32I].hProc == hProc)
      {
        iPid = astList[u32I].iPid;
        break;
      }
    }
  }

  dm_mutex_lock(&g_stBizTool.stLock);
  if ((DM_TRUE == g_astTerms[i32Slot].bUsed) && (g_astTerms[i32Slot].u32TermID == u32TermID) &&
      (DM_FALSE == g_astTerms[i32Slot].bExited))
  {
    g_astTerms[i32Slot].hProc = hProc;
    g_astTerms[i32Slot].iPid = iPid;
  }
  else
  {
    iPid = 0;
  }
  dm_mutex_unlock(&g_stBizTool.stLock);

  pstOut->u32TermID = u32TermID;
  pstOut->iPid = iPid;
  return DM_OK;
}

int bf_biz_tool_term_owner_proj(dm_in uint32 u32TermID, dm_out int64 *pi64ProjIDOut)
{
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;

  if ((0u == u32TermID) || (NULL == pi64ProjIDOut))
  {
    return DM_INVALID;
  }
  *pi64ProjIDOut = 0;
  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TERM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTerms[u32I].bUsed) && (g_astTerms[u32I].u32TermID == u32TermID))
    {
      *pi64ProjIDOut = g_astTerms[u32I].i64ProjID;
      iRc = DM_OK;
      break;
    }
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
  return iRc;
}

int bf_biz_tool_term_write(dm_in uint32 u32TermID, dm_in const void *pvData, dm_in uint32 u32Len)
{
  bf_proc_h hProc = BF_PROC_H_INVALID;
  uint32 u32I = 0u;

  if ((0u == u32TermID) || (NULL == pvData) || (0u == u32Len))
  {
    return DM_INVALID;
  }
  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TERM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTerms[u32I].bUsed) && (g_astTerms[u32I].u32TermID == u32TermID))
    {
      hProc = g_astTerms[u32I].hProc;
      break;
    }
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
  if (BF_PROC_H_INVALID == hProc)
  {
    return DM_NOT_FOUND;
  }
  return proc_write(hProc, pvData, u32Len);
}

static int bf__tool_term_rebuild_scrubber_locked(dm_io bf__tool_term_slot_st *pstS)
{
  bf_vault_scrubber_st stNew;
  char *pcSavedTail = NULL;
  size_t uSavedTailLen = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  memset(&stNew, 0, sizeof(stNew));
  if ((DM_TRUE == pstS->bHasScrubber) && (NULL != pstS->stScrubber.pcTail) &&
      (pstS->stScrubber.uTailLen > 0u))
  {
    uSavedTailLen = pstS->stScrubber.uTailLen;
    pcSavedTail = (char *)dm_malloc_tag(uSavedTailLen + 1u, BF_MEM_TAG_CRYPTO);
    if (NULL == pcSavedTail)
    {
      return DM_ALLOC;
    }
    memcpy(pcSavedTail, pstS->stScrubber.pcTail, uSavedTailLen + 1u);
  }
  for (u32I = 0u; (u32I < pstS->u32SecretRingCount) && (DM_OK == iRc); u32I++)
  {
    uint32 u32Idx = (pstS->u32SecretRingHead + u32I) % BF_TERM_SECRET_RING_MAX;
    const bf__tool_term_sec_entry_st *pstE = &pstS->astSecretRing[u32Idx];
    if ((NULL != pstE->pcSecret) && (pstE->uLen > 0u))
    {
      iRc = bf_vault_scrubber_add(&stNew, pstE->pcSecret, pstE->uLen);
    }
  }
  if ((DM_OK == iRc) && (NULL != pcSavedTail))
  {
    stNew.pcTail = pcSavedTail;
    stNew.uTailCap = uSavedTailLen + 1u;
    stNew.uTailLen = uSavedTailLen;
    pcSavedTail = NULL;
  }
  if (NULL != pcSavedTail)
  {
    dm_crypto_zero(pcSavedTail, uSavedTailLen + 1u);
    dm_free_tag(pcSavedTail);
  }
  if (DM_OK != iRc)
  {
    bf_vault_scrubber_fini(&stNew);
    return iRc;
  }
  if (DM_TRUE == pstS->bHasScrubber)
  {
    bf_vault_scrubber_fini(&pstS->stScrubber);
  }
  pstS->stScrubber = stNew;
  pstS->bHasScrubber = DM_TRUE;
  return DM_OK;
}

int bf_biz_tool_term_register_secret(dm_in uint32 u32TermID, dm_in const char *pcSecret,
                                     dm_in size_t uSecretLen)
{
  uint32 u32I = 0u;
  bf__tool_term_slot_st *pstS = NULL;
  size_t uTrimLen = uSecretLen;
  char *pcCopy = NULL;
  int iRc = DM_OK;

  if ((0u == u32TermID) || (NULL == pcSecret) || (0u == uSecretLen) ||
      (uSecretLen > BF_SEC_SECRET_LARGE_MAX))
  {
    return DM_INVALID;
  }
  while ((uTrimLen > 0u) &&
         (('\n' == pcSecret[uTrimLen - 1u]) || ('\r' == pcSecret[uTrimLen - 1u])))
  {
    uTrimLen--;
  }
  if (0u == uTrimLen)
  {
    return DM_INVALID;
  }
  pcCopy = (char *)dm_malloc_tag(uTrimLen + 1u, BF_MEM_TAG_CRYPTO);
  if (NULL == pcCopy)
  {
    return DM_ALLOC;
  }
  memcpy(pcCopy, pcSecret, uTrimLen);
  pcCopy[uTrimLen] = '\0';

  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TERM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTerms[u32I].bUsed) && (g_astTerms[u32I].u32TermID == u32TermID))
    {
      pstS = &g_astTerms[u32I];
      break;
    }
  }
  if (NULL == pstS)
  {
    dm_mutex_unlock(&g_stBizTool.stLock);
    dm_crypto_zero(pcCopy, uTrimLen + 1u);
    dm_free_tag(pcCopy);
    return DM_NOT_FOUND;
  }
  if (pstS->u32SecretRingCount < BF_TERM_SECRET_RING_MAX)
  {
    uint32 u32Idx = (pstS->u32SecretRingHead + pstS->u32SecretRingCount) % BF_TERM_SECRET_RING_MAX;
    if (DM_FALSE == pstS->bHasScrubber)
    {
      iRc = bf_vault_scrubber_init(&pstS->stScrubber, pcCopy, uTrimLen);
      if (DM_OK == iRc)
      {
        pstS->bHasScrubber = DM_TRUE;
      }
    }
    else
    {
      iRc = bf_vault_scrubber_add(&pstS->stScrubber, pcCopy, uTrimLen);
    }
    if (DM_OK == iRc)
    {
      pstS->astSecretRing[u32Idx].pcSecret = pcCopy;
      pstS->astSecretRing[u32Idx].uLen = uTrimLen;
      pstS->u32SecretRingCount++;
      pcCopy = NULL;
    }
  }
  else
  {
    uint32 u32Evict = pstS->u32SecretRingHead;
    if (NULL != pstS->astSecretRing[u32Evict].pcSecret)
    {
      dm_crypto_zero(pstS->astSecretRing[u32Evict].pcSecret,
                     pstS->astSecretRing[u32Evict].uLen + 1u);
      dm_free_tag(pstS->astSecretRing[u32Evict].pcSecret);
    }
    pstS->astSecretRing[u32Evict].pcSecret = pcCopy;
    pstS->astSecretRing[u32Evict].uLen = uTrimLen;
    pstS->u32SecretRingHead = (pstS->u32SecretRingHead + 1u) % BF_TERM_SECRET_RING_MAX;
    pcCopy = NULL;
    iRc = bf__tool_term_rebuild_scrubber_locked(pstS);
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
  if (NULL != pcCopy)
  {
    dm_crypto_zero(pcCopy, uTrimLen + 1u);
    dm_free_tag(pcCopy);
  }
  return iRc;
}

int bf_biz_tool_term_resize(dm_in uint32 u32TermID, dm_in uint16 u16Cols, dm_in uint16 u16Rows)
{
  bf_proc_h hProc = BF_PROC_H_INVALID;
  uint32 u32I = 0u;

  if ((0u == u32TermID) || (u16Cols < DM_PTY_COLS_MIN) || (u16Cols > DM_PTY_COLS_MAX) ||
      (u16Rows < DM_PTY_ROWS_MIN) || (u16Rows > DM_PTY_ROWS_MAX))
  {
    return DM_INVALID;
  }
  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TERM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTerms[u32I].bUsed) && (g_astTerms[u32I].u32TermID == u32TermID))
    {
      hProc = g_astTerms[u32I].hProc;
      break;
    }
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
  if (BF_PROC_H_INVALID == hProc)
  {
    return DM_NOT_FOUND;
  }
  return proc_resize(hProc, u16Cols, u16Rows);
}

int bf_biz_tool_term_close(dm_in uint32 u32TermID)
{
  bf_proc_h hProc = BF_PROC_H_INVALID;
  uint8 *pu8Ring = NULL;
  uint32 u32I = 0u;
  bool_t bFound = DM_FALSE;

  if (0u == u32TermID)
  {
    return DM_INVALID;
  }
  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TERM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTerms[u32I].bUsed) && (g_astTerms[u32I].u32TermID == u32TermID))
    {
      hProc = g_astTerms[u32I].hProc;
      pu8Ring = g_astTerms[u32I].pu8RawRing;
      bf__tool_term_wipe_scrubber_locked(&g_astTerms[u32I]);
      dm_crypto_zero(&g_astTerms[u32I], sizeof(g_astTerms[u32I]));
      bFound = DM_TRUE;
      break;
    }
  }
  dm_mutex_unlock(&g_stBizTool.stLock);

  if (DM_FALSE == bFound)
  {
    return DM_NOT_FOUND;
  }
  if (BF_PROC_H_INVALID != hProc)
  {
    (void)proc_stop(hProc);
  }
  if (NULL != pu8Ring)
  {
    dm_crypto_zero(pu8Ring, BF_TERM_RAW_RING_BYTES);
    dm_free_tag(pu8Ring);
  }
  return DM_OK;
}

int bf_biz_tool_term_feed_output(dm_in uint32 u32TermID, dm_in const uint8 *pu8Data,
                                 dm_in uint32 u32Len)
{
  uint32 u32I = 0u;
  bf__tool_term_slot_st *pstS = NULL;
  uint64 u64NewOffset = 0u;
  int64 i64ProjID = 0;
  bool_t bScrubbed = DM_FALSE;
  bf_jbuf_st stScrubBuf;
  const uint8 *pu8Emit = pu8Data;
  uint32 u32EmitLen = u32Len;

  if ((0u == u32TermID) || (NULL == pu8Data))
  {
    return DM_INVALID;
  }
  if (0u == u32Len)
  {
    return DM_OK;
  }
  memset(&stScrubBuf, 0, sizeof(stScrubBuf));
  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TERM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTerms[u32I].bUsed) && (g_astTerms[u32I].u32TermID == u32TermID))
    {
      pstS = &g_astTerms[u32I];
      break;
    }
  }
  if ((NULL == pstS) || (NULL == pstS->pu8RawRing))
  {
    dm_mutex_unlock(&g_stBizTool.stLock);
    return DM_NOT_FOUND;
  }

  if (DM_TRUE == pstS->bHasScrubber)
  {
    int iScrubRc = bf_jbuf_init(&stScrubBuf, (size_t)u32Len + 64u, DM_MEM_TAG_SCENARIO);
    bScrubbed = DM_TRUE;
    if (DM_OK == iScrubRc)
    {
      iScrubRc = bf_vault_scrubber_feed_prefix_hold(&pstS->stScrubber, (const char *)pu8Data,
                                                    (size_t)u32Len, &stScrubBuf);
    }
    if (DM_OK == iScrubRc)
    {
      pu8Emit = (NULL != stScrubBuf.pcBuf) ? (const uint8 *)stScrubBuf.pcBuf : (const uint8 *)"";
      u32EmitLen = (uint32)stScrubBuf.uLen;
    }
    else
    {
      /* Fail-closed on OOM: NEVER emit raw unscrubbed PTY bytes */
      pu8Emit = (const uint8 *)BF_VAULT_SCRUB_TOKEN;
      u32EmitLen = (uint32)strlen(BF_VAULT_SCRUB_TOKEN);
    }
  }
  if (u32EmitLen > 0u)
  {
    bf__tool_term_append_ring_locked(pstS, pu8Emit, u32EmitLen);
  }
  u64NewOffset = pstS->u64ByteOffset;
  i64ProjID = pstS->i64ProjID;
  dm_mutex_unlock(&g_stBizTool.stLock);

  if (u32EmitLen > 0u)
  {
    bf__tool_term_emit_chunk_push(u32TermID, i64ProjID, u64NewOffset, pu8Emit, u32EmitLen);
  }
  if (DM_TRUE == bScrubbed)
  {
    bf_jbuf_fini(&stScrubBuf);
  }
  return DM_OK;
}

int bf_biz_tool_term_history(dm_in uint32 u32TermID, dm_in uint64 u64SinceOffset,
                             dm_out bf_tool_term_history_st *pstOut)
{
  uint32 u32I = 0u;
  bf__tool_term_slot_st *pstS = NULL;
  uint64 u64Earliest = 0u;
  uint64 u64From = 0u;
  size_t uCopyLen = 0u;
  char *pcBuf = NULL;

  if ((0u == u32TermID) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TERM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTerms[u32I].bUsed) && (g_astTerms[u32I].u32TermID == u32TermID))
    {
      pstS = &g_astTerms[u32I];
      break;
    }
  }
  if ((NULL == pstS) || (NULL == pstS->pu8RawRing))
  {
    dm_mutex_unlock(&g_stBizTool.stLock);
    return DM_NOT_FOUND;
  }

  u64Earliest = (pstS->u64ByteOffset > (uint64)BF_TERM_RAW_RING_BYTES)
                    ? (pstS->u64ByteOffset - (uint64)BF_TERM_RAW_RING_BYTES)
                    : 0u;
  u64From = (u64SinceOffset < u64Earliest) ? u64Earliest : u64SinceOffset;
  if (u64From > pstS->u64ByteOffset)
  {
    u64From = pstS->u64ByteOffset;
  }
  uCopyLen = (size_t)(pstS->u64ByteOffset - u64From);

  pcBuf = (char *)dm_malloc_tag(uCopyLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    dm_mutex_unlock(&g_stBizTool.stLock);
    return DM_ALLOC;
  }
  if (uCopyLen > 0u)
  {
    uint32 u32Start = (uint32)(u64From % BF_TERM_RAW_RING_BYTES);
    uint32 u32First = BF_TERM_RAW_RING_BYTES - u32Start;
    if ((size_t)u32First >= uCopyLen)
    {
      memcpy(pcBuf, pstS->pu8RawRing + u32Start, uCopyLen);
    }
    else
    {
      memcpy(pcBuf, pstS->pu8RawRing + u32Start, u32First);
      memcpy(pcBuf + u32First, pstS->pu8RawRing, uCopyLen - (size_t)u32First);
    }
  }
  pcBuf[uCopyLen] = '\0';

  pstOut->pcRawRing = pcBuf;
  pstOut->uRawLen = uCopyLen;
  pstOut->u64ByteOffset = pstS->u64ByteOffset;
  pstOut->u32CleanCmdCount = pstS->u32CleanCount;
  pstOut->bHasExitCode = pstS->bHasExitCode;
  pstOut->i32LastExitCode = pstS->i32LastExitCode;
  pstOut->bLastCmdIsDiff = pstS->bLastCmdIsDiff;
  for (u32I = 0u; u32I < pstS->u32CleanCount; u32I++)
  {
    uint32 u32Idx = (pstS->u32CleanHead + u32I) % BF_TERM_CLEAN_CMD_SLOTS;
    bf_str_copy(pstOut->aacCleanCmds[u32I], sizeof(pstOut->aacCleanCmds[u32I]),
                pstS->aacCleanCmds[u32Idx]);
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
  return DM_OK;
}

int bf_biz_tool_term_set_diff_hint(dm_in uint32 u32TermID, dm_in bool_t bIsDiff)
{
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;
  if (0u == u32TermID)
    return DM_INVALID;
  dm_mutex_lock(&g_stBizTool.stLock);
  for (u32I = 0u; u32I < BF_TERM_MAX; u32I++)
  {
    if ((DM_TRUE == g_astTerms[u32I].bUsed) && (g_astTerms[u32I].u32TermID == u32TermID))
    {
      g_astTerms[u32I].bLastCmdIsDiff = bIsDiff;
      iRc = DM_OK;
      break;
    }
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
  return iRc;
}

void bf_biz_tool_term_history_free(dm_io bf_tool_term_history_st *pstHist)
{
  if (NULL == pstHist)
  {
    return;
  }
  if (NULL != pstHist->pcRawRing)
  {
    dm_free_tag(pstHist->pcRawRing);
    pstHist->pcRawRing = NULL;
  }
  pstHist->uRawLen = 0u;
}

void bf__tool_term_fini_all(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_TERM_MAX; u32I++)
  {
    if (DM_TRUE == g_astTerms[u32I].bUsed)
    {
      if (BF_PROC_H_INVALID != g_astTerms[u32I].hProc)
      {
        (void)proc_stop(g_astTerms[u32I].hProc);
      }
      bf__tool_term_wipe_scrubber_locked(&g_astTerms[u32I]);
      if (NULL != g_astTerms[u32I].pu8RawRing)
      {
        dm_crypto_zero(g_astTerms[u32I].pu8RawRing, BF_TERM_RAW_RING_BYTES);
        dm_free_tag(g_astTerms[u32I].pu8RawRing);
      }
      dm_crypto_zero(&g_astTerms[u32I], sizeof(g_astTerms[u32I]));
    }
  }
  g_u32NextTermID = 1u;
}

uint32 bf__tool_term_active_count(void)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  for (u32I = 0u; u32I < BF_TERM_MAX; u32I++)
  {
    if (DM_TRUE == g_astTerms[u32I].bUsed)
    {
      u32Cnt++;
    }
  }
  return u32Cnt;
}
