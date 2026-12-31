/**
 ******************************************************************************
 * @file    bf_cli_core.h
 * @brief   botflow-cli 核心引擎（纯 C11、零 OS 头/宏、零裸 malloc/free、
 *          受限动态缓冲支持 >=64KiB stdin 与 <=16MiB 文件导入、--json 独占 stdout、
 *          日志全进 stderr、敏感位置参数强拦截、0x04 敏感帧标记、0..9 语义退出码）。
 ******************************************************************************
 */
#ifndef BF_CLI_CORE_H
#define BF_CLI_CORE_H

#include <dm/errno.h>
#include <dm/frame.h>
#include <dm/type.h>
#include <plug.h>
#include "api/local_rpc/bf_rpc_gen.h"
#include "svc/sync/bf_wire_gen.h"

#if defined(BF_CLI_USE_DM_MEM)
#include <dm/mem.h>
#include "bf_mem_tags.h"
#endif

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_CLI_VERSION "3.1.0"
#define BF_CLI_SECRET_CAP 4096u
#define BF_CLI_CONTENT_STDIN_MAX (256u * 1024u)      /* >= 64KiB 记忆/消息正文上限 */
#define BF_CLI_FILE_IMPORT_MAX (16u * 1024u * 1024u) /* <= 16MiB 快照/规格导入上限 */
#define BF_CLI_REQ_JSON_MAX (24u * 1024u * 1024u)    /* JSON 转义后请求体上限 */
#define BF_CLI_RESP_CAP 65536u
#define BF_CLI_RESP_MAX (16u * 1024u * 1024u) /* <= 16MiB 响应体动态上限 */

typedef struct bf_cli_global_opt
{
  bool_t bJson;
  bool_t bQuiet;
  bool_t bVerbose;
  bool_t bVersion;
  bool_t bHelp;
  const char *pcHost;
  uint16 u16Port;
  const char *pcAddr;
  const char *pcIpcPath;
  const char *pcTokenPath;
  uint32 u32TimeoutMs;
  bool_t bHasHostOrPort;
} bf_cli_global_opt_st;

/* 防 DSE 内存擦零（无外部依赖，纯 C11 volatile 写入） */
static inline void bf_cli_zero_mem(dm_io void *pvBuf, dm_in size_t uLen)
{
  volatile uint8 *pu8 = (volatile uint8 *)pvBuf;
  size_t uI = 0u;
  if ((NULL == pu8) || (0u == uLen))
  {
    return;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    pu8[uI] = 0u;
  }
}

/*
 * 受限动态缓冲（零裸 malloc/free）：
 *   - 启用 BF_CLI_USE_DM_MEM 时通过 dm_malloc_tag / dm_realloc_tag / dm_free_tag 动态扩容；
 *   - 独立链接 dm_plug_static（无 libdm）时回退至按需缺页的静态 .bss 槽位（零磁盘占用、
 *     仅擦零实际写入字节，支持完整 16MiB 导入与 24MiB 请求体且绝不截断 UTF-8）。
 */
typedef struct bf_cli_dynbuf
{
  char *pcBuf;
  size_t uLen;
  size_t uCap;
  size_t uMaxCap;
  uint8 u8Slot; /* 0 = req json slot, 1 = input file/stdin slot, 2 = resp json slot */
  bool_t bSensitive;
  bool_t bOwnedHeap;
} bf_cli_dynbuf_st;

#if !defined(BF_CLI_USE_DM_MEM)
static inline char *bf_cli_static_slot(dm_in uint8 u8Slot, dm_out size_t *puCapOut)
{
  static char s_acReqSlot[BF_CLI_REQ_JSON_MAX + 1u];
  static char s_acInSlot[BF_CLI_FILE_IMPORT_MAX + 1u];
  static char s_acRespSlot[BF_CLI_RESP_MAX + 1u];
  if (0u == u8Slot)
  {
    *puCapOut = sizeof(s_acReqSlot);
    return s_acReqSlot;
  }
  if (1u == u8Slot)
  {
    *puCapOut = sizeof(s_acInSlot);
    return s_acInSlot;
  }
  *puCapOut = sizeof(s_acRespSlot);
  return s_acRespSlot;
}
#endif

static inline void bf_cli_dynbuf_init(dm_out bf_cli_dynbuf_st *pstB, dm_in uint8 u8Slot,
                                      dm_in size_t uMaxCap, dm_in bool_t bSensitive)
{
  memset(pstB, 0, sizeof(*pstB));
  pstB->u8Slot = u8Slot;
  pstB->uMaxCap = uMaxCap;
  pstB->bSensitive = bSensitive;
}

static inline int bf_cli_dynbuf_reserve(dm_io bf_cli_dynbuf_st *pstB, dm_in size_t uNeed)
{
  if ((NULL == pstB) || (uNeed > (pstB->uMaxCap + 1u)))
  {
    return DM__OVERFLOW;
  }
  if ((NULL != pstB->pcBuf) && (uNeed <= pstB->uCap))
  {
    return DM_OK;
  }
#if defined(BF_CLI_USE_DM_MEM)
  {
    size_t uNewCap = (pstB->uCap > 0u) ? pstB->uCap : 4096u;
    int iTag = (DM_TRUE == pstB->bSensitive) ? BF_MEM_TAG_JSON_SENS : DM_MEM_TAG_SCENARIO;
    char *pcNew = NULL;
    while (uNewCap < uNeed)
    {
      if (uNewCap >= (pstB->uMaxCap + 1u))
      {
        uNewCap = pstB->uMaxCap + 1u;
        break;
      }
      uNewCap *= 2u;
      if (uNewCap > (pstB->uMaxCap + 1u))
      {
        uNewCap = pstB->uMaxCap + 1u;
      }
    }
    if (DM_TRUE == pstB->bSensitive)
    {
      pcNew = (char *)dm_malloc_tag(uNewCap, iTag);
      if (NULL == pcNew)
      {
        return DM__OVERFLOW;
      }
      if ((NULL != pstB->pcBuf) && (pstB->uLen > 0u))
      {
        memcpy(pcNew, pstB->pcBuf, pstB->uLen);
      }
      pcNew[pstB->uLen] = '\0';
      if (NULL != pstB->pcBuf)
      {
        bf_cli_zero_mem(pstB->pcBuf, pstB->uCap);
        dm_free_tag(pstB->pcBuf);
      }
    }
    else if (NULL == pstB->pcBuf)
    {
      pcNew = (char *)dm_malloc_tag(uNewCap, iTag);
      if (NULL == pcNew)
      {
        return DM__OVERFLOW;
      }
      pcNew[0] = '\0';
    }
    else
    {
      pcNew = (char *)dm_realloc_tag(pstB->pcBuf, uNewCap);
      if (NULL == pcNew)
      {
        return DM__OVERFLOW;
      }
    }
    pstB->pcBuf = pcNew;
    pstB->uCap = uNewCap;
    pstB->bOwnedHeap = DM_TRUE;
    return DM_OK;
  }
#else
  {
    size_t uSlotCap = 0u;
    char *pcSlot = bf_cli_static_slot(pstB->u8Slot, &uSlotCap);
    if (uNeed > uSlotCap)
    {
      return DM__OVERFLOW;
    }
    if (NULL == pstB->pcBuf)
    {
      pstB->pcBuf = pcSlot;
      pstB->uCap = uSlotCap;
      pstB->bOwnedHeap = DM_FALSE;
      pstB->pcBuf[0] = '\0';
    }
    return DM_OK;
  }
#endif
}

static inline int bf_cli_dynbuf_append_n(dm_io bf_cli_dynbuf_st *pstB, dm_in const char *pcData,
                                         dm_in size_t uN)
{
  int iRc = DM_OK;
  if ((NULL == pstB) || (NULL == pcData))
  {
    return DM__INVALID;
  }
  if (0u == uN)
  {
    return bf_cli_dynbuf_reserve(pstB, pstB->uLen + 1u);
  }
  if ((uN > pstB->uMaxCap) || (pstB->uLen > (pstB->uMaxCap - uN)))
  {
    return DM__OVERFLOW;
  }
  iRc = bf_cli_dynbuf_reserve(pstB, pstB->uLen + uN + 1u);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  memcpy(pstB->pcBuf + pstB->uLen, pcData, uN);
  pstB->uLen += uN;
  pstB->pcBuf[pstB->uLen] = '\0';
  return DM_OK;
}

static inline void bf_cli_dynbuf_fini(dm_io bf_cli_dynbuf_st *pstB, dm_in bool_t bForceZero)
{
  if (NULL == pstB)
  {
    return;
  }
  if (NULL != pstB->pcBuf)
  {
    if ((DM_TRUE == bForceZero) || (DM_TRUE == pstB->bSensitive))
    {
      size_t uWipe = (pstB->uLen < pstB->uCap) ? (pstB->uLen + 1u) : pstB->uCap;
      bf_cli_zero_mem(pstB->pcBuf, uWipe);
    }
#if defined(BF_CLI_USE_DM_MEM)
    if (DM_TRUE == pstB->bOwnedHeap)
    {
      dm_free_tag(pstB->pcBuf);
    }
#endif
  }
  memset(pstB, 0, sizeof(*pstB));
}

typedef struct bf_cli_rpc_req
{
  uint32 u32LinkID;
  uint8 u8FrameFlags;
  bool_t bIsSensitive;
  bool_t bHasSecretInput;
  char acCmdName[64];
  char acRpcName[64];
  bf_cli_dynbuf_st stReqBuf;
  const char *pcReqJson;
  size_t uReqLen;
} bf_cli_rpc_req_st;

static inline void bf_cli_rpc_req_fini(dm_io bf_cli_rpc_req_st *pstReq)
{
  if (NULL == pstReq)
  {
    return;
  }
  /* 无论 bIsSensitive 与否，凡通过 --secret-stdin 写入或全部请求体退出前一律擦零 */
  bf_cli_dynbuf_fini(&pstReq->stReqBuf, DM_TRUE);
  pstReq->pcReqJson = NULL;
  pstReq->uReqLen = 0u;
}

/* 可插拔传输回调（支持进程内直调 local_rpc、真实 dm_plug_client IPC/TCP 或离线兜底） */
typedef int (*bf_cli_transport_fn)(dm_in const bf_cli_global_opt_st *pstOpt,
                                   dm_in const bf_cli_rpc_req_st *pstReq, dm_out char *pcRespBuf,
                                   dm_in size_t uRespCap, dm_out size_t *puRespLen,
                                   dm_io void *pvUser);

typedef int (*bf_cli_transport_dyn_fn)(dm_in const bf_cli_global_opt_st *pstOpt,
                                       dm_in const bf_cli_rpc_req_st *pstReq,
                                       dm_io bf_cli_dynbuf_st *pstRespBuf, dm_io void *pvUser);

typedef struct bf_cli_io
{
  FILE *pfIn;
  FILE *pfOut;
  FILE *pfErr;
  bf_cli_transport_fn pfTransport;
  bf_cli_transport_dyn_fn pfTransportDyn;
  void *pvTransportUser;
} bf_cli_io_st;

static inline void bf_cli_str_copy(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc)
{
  size_t uLen = 0u;
  if ((NULL == pcDst) || (0u == uCap))
  {
    return;
  }
  if (NULL == pcSrc)
  {
    pcDst[0] = '\0';
    return;
  }
  uLen = strlen(pcSrc);
  if (uLen >= uCap)
  {
    uLen = uCap - 1u;
  }
  if (uLen > 0u)
  {
    memcpy(pcDst, pcSrc, uLen);
  }
  pcDst[uLen] = '\0';
}

/* JSON 写入器（支持动态受限缓冲与定长缓冲，零 += snprintf，越界安全置位） */
typedef struct bf_cli_jb
{
  bf_cli_dynbuf_st *pstDyn;
  char *pcBuf;
  size_t uCap;
  size_t uLen;
  bool_t bOverflow;
  bool_t bFirst;
} bf_cli_jb_st;

static inline void bf_cli_jb_init(dm_out bf_cli_jb_st *pstJ, dm_out char *pcBuf, dm_in size_t uCap)
{
  memset(pstJ, 0, sizeof(*pstJ));
  pstJ->pcBuf = pcBuf;
  pstJ->uCap = uCap;
  pstJ->bFirst = DM_TRUE;
  if ((NULL != pcBuf) && (uCap > 0u))
  {
    pcBuf[0] = '\0';
  }
}

static inline void bf_cli_jb_init_dyn(dm_out bf_cli_jb_st *pstJ, dm_io bf_cli_dynbuf_st *pstDyn)
{
  memset(pstJ, 0, sizeof(*pstJ));
  pstJ->pstDyn = pstDyn;
  pstJ->bFirst = DM_TRUE;
}

static inline void bf_cli_jb_put_n(dm_io bf_cli_jb_st *pstJ, dm_in const char *pcS, dm_in size_t uN)
{
  if ((DM_TRUE == pstJ->bOverflow) || (NULL == pcS) || (0u == uN))
  {
    return;
  }
  if (NULL != pstJ->pstDyn)
  {
    if (DM_OK != bf_cli_dynbuf_append_n(pstJ->pstDyn, pcS, uN))
    {
      pstJ->bOverflow = DM_TRUE;
      return;
    }
    pstJ->uLen = pstJ->pstDyn->uLen;
    return;
  }
  if ((pstJ->uLen + uN + 1u) > pstJ->uCap)
  {
    pstJ->bOverflow = DM_TRUE;
    return;
  }
  memcpy(pstJ->pcBuf + pstJ->uLen, pcS, uN);
  pstJ->uLen += uN;
  pstJ->pcBuf[pstJ->uLen] = '\0';
}

static inline void bf_cli_jb_put(dm_io bf_cli_jb_st *pstJ, dm_in const char *pcS)
{
  if (NULL != pcS)
  {
    bf_cli_jb_put_n(pstJ, pcS, strlen(pcS));
  }
}

static inline void bf_cli_jb_jstr(dm_io bf_cli_jb_st *pstJ, dm_in const char *pcS)
{
  const unsigned char *pu8 = (const unsigned char *)((NULL != pcS) ? pcS : "");
  bf_cli_jb_put_n(pstJ, "\"", 1u);
  while ('\0' != *pu8)
  {
    unsigned char c = *pu8++;
    if ('"' == c)
    {
      bf_cli_jb_put_n(pstJ, "\\\"", 2u);
    }
    else if ('\\' == c)
    {
      bf_cli_jb_put_n(pstJ, "\\\\", 2u);
    }
    else if ('\n' == c)
    {
      bf_cli_jb_put_n(pstJ, "\\n", 2u);
    }
    else if ('\r' == c)
    {
      bf_cli_jb_put_n(pstJ, "\\r", 2u);
    }
    else if ('\t' == c)
    {
      bf_cli_jb_put_n(pstJ, "\\t", 2u);
    }
    else if (c < 0x20u)
    {
      char acEsc[8];
      int iN = snprintf(acEsc, sizeof(acEsc), "\\u%04x", (unsigned)c);
      if (iN > 0)
      {
        bf_cli_jb_put_n(pstJ, acEsc, (size_t)iN);
      }
    }
    else
    {
      char cRaw = (char)c;
      bf_cli_jb_put_n(pstJ, &cRaw, 1u);
    }
  }
  bf_cli_jb_put_n(pstJ, "\"", 1u);
}

/* 定长缓冲安全 JSON 字符串转义：超长时按完整字符/UTF-8 边界截断并保证闭合引号 */
static inline void bf_cli_escape_jstr_trunc(dm_out char *pcOut, dm_in size_t uCap,
                                            dm_in const char *pcSrc)
{
  const unsigned char *pu8 = (const unsigned char *)((NULL != pcSrc) ? pcSrc : "");
  size_t uPos = 0u;
  size_t uSafeLimit = 0u;

  if ((NULL == pcOut) || (uCap < 3u))
  {
    return;
  }
  uSafeLimit = uCap - 2u; /* 预留闭合 '"' 与 '\0' */
  pcOut[uPos++] = '"';
  while ('\0' != *pu8)
  {
    char acSeq[8];
    size_t uSeqLen = 0u;
    unsigned char c = *pu8;

    if ('"' == c)
    {
      acSeq[0] = '\\';
      acSeq[1] = '"';
      uSeqLen = 2u;
      pu8++;
    }
    else if ('\\' == c)
    {
      acSeq[0] = '\\';
      acSeq[1] = '\\';
      uSeqLen = 2u;
      pu8++;
    }
    else if ('\n' == c)
    {
      acSeq[0] = '\\';
      acSeq[1] = 'n';
      uSeqLen = 2u;
      pu8++;
    }
    else if ('\r' == c)
    {
      acSeq[0] = '\\';
      acSeq[1] = 'r';
      uSeqLen = 2u;
      pu8++;
    }
    else if ('\t' == c)
    {
      acSeq[0] = '\\';
      acSeq[1] = 't';
      uSeqLen = 2u;
      pu8++;
    }
    else if (c < 0x20u)
    {
      int iN = snprintf(acSeq, sizeof(acSeq), "\\u%04x", (unsigned)c);
      uSeqLen = (iN > 0) ? (size_t)iN : 0u;
      pu8++;
    }
    else if (c < 0x80u)
    {
      acSeq[0] = (char)c;
      uSeqLen = 1u;
      pu8++;
    }
    else
    {
      /* 完整拷贝整个 UTF-8 码点，绝不从多字节字符中间截断 */
      size_t uMb = 1u;
      if ((c & 0xE0u) == 0xC0u)
        uMb = 2u;
      else if ((c & 0xF0u) == 0xE0u)
        uMb = 3u;
      else if ((c & 0xF8u) == 0xF0u)
        uMb = 4u;
      uSeqLen = 0u;
      while ((uSeqLen < uMb) && ('\0' != pu8[uSeqLen]))
      {
        acSeq[uSeqLen] = (char)pu8[uSeqLen];
        uSeqLen++;
      }
      pu8 += uSeqLen;
    }

    if ((uPos + uSeqLen) > uSafeLimit)
    {
      break;
    }
    memcpy(pcOut + uPos, acSeq, uSeqLen);
    uPos += uSeqLen;
  }
  pcOut[uPos++] = '"';
  pcOut[uPos] = '\0';
}

static inline void bf_cli_jb_comma(dm_io bf_cli_jb_st *pstJ)
{
  if (DM_FALSE == pstJ->bFirst)
  {
    bf_cli_jb_put_n(pstJ, ",", 1u);
  }
  pstJ->bFirst = DM_FALSE;
}

static inline void bf_cli_jb_kv_str(dm_io bf_cli_jb_st *pstJ, dm_in const char *pcK,
                                    dm_in const char *pcV)
{
  bf_cli_jb_comma(pstJ);
  bf_cli_jb_jstr(pstJ, pcK);
  bf_cli_jb_put_n(pstJ, ":", 1u);
  bf_cli_jb_jstr(pstJ, pcV);
}

static inline void bf_cli_jb_kv_i64(dm_io bf_cli_jb_st *pstJ, dm_in const char *pcK,
                                    dm_in int64 i64V)
{
  char acN[32];
  int iN = snprintf(acN, sizeof(acN), "%lld", (long long)i64V);
  bf_cli_jb_comma(pstJ);
  bf_cli_jb_jstr(pstJ, pcK);
  bf_cli_jb_put_n(pstJ, ":", 1u);
  if (iN > 0)
  {
    bf_cli_jb_put_n(pstJ, acN, (size_t)iN);
  }
}

static inline void bf_cli_jb_kv_f64(dm_io bf_cli_jb_st *pstJ, dm_in const char *pcK,
                                    dm_in double dV)
{
  bf_cli_jb_comma(pstJ);
  bf_cli_jb_jstr(pstJ, pcK);
  bf_cli_jb_put_n(pstJ, ":", 1u);
  if (!isfinite(dV))
  {
    bf_cli_jb_put_n(pstJ, "null", 4u);
    return;
  }
  {
    char acN[48];
    int iN = snprintf(acN, sizeof(acN), "%.6f", dV);
    if (iN > 0)
    {
      bf_cli_jb_put_n(pstJ, acN, (size_t)iN);
    }
    else
    {
      bf_cli_jb_put_n(pstJ, "0", 1u);
    }
  }
}

static inline void bf_cli_jb_kv_bool(dm_io bf_cli_jb_st *pstJ, dm_in const char *pcK,
                                     dm_in bool_t bV)
{
  bf_cli_jb_comma(pstJ);
  bf_cli_jb_jstr(pstJ, pcK);
  bf_cli_jb_put_n(pstJ, ":", 1u);
  bf_cli_jb_put(pstJ, (DM_TRUE == bV) ? "true" : "false");
}

static inline void bf_cli_jb_kv_raw(dm_io bf_cli_jb_st *pstJ, dm_in const char *pcK,
                                    dm_in const char *pcRaw)
{
  bf_cli_jb_comma(pstJ);
  bf_cli_jb_jstr(pstJ, pcK);
  bf_cli_jb_put_n(pstJ, ":", 1u);
  bf_cli_jb_put(pstJ, ((NULL != pcRaw) && ('\0' != pcRaw[0])) ? pcRaw : "null");
}

static inline bool_t bf_cli_parse_i64(dm_in const char *pcS, dm_out int64 *pi64Out)
{
  char *pcEnd = NULL;
  long long llV = 0;
  if ((NULL == pcS) || ('\0' == pcS[0]))
  {
    return DM_FALSE;
  }
  llV = strtoll(pcS, &pcEnd, 10);
  if ((pcEnd == pcS) || ('\0' != *pcEnd))
  {
    return DM_FALSE;
  }
  *pi64Out = (int64)llV;
  return DM_TRUE;
}

static inline bool_t bf_cli_parse_f64(dm_in const char *pcS, dm_out double *pdOut)
{
  char *pcEnd = NULL;
  double dV = 0.0;
  if ((NULL == pcS) || ('\0' == pcS[0]))
  {
    return DM_FALSE;
  }
  dV = strtod(pcS, &pcEnd);
  if ((pcEnd == pcS) || ('\0' != *pcEnd) || (!isfinite(dV)))
  {
    return DM_FALSE;
  }
  *pdOut = dV;
  return DM_TRUE;
}

static inline bool_t bf_cli_parse_bool(dm_in const char *pcS, dm_out bool_t *pbOut)
{
  if (NULL == pcS)
  {
    return DM_FALSE;
  }
  if ((0 == strcmp(pcS, "true")) || (0 == strcmp(pcS, "1")) || (0 == strcmp(pcS, "yes")))
  {
    *pbOut = DM_TRUE;
    return DM_TRUE;
  }
  if ((0 == strcmp(pcS, "false")) || (0 == strcmp(pcS, "0")) || (0 == strcmp(pcS, "no")))
  {
    *pbOut = DM_FALSE;
    return DM_TRUE;
  }
  return DM_FALSE;
}

/* 敏感短密钥读取（--secret-stdin：超限明确报错绝不静默截断，失败先擦零） */
static inline int bf_cli_read_stdin(dm_in FILE *pfIn, dm_out char *pcOut, dm_in size_t uCap,
                                    dm_in bool_t bStripTrailingNl)
{
  size_t uRead = 0u;
  FILE *pf = (NULL != pfIn) ? pfIn : stdin;
  if ((NULL == pcOut) || (uCap < 2u))
  {
    return DM__INVALID;
  }
  uRead = fread(pcOut, 1u, uCap - 1u, pf);
  if (uRead == (uCap - 1u))
  {
    int iExtra = fgetc(pf);
    if ((EOF != iExtra) &&
        ((DM_FALSE == bStripTrailingNl) || (('\n' != iExtra) && ('\r' != iExtra))))
    {
      bf_cli_zero_mem(pcOut, uCap);
      return DM__OVERFLOW;
    }
  }
  pcOut[uRead] = '\0';
  if (DM_TRUE == bStripTrailingNl)
  {
    while ((uRead > 0u) && (('\n' == pcOut[uRead - 1u]) || ('\r' == pcOut[uRead - 1u])))
    {
      uRead--;
      pcOut[uRead] = '\0';
    }
  }
  return (uRead > 0u) ? DM_OK : DM__INVALID;
}

/* 动态受限 stdin 读取（--content-stdin 支持 >=64KiB，超限报错绝不截断 UTF-8） */
static inline int bf_cli_read_stdin_dyn(dm_in FILE *pfIn, dm_out bf_cli_dynbuf_st *pstBuf,
                                        dm_in size_t uMaxBytes, dm_in bool_t bStripTrailingNl,
                                        dm_in bool_t bSensitive)
{
  FILE *pf = (NULL != pfIn) ? pfIn : stdin;
  char acChunk[4096];
  size_t uN = 0u;

  if ((NULL == pstBuf) || (0u == uMaxBytes))
  {
    return DM__INVALID;
  }
  bf_cli_dynbuf_init(pstBuf, 1u, uMaxBytes, bSensitive);
  for (;;)
  {
    uN = fread(acChunk, 1u, sizeof(acChunk), pf);
    if (0u == uN)
    {
      break;
    }
    if (DM_OK != bf_cli_dynbuf_append_n(pstBuf, acChunk, uN))
    {
      bf_cli_zero_mem(acChunk, sizeof(acChunk));
      bf_cli_dynbuf_fini(pstBuf, DM_TRUE);
      return DM__OVERFLOW;
    }
  }
  bf_cli_zero_mem(acChunk, sizeof(acChunk));
  if ((DM_TRUE == bStripTrailingNl) && (NULL != pstBuf->pcBuf))
  {
    while ((pstBuf->uLen > 0u) && (('\n' == pstBuf->pcBuf[pstBuf->uLen - 1u]) ||
                                   ('\r' == pstBuf->pcBuf[pstBuf->uLen - 1u])))
    {
      pstBuf->uLen--;
      pstBuf->pcBuf[pstBuf->uLen] = '\0';
    }
  }
  if (0u == pstBuf->uLen)
  {
    bf_cli_dynbuf_fini(pstBuf, DM_TRUE);
    return DM__INVALID;
  }
  return DM_OK;
}

/* 动态受限文件读取（--file / --spec-file 支持 <=16MiB，超限报错绝不截断 UTF-8） */
static inline int bf_cli_read_file_dyn(dm_in const char *pcPath, dm_out bf_cli_dynbuf_st *pstBuf,
                                       dm_in size_t uMaxBytes, dm_in bool_t bSensitive)
{
  FILE *pf = NULL;
  char acChunk[4096];
  size_t uN = 0u;

  if ((NULL == pcPath) || ('\0' == pcPath[0]) || (NULL == pstBuf) || (0u == uMaxBytes))
  {
    return DM__INVALID;
  }
  pf = fopen(pcPath, "rb");
  if (NULL == pf)
  {
    return DM__NOT_FOUND;
  }
  bf_cli_dynbuf_init(pstBuf, 1u, uMaxBytes, bSensitive);
  for (;;)
  {
    uN = fread(acChunk, 1u, sizeof(acChunk), pf);
    if (0u == uN)
    {
      break;
    }
    if (DM_OK != bf_cli_dynbuf_append_n(pstBuf, acChunk, uN))
    {
      (void)fclose(pf);
      bf_cli_zero_mem(acChunk, sizeof(acChunk));
      bf_cli_dynbuf_fini(pstBuf, DM_TRUE);
      return DM__OVERFLOW;
    }
  }
  (void)fclose(pf);
  bf_cli_zero_mem(acChunk, sizeof(acChunk));
  if (DM_OK != bf_cli_dynbuf_reserve(pstBuf, pstBuf->uLen + 1u))
  {
    bf_cli_dynbuf_fini(pstBuf, DM_TRUE);
    return DM__OVERFLOW;
  }
  return DM_OK;
}

static inline bool_t bf_cli_is_forbidden_secret_flag(dm_in const char *pcArg)
{
  if (NULL == pcArg)
  {
    return DM_FALSE;
  }
  return ((0 == strcmp(pcArg, "--secret")) || (0 == strcmp(pcArg, "--api-key")) ||
          (0 == strcmp(pcArg, "--password")) || (0 == strcmp(pcArg, "--passphrase")) ||
          (0 == strcmp(pcArg, "--auth-key")) || (0 == strncmp(pcArg, "--secret=", 9u)) ||
          (0 == strncmp(pcArg, "--api-key=", 10u)) || (0 == strncmp(pcArg, "--password=", 11u)) ||
          (0 == strncmp(pcArg, "--passphrase=", 13u)) || (0 == strncmp(pcArg, "--auth-key=", 11u)))
             ? DM_TRUE
             : DM_FALSE;
}

static inline void bf_cli_print_version(dm_in FILE *pfOut, dm_in bool_t bJson)
{
  FILE *pf = (NULL != pfOut) ? pfOut : stdout;
  if (DM_TRUE == bJson)
  {
    (void)fprintf(pf,
                  "{\"ok\":true,\"cmd\":\"version\",\"data\":{"
                  "\"name\":\"botflow-cli\","
                  "\"version\":\"%s\","
                  "\"proto_ver\":%u,"
                  "\"rpc_count\":%u,"
                  "\"errno_count\":%u,"
                  "\"sensitive_flag\":%u"
                  "}}\n",
                  BF_CLI_VERSION, (unsigned)BF_WIRE_CURRENT_PROTO_VER, (unsigned)BF_RPC_COUNT,
                  (unsigned)BF_ERRNO_COUNT, (unsigned)DM_FRAME_F_SENSITIVE);
  }
  else
  {
    (void)fprintf(pf, "botflow-cli %s (proto=%u, rpcs=%u, errnos=%u)\n", BF_CLI_VERSION,
                  (unsigned)BF_WIRE_CURRENT_PROTO_VER, (unsigned)BF_RPC_COUNT,
                  (unsigned)BF_ERRNO_COUNT);
  }
}

static inline void bf_cli_print_ok(dm_in FILE *pfOut, dm_in bool_t bJson,
                                   dm_in const bf_cli_rpc_req_st *pstReq,
                                   dm_in const char *pcDataJson)
{
  FILE *pf = (NULL != pfOut) ? pfOut : stdout;
  const char *pcData = ((NULL != pcDataJson) && ('\0' != pcDataJson[0])) ? pcDataJson : "{}";
  if (DM_TRUE == bJson)
  {
    (void)fprintf(pf, "{\"ok\":true,\"cmd\":\"%s\",\"rpc\":\"%s\",\"link_id\":%u,\"data\":%s}\n",
                  pstReq->acCmdName, pstReq->acRpcName, (unsigned)pstReq->u32LinkID, pcData);
  }
  else
  {
    (void)fprintf(pf, "%s\n", pcData);
  }
}

static inline void bf_cli_print_err(dm_in FILE *pfOut, dm_in FILE *pfErr, dm_in bool_t bJson,
                                    dm_in const char *pcCmd, dm_in const char *pcRpc,
                                    dm_in uint32 u32LinkID, dm_in int iCode,
                                    dm_in const char *pcMsg)
{
  FILE *pfO = (NULL != pfOut) ? pfOut : stdout;
  FILE *pfE = (NULL != pfErr) ? pfErr : stderr;
  const char *pcName = bf_errno_name(iCode);
  const char *pcM = (NULL != pcMsg) ? pcMsg : "error";
  char acEsc[512];

  if ((NULL == pcName) || (0 == strcmp(pcName, "UNKNOWN")))
  {
    if (DM__INVALID == iCode)
      pcName = "DM_INVALID";
    else if (DM__PERM == iCode)
      pcName = "DM_PERM";
    else if (DM__NOT_FOUND == iCode)
      pcName = "DM_NOT_FOUND";
    else if (DM__BUSY == iCode)
      pcName = "DM_BUSY";
    else if (DM__RANGE == iCode)
      pcName = "DM_RANGE";
    else if (DM__OVERFLOW == iCode)
      pcName = "DM_OVERFLOW";
    else if (DM__TIMEOUT == iCode)
      pcName = "DM_TIMEOUT";
    else
      pcName = "DM_ERROR";
  }

  if (DM_TRUE == bJson)
  {
    bf_cli_escape_jstr_trunc(acEsc, sizeof(acEsc), pcM);
    (void)fprintf(pfO,
                  "{\"ok\":false,\"cmd\":\"%s\",\"rpc\":\"%s\",\"link_id\":%u,"
                  "\"error\":{\"code\":%d,\"name\":\"%s\",\"message\":%s}}\n",
                  (NULL != pcCmd) ? pcCmd : "cli", (NULL != pcRpc) ? pcRpc : "",
                  (unsigned)u32LinkID, iCode, pcName, acEsc);
  }
  else
  {
    (void)fprintf(pfE, "botflow-cli: %s (code=%d, name=%s)\n", pcM, iCode, pcName);
  }
}

#endif /* BF_CLI_CORE_H */
