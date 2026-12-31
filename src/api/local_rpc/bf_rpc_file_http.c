/**
 ******************************************************************************
 * @file    bf_rpc_file_http.c
 * @brief   L4 HTTP 文件流式上传与预览缩略图端点：
 *          - POST /file/upload：与 /rpc 共享 X-BotFlow-Token / Bearer 鉴权，
 *            固定 <= 64 KB 块流式落盘至受管附件目录（支持最大 512 MiB，零整文件
 *            内存缓冲、零 Base64 膨胀），返回 delivery_mode="path_ref"；
 *          - GET /file/<token>[?thumb=1]：3 次 CSPRNG 预览令牌消费，对光栅图片
 *            （image/jpeg|png|webp，排除 svg/gif）按需在工作线程生成并缓存最大边
 *            640px JPEG 缩略图，失败优雅回退原图；严禁对视频做任何转码/抽帧。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.filehttp"

#include "bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_attach.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/blob/bf_svc_blob_index.h"

#include <dm/crypto.h>
#include <dm/fs_util.h>
#include "common/bf_dfx_log.h"
#include <dm/proc_ext.h>
#include <dm/sha256.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_HTTP_UPLOAD_MAX_BYTES (512ULL * 1024ULL * 1024ULL)
#define BF_HTTP_PREVIEW_MAX_BYTES BF_BLOB_FILE_MAX

/* ========================================================================== */
/* 共享 HTTP Token 鉴权（同时支持 Authorization: Bearer 与 X-BotFlow-Token）  */
/* ========================================================================== */

bool_t bf__rpc_verify_auth_token(dm_in const char *pcCandidate)
{
  return (BF_RPC_TOK_NONE != bf__rpc_classify_auth_token(pcCandidate)) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__rpc_is_local_ephemeral_token(dm_in const char *pcCandidate)
{
  return (BF_RPC_TOK_LOCAL == bf__rpc_classify_auth_token(pcCandidate)) ? DM_TRUE : DM_FALSE;
}

bool_t bf__rpc_http_check_auth_req(dm_in const dm_http_req_st *pstReq)
{
  bool_t bHasHdr = DM_FALSE;
  return (BF_RPC_TOK_NONE != bf__rpc_http_classify_req(pstReq, &bHasHdr)) ? DM_TRUE : DM_FALSE;
}

bool_t bf__rpc_http_try_mobile_logout(dm_in const dm_http_req_st *pstReq,
                                      dm_in const char *pcBodyJson, dm_in size_t uBodyLen)
{
  const char *pcTok = NULL;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcAction = NULL;
  const char *pcDev = NULL;
  int iErr = DM_OK;
  bool_t bRevoked = DM_FALSE;

  if ((NULL == pstReq) || (NULL == pcBodyJson) || (0u == uBodyLen))
  {
    return DM_FALSE;
  }
  if ((NULL != pstReq->pcAuthHeader) && (0 == strncmp(pstReq->pcAuthHeader, "Bearer ", 7u)))
  {
    pcTok = pstReq->pcAuthHeader + 7u;
  }
  if ((NULL == pcTok) || ('\0' == pcTok[0]))
  {
    pcTok = dm_http_req_header_get(pstReq, "X-BotFlow-Token");
  }
  if ((NULL == pcTok) || ('\0' == pcTok[0]) || (DM_TRUE == bf__rpc_is_local_ephemeral_token(pcTok)))
  {
    return DM_FALSE;
  }
  pstDoc = dm_json_read_sensitive(pcBodyJson, uBodyLen, 16384u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcAction = dm_json_str(pstRoot, "/params/action", "");
  pcDev = dm_json_str(pstRoot, "/params/device_id", "");
  if ((0 == strcmp(pcAction, "logout")) && ('\0' == pcDev[0]))
  {
    if (DM_OK == bf_cluster_session_token_revoke_by_token(pcTok))
    {
      bRevoked = DM_TRUE;
    }
  }
  dm_json_doc_free(pstDoc);
  return bRevoked;
}

/* ========================================================================== */
/* URL 解码、Query 解析与安全文件名净化                                        */
/* ========================================================================== */

static int bf__fh_hex_val(dm_in char c)
{
  if ((c >= '0') && (c <= '9'))
    return (int)(c - '0');
  if ((c >= 'a') && (c <= 'f'))
    return 10 + (int)(c - 'a');
  if ((c >= 'A') && (c <= 'F'))
    return 10 + (int)(c - 'A');
  return -1;
}

static void bf__fh_url_decode(dm_in const char *pcSrc, dm_out char *pcDst, dm_in size_t uCap)
{
  size_t uI = 0u;
  size_t uO = 0u;

  if ((NULL == pcDst) || (0u == uCap))
    return;
  pcDst[0] = '\0';
  if (NULL == pcSrc)
    return;
  for (uI = 0u; ('\0' != pcSrc[uI]) && ((uO + 1u) < uCap); uI++)
  {
    if (('%' == pcSrc[uI]) && ('\0' != pcSrc[uI + 1u]) && ('\0' != pcSrc[uI + 2u]))
    {
      int iHi = bf__fh_hex_val(pcSrc[uI + 1u]);
      int iLo = bf__fh_hex_val(pcSrc[uI + 2u]);
      if ((iHi >= 0) && (iLo >= 0))
      {
        unsigned char uc = (unsigned char)((iHi << 4) | iLo);
        if (0u != uc)
          pcDst[uO++] = (char)uc;
        uI += 2u;
        continue;
      }
    }
    if ('+' == pcSrc[uI])
      pcDst[uO++] = ' ';
    else
      pcDst[uO++] = pcSrc[uI];
  }
  pcDst[uO] = '\0';
}

static void bf__fh_sanitize_filename(dm_in const char *pcRaw, dm_out char *pcOut, dm_in size_t uCap)
{
  char acDec[256];
  const char *pcBase = NULL;
  const char *pcSlash1 = NULL;
  const char *pcSlash2 = NULL;
  size_t uI = 0u;
  size_t uO = 0u;

  if ((NULL == pcOut) || (0u == uCap))
    return;
  pcOut[0] = '\0';
  if ((NULL == pcRaw) || ('\0' == pcRaw[0]))
  {
    bf_str_copy(pcOut, uCap, "upload.bin");
    return;
  }
  bf__fh_url_decode(pcRaw, acDec, sizeof(acDec));
  pcBase = acDec;
  pcSlash1 = strrchr(acDec, '/');
  pcSlash2 = strrchr(acDec, '\\');
  if ((NULL != pcSlash2) && ((NULL == pcSlash1) || (pcSlash2 > pcSlash1)))
    pcSlash1 = pcSlash2;
  if (NULL != pcSlash1)
    pcBase = pcSlash1 + 1;

  for (uI = 0u; ('\0' != pcBase[uI]) && ((uO + 1u) < uCap); uI++)
  {
    unsigned char uc = (unsigned char)pcBase[uI];
    if ((uc < 0x20u) || (0x7Fu == uc) || ('/' == uc) || ('\\' == uc) || (':' == uc) ||
        ('*' == uc) || ('?' == uc) || ('"' == uc) || ('<' == uc) || ('>' == uc) || ('|' == uc))
    {
      pcOut[uO++] = '_';
    }
    else
    {
      pcOut[uO++] = (char)uc;
    }
  }
  pcOut[uO] = '\0';

  while ((uO > 0u) && (('.' == pcOut[0]) || (' ' == pcOut[0])))
  {
    memmove(pcOut, pcOut + 1, uO);
    uO--;
  }
  while ((uO > 0u) && (' ' == pcOut[uO - 1u]))
    pcOut[--uO] = '\0';
  if ((0u == uO) || (0 == strcmp(pcOut, ".")) || (0 == strcmp(pcOut, "..")) ||
      (NULL != strstr(pcOut, "..")))
  {
    bf_str_copy(pcOut, uCap, "upload.bin");
  }
}

static bool_t bf__fh_query_get(dm_in const char *pcQuery, dm_in const char *pcKey,
                               dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uKLen = 0u;
  const char *pcCur = pcQuery;

  if ((NULL != pcOut) && (uCap > 0u))
    pcOut[0] = '\0';
  if ((NULL == pcQuery) || (NULL == pcKey) || ('\0' == pcKey[0]))
    return DM_FALSE;
  uKLen = strlen(pcKey);

  while ('\0' != *pcCur)
  {
    const char *pcAmp = strchr(pcCur, '&');
    size_t uSegLen = (NULL != pcAmp) ? (size_t)(pcAmp - pcCur) : strlen(pcCur);
    if ((uSegLen > uKLen) && (0 == strncmp(pcCur, pcKey, uKLen)) && ('=' == pcCur[uKLen]))
    {
      size_t uVLen = uSegLen - uKLen - 1u;
      if ((NULL != pcOut) && (uCap > 0u))
      {
        if (uVLen >= uCap)
          uVLen = uCap - 1u;
        if (uVLen > 0u)
          memcpy(pcOut, pcCur + uKLen + 1u, uVLen);
        pcOut[uVLen] = '\0';
      }
      return DM_TRUE;
    }
    if (NULL == pcAmp)
      break;
    pcCur = pcAmp + 1;
  }
  return DM_FALSE;
}

static const char *bf__http_mime_from_path(dm_in const char *pcPath)
{
  static const struct
  {
    const char *pcExt;
    const char *pcMime;
  } s_astExt[] = {
      {"png", "image/png"},
      {"jpg", "image/jpeg"},
      {"jpeg", "image/jpeg"},
      {"gif", "image/gif"},
      {"webp", "image/webp"},
      {"svg", "image/svg+xml"},
      {"pdf", "application/pdf"},
      {"html", "text/html; charset=utf-8"},
      {"htm", "text/html; charset=utf-8"},
      {"css", "text/css; charset=utf-8"},
      {"xml", "application/xml; charset=utf-8"},
      {"mp4", "video/mp4"},
      {"m4v", "video/mp4"},
      {"mov", "video/quicktime"},
      {"webm", "video/webm"},
      {"mp3", "audio/mpeg"},
      {"m4a", "audio/mp4"},
      {"ogg", "audio/ogg"},
      {"wav", "audio/wav"},
      {"json", "application/json; charset=utf-8"},
  };
  static const char *const s_apcText[] = {
      "txt", "md",   "markdown", "log", "c",    "h",    "cpp", "hpp",    "ts",  "tsx",
      "js",  "jsx",  "py",       "sh",  "csv",  "yaml", "yml", "svelte", "vue", "swift",
      "kt",  "dart", "rs",       "go",  "java", "toml", "ini", "sql",    "ps1", "bat",
  };
  const char *pcDot = (NULL != pcPath) ? strrchr(pcPath, '.') : NULL;
  char acExt[16];
  size_t uI = 0u;

  if ((NULL == pcDot) || ('\0' == pcDot[1]))
    return "application/octet-stream";
  pcDot++;
  for (uI = 0u; ('\0' != pcDot[uI]) && ((uI + 1u) < sizeof(acExt)); uI++)
    acExt[uI] = (char)tolower((unsigned char)pcDot[uI]);
  acExt[uI] = '\0';
  for (uI = 0u; uI < ARRAY_SIZE(s_astExt); uI++)
  {
    if (0 == strcmp(acExt, s_astExt[uI].pcExt))
      return s_astExt[uI].pcMime;
  }
  for (uI = 0u; uI < ARRAY_SIZE(s_apcText); uI++)
  {
    if (0 == strcmp(acExt, s_apcText[uI]))
      return "text/plain; charset=utf-8";
  }
  return "application/octet-stream";
}

/* BF-389: 当跨机 CAS 缓存文件无图片后缀（如 blob_xxx.bin 或无扩展名 SHA256）时按魔数识别 MIME */
static const char *bf__http_mime_sniff_file(dm_in const char *pcPath)
{
  dm_fs_st stReq;
  dm_file hFd = -1;
  uint8 au8Hdr[16];
  dm_buf_st stBuf;
  int iGot = 0;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return "application/octet-stream";
  memset(&stReq, 0, sizeof(stReq));
  hFd = dm_fs_open(NULL, &stReq, pcPath, UV_FS_O_RDONLY, 0, NULL);
  dm_fs_req_cleanup(&stReq);
  if (hFd < 0)
    return "application/octet-stream";

  memset(au8Hdr, 0, sizeof(au8Hdr));
  stBuf = dm_buf_init((char *)au8Hdr, sizeof(au8Hdr));
  memset(&stReq, 0, sizeof(stReq));
  iGot = dm_fs_read(NULL, &stReq, hFd, &stBuf, 1u, 0, NULL);
  dm_fs_req_cleanup(&stReq);

  memset(&stReq, 0, sizeof(stReq));
  (void)dm_fs_close(NULL, &stReq, hFd, NULL);
  dm_fs_req_cleanup(&stReq);

  if ((iGot >= 8) && (0x89u == au8Hdr[0]) && ('P' == au8Hdr[1]) && ('N' == au8Hdr[2]) &&
      ('G' == au8Hdr[3]) && (0x0Du == au8Hdr[4]) && (0x0Au == au8Hdr[5]) && (0x1Au == au8Hdr[6]) &&
      (0x0Au == au8Hdr[7]))
  {
    return "image/png";
  }
  if ((iGot >= 3) && (0xFFu == au8Hdr[0]) && (0xD8u == au8Hdr[1]) && (0xFFu == au8Hdr[2]))
  {
    return "image/jpeg";
  }
  if ((iGot >= 12) && (0 == memcmp(au8Hdr, "RIFF", 4u)) && (0 == memcmp(au8Hdr + 8u, "WEBP", 4u)))
  {
    return "image/webp";
  }
  if ((iGot >= 6) && ((0 == memcmp(au8Hdr, "GIF87a", 6u)) || (0 == memcmp(au8Hdr, "GIF89a", 6u))))
  {
    return "image/gif";
  }
  if ((iGot >= 2) && ('B' == au8Hdr[0]) && ('M' == au8Hdr[1]))
    return "image/bmp";
  if ((iGot >= 5) && (0 == memcmp(au8Hdr, "%PDF-", 5u)))
    return "application/pdf";
  return "application/octet-stream";
}

static bool_t bf__fh_is_thumbable_raster_image(dm_in const char *pcMime)
{
  if (NULL == pcMime)
    return DM_FALSE;
  /* 仅支持静态光栅图（jpeg/png/webp），排除 svg/gif，严禁对视频转码/抽帧 */
  return ((0 == strcmp(pcMime, "image/jpeg")) || (0 == strcmp(pcMime, "image/png")) ||
          (0 == strcmp(pcMime, "image/webp")))
             ? DM_TRUE
             : DM_FALSE;
}

/* ========================================================================== */
/* POST /file/upload 流式大文件落盘（<= 64 KB 块写盘，零整文件内存缓冲）       */
/* ========================================================================== */

typedef struct bf__upload_stream_ctx
{
  dm_conn_id_t u64ConnID;
  uint64 u64AuthEpoch;
  bool_t bIsOptions;
  int iErrStatus;
  int iErrCode;
  char acErrMsg[96];
  char acCorsOrigin[160];
  char acAttachmentID[64];
  char acSafeName[192];
  char acMime[128];
  char acDestPath[1024];
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  dm_file hFile;
  bool_t bFileOpen;
  uint64 u64Written;
  dm_sha256_ctx_t stSha;
  bool_t bWriteFailed;
} bf__upload_stream_ctx_st;

static int bf__upload_set_err(dm_io bf__upload_stream_ctx_st *pstCtx, dm_in int iStatus,
                              dm_in int iCode, dm_in const char *pcMsg, dm_out void **ppvOutOpt)
{
  pstCtx->iErrStatus = iStatus;
  pstCtx->iErrCode = iCode;
  bf_str_copy(pstCtx->acErrMsg, sizeof(pstCtx->acErrMsg), pcMsg);
  if (NULL != ppvOutOpt)
    *ppvOutOpt = pstCtx;
  return DM_OK;
}

static void bf__upload_close_and_unlink(dm_io bf__upload_stream_ctx_st *pstCtx, dm_in bool_t bUnl)
{
  if (DM_TRUE == pstCtx->bFileOpen)
  {
    dm_fs_st stCl;
    memset(&stCl, 0, sizeof(stCl));
    (void)dm_fs_close(NULL, &stCl, pstCtx->hFile, NULL);
    dm_fs_req_cleanup(&stCl);
    pstCtx->bFileOpen = DM_FALSE;
  }
  if ((DM_TRUE == bUnl) && ('\0' != pstCtx->acDestPath[0]))
  {
    dm_fs_st stUnl;
    memset(&stUnl, 0, sizeof(stUnl));
    (void)dm_fs_unlink(NULL, &stUnl, pstCtx->acDestPath, NULL);
    dm_fs_req_cleanup(&stUnl);
    pstCtx->acDestPath[0] = '\0';
  }
}

static void bf__upload_reply_json(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcCorsOrigin,
                                  dm_in int iStatus, dm_in const char *pcJson, dm_in size_t uLen)
{
  (void)bf__rpc_http_reply_cors(u64ConnID, pcCorsOrigin, iStatus, "application/json", pcJson,
                                (uint32)uLen);
}

static void bf__upload_reply_err(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcCorsOrigin,
                                 dm_in int iStatus, dm_in int iErr, dm_in const char *pcMsg)
{
  bf_jbuf_st stB;
  bf__jbuf_init(&stB, 192u);
  bf__jbuf_append(&stB, "{\"ok\":false,\"error\":{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "code", (int64)iErr);
  bf__jbuf_kv_str(&stB, DM_TRUE, "message", (NULL != pcMsg) ? pcMsg : "upload failed");
  bf__jbuf_append(&stB, "}}");
  bf__upload_reply_json(u64ConnID, pcCorsOrigin, iStatus, (NULL != stB.pcBuf) ? stB.pcBuf : "{}",
                        stB.uLen);
  bf__jbuf_fini(&stB);
}

static int64 bf__fh_req_i64(dm_in const dm_http_req_st *pstReq, dm_in const char *pcHdr,
                            dm_in const char *pcQKey)
{
  char acQVal[64];
  const char *pcVal = dm_http_req_header_get(pstReq, pcHdr);
  if (((NULL == pcVal) || ('\0' == pcVal[0])) &&
      (DM_TRUE == bf__fh_query_get(pstReq->pcQuery, pcQKey, acQVal, sizeof(acQVal))))
  {
    pcVal = acQVal;
  }
  return ((NULL != pcVal) && ('\0' != pcVal[0])) ? (int64)strtoll(pcVal, NULL, 10) : 0;
}

static void bf__upload_parse_headers(dm_in const dm_http_req_st *pstReq,
                                     dm_io bf__upload_stream_ctx_st *pstCtx)
{
  char acQVal[256];
  const char *pcRawName = dm_http_req_header_get(pstReq, "X-BotFlow-Filename");
  const char *pcMime = dm_http_req_header_get(pstReq, "X-BotFlow-Mime");

  if (((NULL == pcRawName) || ('\0' == pcRawName[0])) &&
      (DM_TRUE == bf__fh_query_get(pstReq->pcQuery, "filename", acQVal, sizeof(acQVal))))
  {
    pcRawName = acQVal;
  }
  bf__fh_sanitize_filename(pcRawName, pstCtx->acSafeName, sizeof(pstCtx->acSafeName));

  if ((NULL == pcMime) || ('\0' == pcMime[0]))
  {
    if (DM_TRUE == bf__fh_query_get(pstReq->pcQuery, "mime", acQVal, sizeof(acQVal)))
    {
      pcMime = acQVal;
    }
    else if ((NULL != pstReq->pcContentType) && ('\0' != pstReq->pcContentType[0]))
    {
      pcMime = pstReq->pcContentType;
    }
    else
    {
      pcMime = bf__http_mime_from_path(pstCtx->acSafeName);
    }
  }
  bf_str_copy(pstCtx->acMime, sizeof(pstCtx->acMime), pcMime);
  pstCtx->i64ProjID = bf__fh_req_i64(pstReq, "X-BotFlow-Proj-Id", "proj_id");
  pstCtx->i64BotID = bf__fh_req_i64(pstReq, "X-BotFlow-Bot-Id", "bot_id");
  pstCtx->i64ConvID = bf__fh_req_i64(pstReq, "X-BotFlow-Conv-Id", "conv_id");
}

int bf__on_http_upload_head(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser,
                            dm_out void **ppvStreamCtx)
{
  bf__upload_stream_ctx_st *pstCtx = NULL;
  char acAttachDir[896];
  uint8 au8Rand[8];
  char acRandHex[17];
  static const char s_acHex[] = "0123456789abcdef";
  dm_fs_st stOpen;
  uint32 u32I = 0u;
  int iN = 0;

  (void)pvUser;
  if ((NULL == pstReq) || (NULL == ppvStreamCtx))
    return DM_INVALID;
  *ppvStreamCtx = NULL;
  /* 严格 Origin 核验 */
  if ((NULL != pstReq->pcOrigin) && ('\0' != pstReq->pcOrigin[0]) &&
      (DM_FALSE == bf__rpc_http_origin_is_allowed(pstReq->pcOrigin)))
    return DM_PERM;
  pstCtx = (bf__upload_stream_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), BF_RPC_MEM_TAG);
  if (NULL == pstCtx)
    return DM_ALLOC;
  pstCtx->u64ConnID = pstReq->u64ConnID;
  if ((NULL != pstReq->pcOrigin) && ('\0' != pstReq->pcOrigin[0]))
    bf_str_copy(pstCtx->acCorsOrigin, sizeof(pstCtx->acCorsOrigin), pstReq->pcOrigin);
  {
    int iFErr = DM_OK;
    const char *pcFMsg = NULL;
    if (DM_TRUE == bf__rpc_session_stream_fenced(0u, &iFErr, &pcFMsg))
      return bf__upload_set_err(pstCtx, 503, iFErr, pcFMsg, ppvStreamCtx);
  }
  pstCtx->u64AuthEpoch = bf__rpc_session_auth_epoch();

  /* CORS OPTIONS 预检 */
  if ((NULL != pstReq->pcMethod) && (0 == strcmp(pstReq->pcMethod, "OPTIONS")))
  {
    pstCtx->bIsOptions = DM_TRUE;
    *ppvStreamCtx = pstCtx;
    return DM_OK;
  }

  if ((NULL != pstReq->pcMethod) ? (0 != strcmp(pstReq->pcMethod, "POST")) : DM_TRUE)
    return bf__upload_set_err(pstCtx, 405, DM_INVALID, "method not allowed", ppvStreamCtx);

  /* 强制鉴权：未授权大上传直接断流拒收，不消费 512MB 入站体 */
  if (DM_FALSE == bf__rpc_http_check_auth_req(pstReq))
  {
    if (pstReq->u64ContentLength > 65536u)
    {
      dm_free_tag(pstCtx);
      return DM_PERM;
    }
    return bf__upload_set_err(pstCtx, 401, DM_PERM,
                              "unauthorized: valid X-BotFlow-Token or Bearer token required",
                              ppvStreamCtx);
  }

  if ((DM_TRUE == pstReq->bHasContentLength) &&
      (pstReq->u64ContentLength > BF_HTTP_UPLOAD_MAX_BYTES))
  {
    dm_free_tag(pstCtx);
    return DM_OVERFLOW;
  }

  bf__upload_parse_headers(pstReq, pstCtx);

  memset(acAttachDir, 0, sizeof(acAttachDir));
  if ((DM_FALSE == bf_biz_tool_get_managed_attach_dir(acAttachDir, sizeof(acAttachDir))) ||
      (DM_OK != dm_fs_mkdir_p(acAttachDir, 0700)))
    return bf__upload_set_err(pstCtx, 500, DM_IO, "attachment dir unavailable", ppvStreamCtx);

  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  for (u32I = 0u; u32I < sizeof(au8Rand); u32I++)
  {
    acRandHex[u32I * 2u] = s_acHex[(au8Rand[u32I] >> 4u) & 0x0Fu];
    acRandHex[u32I * 2u + 1u] = s_acHex[au8Rand[u32I] & 0x0Fu];
  }
  acRandHex[16] = '\0';
  (void)snprintf(pstCtx->acAttachmentID, sizeof(pstCtx->acAttachmentID), "att_%s", acRandHex);
  iN = snprintf(pstCtx->acDestPath, sizeof(pstCtx->acDestPath), "%s/%s_%s", acAttachDir,
                pstCtx->acAttachmentID, pstCtx->acSafeName);
  if ((iN <= 0) || ((size_t)iN >= sizeof(pstCtx->acDestPath)))
    return bf__upload_set_err(pstCtx, 500, DM_OVERFLOW, "attachment path overflow", ppvStreamCtx);

  memset(&stOpen, 0, sizeof(stOpen));
  {
    int iFd = dm_fs_open(NULL, &stOpen, pstCtx->acDestPath,
                         UV_FS_O_WRONLY | UV_FS_O_CREAT | UV_FS_O_TRUNC, 0600, NULL);
    dm_fs_req_cleanup(&stOpen);
    if (iFd < 0)
      return bf__upload_set_err(pstCtx, 500, DM_IO, "failed to open upload file", ppvStreamCtx);
    pstCtx->hFile = (dm_file)iFd;
    pstCtx->bFileOpen = DM_TRUE;
  }
  dm_sha256_init(&pstCtx->stSha);
  *ppvStreamCtx = pstCtx;
  return DM_OK;
}

int bf__on_http_upload_chunk(dm_io void *pvStreamCtx, dm_in const uint8 *pu8Data,
                             dm_in uint32 u32Len)
{
  bf__upload_stream_ctx_st *pstCtx = (bf__upload_stream_ctx_st *)pvStreamCtx;
  size_t uOff = 0u;

  if (NULL == pstCtx)
    return DM_INVALID;
  if ((DM_TRUE == pstCtx->bIsOptions) || (0 != pstCtx->iErrStatus) ||
      (DM_FALSE == pstCtx->bFileOpen) || (DM_TRUE == pstCtx->bWriteFailed))
    return DM_OK;
  {
    int iFErr = DM_OK;
    const char *pcFMsg = NULL;
    if (DM_TRUE == bf__rpc_session_stream_fenced(pstCtx->u64AuthEpoch, &iFErr, &pcFMsg))
    {
      bf__upload_close_and_unlink(pstCtx, DM_TRUE);
      return bf__upload_set_err(pstCtx, 503, iFErr, pcFMsg, NULL);
    }
  }
  if ((NULL == pu8Data) || (0u == u32Len))
    return DM_OK;

  while (uOff < (size_t)u32Len)
  {
    dm_fs_st stWr;
    dm_buf_st stBuf;
    uint32 u32Chunk = (uint32)((size_t)u32Len - uOff);
    int iWr = 0;

    if (u32Chunk > 65536u)
      u32Chunk = 65536u;
    memset(&stWr, 0, sizeof(stWr));
    stBuf = dm_buf_init((char *)(uintptr_t)(pu8Data + uOff), u32Chunk);
    iWr = dm_fs_write(NULL, &stWr, pstCtx->hFile, &stBuf, 1u, (int64)pstCtx->u64Written, NULL);
    dm_fs_req_cleanup(&stWr);
    if (iWr <= 0)
    {
      pstCtx->bWriteFailed = DM_TRUE;
      return DM_IO;
    }
    dm_sha256_update(&pstCtx->stSha, pu8Data + uOff, (size_t)iWr);
    pstCtx->u64Written += (uint64)iWr;
    uOff += (size_t)iWr;
  }
  return DM_OK;
}

static void bf__rpc_blob_submit_index(dm_in const char *pcSha, dm_in int64 i64Size,
                                      dm_in const char *pcMime, dm_in const char *pcCasPath)
{
  (void)bf_svc_blob_index_upsert_async(pcSha, g_stLocalRpc.acLocalDeviceID, i64Size, pcMime,
                                       pcCasPath);
}

void bf__rpc_attach_meta_submit(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                dm_in const char *pcFilePath, dm_in const char *pcSha256,
                                dm_in const char *pcMime, dm_in int64 i64SizeBytes)
{
  bf_biz_chat_attach_meta_submit_async(i64ProjID, i64BotID, i64ConvID, pcFilePath, pcSha256, pcMime,
                                       i64SizeBytes, g_stLocalRpc.acLocalDeviceID);
}

void bf__rpc_index_msg_attachments(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                   dm_in const char *pcAttachmentsJson)
{
  bf_biz_chat_attach_index_msg_async(i64ConvID, i64BotID, pcAttachmentsJson,
                                     g_stLocalRpc.acLocalDeviceID);
}

void bf__rpc_blob_put_buffer_and_index(dm_in const uint8 *pu8Data, dm_in size_t uLen,
                                       dm_in const char *pcMime, dm_out bool_t *pbDedupOut)
{
  bf_blob_cas_put_res_st stRes;

  if (NULL != pbDedupOut)
  {
    *pbDedupOut = DM_FALSE;
  }
  if ((NULL == pu8Data) || (0u == uLen))
  {
    return;
  }
  memset(&stRes, 0, sizeof(stRes));
  if (DM_OK == blob_cas_put_buffer(pu8Data, uLen, &stRes))
  {
    if (NULL != pbDedupOut)
    {
      *pbDedupOut = stRes.bDedupHit;
    }
    bf__rpc_blob_submit_index(stRes.acSha256Hex, (int64)uLen, pcMime, stRes.acCasPath);
  }
}

void bf__on_http_upload_end(dm_io void *pvStreamCtx, dm_in int iRc)
{
  bf__upload_stream_ctx_st *pstCtx = (bf__upload_stream_ctx_st *)pvStreamCtx;
  const char *pcOrigin = NULL;

  if (NULL == pstCtx)
    return;
  pcOrigin = ('\0' != pstCtx->acCorsOrigin[0]) ? pstCtx->acCorsOrigin : NULL;
  bf__upload_close_and_unlink(pstCtx, DM_FALSE);

  if (DM_TRUE == pstCtx->bIsOptions)
  {
    (void)bf__rpc_http_reply_cors(pstCtx->u64ConnID, pcOrigin, 204, "text/plain", NULL, 0u);
    dm_free_tag(pstCtx);
    return;
  }
  if (0 == pstCtx->iErrStatus)
  {
    int iFErr = DM_OK;
    const char *pcFMsg = NULL;
    if (DM_TRUE == bf__rpc_session_stream_fenced(pstCtx->u64AuthEpoch, &iFErr, &pcFMsg))
      (void)bf__upload_set_err(pstCtx, 503, iFErr, pcFMsg, NULL);
  }
  if (0 != pstCtx->iErrStatus)
  {
    bf__upload_close_and_unlink(pstCtx, DM_TRUE);
    if (DM_OK == iRc)
      bf__upload_reply_err(pstCtx->u64ConnID, pcOrigin, pstCtx->iErrStatus, pstCtx->iErrCode,
                           pstCtx->acErrMsg);
    dm_free_tag(pstCtx);
    return;
  }
  if ((DM_OK != iRc) || (DM_TRUE == pstCtx->bWriteFailed))
  {
    bf__upload_close_and_unlink(pstCtx, DM_TRUE);
    if ((DM_OK == iRc) || (DM_TRUE == pstCtx->bWriteFailed))
      bf__upload_reply_err(pstCtx->u64ConnID, pcOrigin, 500, (DM_OK != iRc) ? iRc : DM_IO,
                           "stream upload failed");
    dm_free_tag(pstCtx);
    return;
  }

  {
    uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
    char acShaHex[DM_SHA256_HEX_SIZE];
    char acStage[1088];
    bf_blob_cas_put_res_st stCas;
    bool_t bCasDedup = DM_FALSE;
    bf_jbuf_st stB;
    int iSN = 0;

    memset(au8Dig, 0, sizeof(au8Dig));
    memset(acShaHex, 0, sizeof(acShaHex));
    memset(&stCas, 0, sizeof(stCas));
    dm_sha256_final(&pstCtx->stSha, au8Dig);
    (void)dm_sha256_to_hex(au8Dig, acShaHex, sizeof(acShaHex));

    /* D7: HTTP /file/upload 落盘后原子入 M7 SHA-256 CAS 去重存储并更新 blob_index */
    iSN = snprintf(acStage, sizeof(acStage), "%s.cas_stage", pstCtx->acDestPath);
    if ((iSN > 0) && ((size_t)iSN < sizeof(acStage)))
    {
      dm_fs_st stCp;
      memset(&stCp, 0, sizeof(stCp));
      if (0 == dm_fs_copyfile(NULL, &stCp, pstCtx->acDestPath, acStage, 0, NULL))
      {
        dm_fs_req_cleanup(&stCp);
        if (DM_OK == blob_cas_commit_file(acStage, acShaHex, &stCas))
        {
          bCasDedup = stCas.bDedupHit;
          bf__rpc_blob_submit_index(acShaHex, (int64)pstCtx->u64Written, pstCtx->acMime,
                                    stCas.acCasPath);
        }
      }
      else
        dm_fs_req_cleanup(&stCp);
    }
    if (pstCtx->i64ProjID > 0)
      bf__rpc_attach_meta_submit(pstCtx->i64ProjID, pstCtx->i64BotID, pstCtx->i64ConvID,
                                 pstCtx->acDestPath, acShaHex, pstCtx->acMime,
                                 (int64)pstCtx->u64Written);

    bf__jbuf_init(&stB, 512u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_str(&stB, DM_TRUE, "attachment_id", pstCtx->acAttachmentID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "path", pstCtx->acDestPath);
    bf__jbuf_kv_str(&stB, DM_TRUE, "name", pstCtx->acSafeName);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "size_bytes", pstCtx->u64Written);
    bf__jbuf_kv_str(&stB, DM_TRUE, "mime_type", pstCtx->acMime);
    bf__jbuf_kv_str(&stB, DM_TRUE, "sha256", acShaHex);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "cas_dedup", bCasDedup);
    bf__jbuf_kv_str(&stB, DM_TRUE, "cas_path", stCas.acCasPath);
    bf__jbuf_kv_str(&stB, DM_TRUE, "delivery_mode", "path_ref");
    bf__jbuf_append(&stB, "}");
    bf__upload_reply_json(pstCtx->u64ConnID, pcOrigin, 200, (NULL != stB.pcBuf) ? stB.pcBuf : "{}",
                          stB.uLen);
    bf__jbuf_fini(&stB);
  }
  dm_free_tag(pstCtx);
}

/* ========================================================================== */
/* GET /file/<token>[?thumb=1] 预览与 640px 轻量图片缩略图缓存                */
/* ========================================================================== */

typedef struct bf__thumb_work
{
  dm_work_st stWork;
  dm_conn_id_t u64ConnID;
  bool_t bHeadOnly;
  char acCorsOrigin[160];
  char acSrcPath[1024];
  char acThumbPath[1024];
  char acTmpThumbPath[1056];
  char acOrigMime[64];
  bool_t bThumbReady;
} bf__thumb_work_st;

static bool_t bf__fh_file_exists(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_FALSE;
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL))
  {
    if (0100000u == ((uint64)dm_fs_get_statbuf(&stFs)->st_mode & 0170000u))
      bOk = DM_TRUE;
  }
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

static void bf__fh_encode_rfc5987(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap)
{
  static const char s_acHex[] = "0123456789ABCDEF";
  size_t uI = 0u, uO = 0u;
  if ((NULL == pcOut) || (0u == uCap))
    return;
  for (uI = 0u; (NULL != pcIn) && ('\0' != pcIn[uI]); uI++)
  {
    unsigned char uc = (unsigned char)pcIn[uI];
    if ((uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') || (uc >= '0' && uc <= '9') ||
        ('-' == uc) || ('.' == uc) || ('_' == uc))
    {
      if ((uO + 1u) >= uCap)
        break;
      pcOut[uO++] = (char)uc;
    }
    else if ((uO + 3u) < uCap)
    {
      pcOut[uO++] = '%';
      pcOut[uO++] = s_acHex[(uc >> 4u) & 0x0Fu];
      pcOut[uO++] = s_acHex[uc & 0x0Fu];
    }
    else
      break;
  }
  pcOut[uO] = '\0';
}

static void bf__mime_extract_base(dm_in const char *pcMime, dm_out char *pcBaseOut,
                                  dm_in size_t uCap)
{
  size_t uO = 0u;
  const char *pcP = pcMime;

  if ((NULL == pcBaseOut) || (0u == uCap))
    return;
  pcBaseOut[0] = '\0';
  if (NULL == pcP)
    return;
  while ((' ' == *pcP) || ('\t' == *pcP))
    pcP++;
  while (('\0' != *pcP) && (';' != *pcP) && ('\r' != *pcP) && ('\n' != *pcP) && ((uO + 1u) < uCap))
  {
    pcBaseOut[uO++] = (char)tolower((unsigned char)*pcP);
    pcP++;
  }
  while ((uO > 0u) && ((' ' == pcBaseOut[uO - 1u]) || ('\t' == pcBaseOut[uO - 1u])))
    uO--;
  pcBaseOut[uO] = '\0';
}

static bool_t bf__mime_has_charset_param(dm_in const char *pcSemi)
{
  const char *pcP = pcSemi;
  while ((NULL != pcP) && (';' == *pcP))
  {
    pcP++;
    while ((' ' == *pcP) || ('\t' == *pcP))
      pcP++;
    if ((tolower((unsigned char)pcP[0]) == 'c') && (tolower((unsigned char)pcP[1]) == 'h') &&
        (tolower((unsigned char)pcP[2]) == 'a') && (tolower((unsigned char)pcP[3]) == 'r') &&
        (tolower((unsigned char)pcP[4]) == 's') && (tolower((unsigned char)pcP[5]) == 'e') &&
        (tolower((unsigned char)pcP[6]) == 't') && ('=' == pcP[7]))
      return DM_TRUE;
    pcP = strchr(pcP, ';');
  }
  return DM_FALSE;
}

static bool_t bf__mime_needs_utf8(dm_in const char *pcBaseLower)
{
  static const char *const s_apcExact[] = {
      "image/svg+xml",          "application/json",         "application/xml",
      "application/javascript", "application/x-javascript", "application/yaml",
      "application/x-yaml",     "application/toml",         "application/sql",
      "application/csv",
  };
  size_t uLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcBaseLower) || ('\0' == pcBaseLower[0]))
    return DM_FALSE;
  if (0 == strncmp(pcBaseLower, "text/", 5u))
    return DM_TRUE;
  for (uI = 0u; uI < (sizeof(s_apcExact) / sizeof(s_apcExact[0])); uI++)
  {
    if (0 == strcmp(pcBaseLower, s_apcExact[uI]))
      return DM_TRUE;
  }
  uLen = strlen(pcBaseLower);
  if ((0 == strncmp(pcBaseLower, "application/", 12u)) && (uLen > 16u))
  {
    if ((0 == strcmp(pcBaseLower + uLen - 5u, "+json")) ||
        (0 == strcmp(pcBaseLower + uLen - 4u, "+xml")))
      return DM_TRUE;
  }
  return DM_FALSE;
}

const char *bf__rpc_http_ensure_utf8_mime(dm_in const char *pcMime, dm_out char *pcOut,
                                          dm_in size_t uCap)
{
  char acClean[128];
  char acBase[96];
  size_t uC = 0u;
  const char *pcP = pcMime;
  const char *pcSemi = NULL;

  if ((NULL == pcOut) || (0u == uCap))
    return "application/octet-stream";
  if (NULL != pcP)
  {
    while ((' ' == *pcP) || ('\t' == *pcP))
      pcP++;
    while (('\0' != *pcP) && ('\r' != *pcP) && ('\n' != *pcP) && ((uC + 1u) < sizeof(acClean)))
    {
      unsigned char uc = (unsigned char)*pcP;
      if ((uc >= 0x20u) && (0x7Fu != uc))
        acClean[uC++] = (char)uc;
      pcP++;
    }
    while ((uC > 0u) && ((' ' == acClean[uC - 1u]) || ('\t' == acClean[uC - 1u])))
      uC--;
  }
  acClean[uC] = '\0';
  if (0u == uC)
  {
    bf_str_copy(pcOut, uCap, "application/octet-stream");
    return pcOut;
  }

  bf__mime_extract_base(acClean, acBase, sizeof(acBase));
  pcSemi = strchr(acClean, ';');
  if ((DM_FALSE == bf__mime_has_charset_param(pcSemi)) && (DM_TRUE == bf__mime_needs_utf8(acBase)))
  {
    (void)snprintf(pcOut, uCap, "%s; charset=utf-8", acClean);
    return pcOut;
  }
  bf_str_copy(pcOut, uCap, acClean);
  return pcOut;
}

static void bf__fh_serve_file_reply_ex(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcCorsOrigin,
                                       dm_in bool_t bHeadOnly, dm_in const char *pcPath,
                                       dm_in const char *pcMime, dm_in bool_t bDownload,
                                       dm_in const char *pcDownloadNameOpt)
{
  dm_http_hdr_kv_st astHdrs[8];
  uint32 u32Cnt = 0u;
  char acDisp[224];
  char acEffMime[160];
  char acBaseMime[96];
  const char *pcEffMime = bf__rpc_http_ensure_utf8_mime(pcMime, acEffMime, sizeof(acEffMime));
  char *pcData = NULL;
  size_t uLen = 0u;
  int iRc = dm_fs_read_file(pcPath, BF_HTTP_PREVIEW_MAX_BYTES, &pcData, &uLen);

  if (DM_OK != iRc)
  {
    bf__upload_reply_err(u64ConnID, pcCorsOrigin, 404, iRc, "file unreadable");
    return;
  }
  bf__mime_extract_base(pcEffMime, acBaseMime, sizeof(acBaseMime));
  astHdrs[u32Cnt++] = (dm_http_hdr_kv_st){"X-Content-Type-Options", "nosniff"};
  astHdrs[u32Cnt++] = (dm_http_hdr_kv_st){"Cache-Control", "no-store"};
  if (DM_TRUE == bDownload)
  {
    char acSafe[48], acAscii[48], acEnc[112];
    size_t uI = 0u;
    bf__fh_sanitize_filename(pcDownloadNameOpt, acSafe, sizeof(acSafe));
    for (uI = 0u; ('\0' != acSafe[uI]) && ((uI + 1u) < sizeof(acAscii)); uI++)
    {
      unsigned char uc = (unsigned char)acSafe[uI];
      acAscii[uI] =
          ((uc >= 0x20u) && (uc <= 0x7Eu) && ('"' != uc) && ('\\' != uc)) ? (char)uc : '_';
    }
    acAscii[uI] = '\0';
    bf__fh_encode_rfc5987(acSafe, acEnc, sizeof(acEnc));
    (void)snprintf(acDisp, sizeof(acDisp), "attachment; filename=\"%s\"; filename*=UTF-8''%s",
                   ('\0' != acAscii[0]) ? acAscii : "download.bin", acEnc);
    astHdrs[u32Cnt++] =
        (dm_http_hdr_kv_st){"Content-Security-Policy", "sandbox; default-src 'none'"};
    astHdrs[u32Cnt++] = (dm_http_hdr_kv_st){"Content-Disposition", acDisp};
  }
  else if (0 == strcmp(acBaseMime, "text/html"))
  {
    astHdrs[u32Cnt++] = (dm_http_hdr_kv_st){
        "Content-Security-Policy",
        "sandbox allow-scripts allow-forms; default-src 'none'; form-action 'none'; "
        "img-src data: blob:; style-src 'unsafe-inline'; script-src 'unsafe-inline'; "
        "font-src data:"};
  }
  else
  {
    astHdrs[u32Cnt++] = (dm_http_hdr_kv_st){"Referrer-Policy", "no-referrer"};
    if (0 == strcmp(acBaseMime, "image/svg+xml"))
    {
      astHdrs[u32Cnt++] = (dm_http_hdr_kv_st){
          "Content-Security-Policy",
          "sandbox; default-src 'none'; style-src 'unsafe-inline'; img-src data:"};
    }
  }
  if ((NULL != pcCorsOrigin) && ('\0' != pcCorsOrigin[0]) &&
      (DM_TRUE == bf__rpc_http_origin_is_allowed(pcCorsOrigin)))
  {
    astHdrs[u32Cnt++] = (dm_http_hdr_kv_st){"Access-Control-Allow-Origin", pcCorsOrigin};
    astHdrs[u32Cnt++] = (dm_http_hdr_kv_st){"Vary", "Origin"};
  }
  if (DM_TRUE == bHeadOnly)
  {
    dm_http_head_resp_st stHead = {200, pcEffMime, astHdrs, u32Cnt, (uint64)uLen, DM_FALSE};
    (void)dm_http_reply_head_ex(u64ConnID, &stHead);
  }
  else
  {
    dm_http_resp_st stResp = {200, pcEffMime, astHdrs, u32Cnt, pcData, (uint32)uLen, DM_FALSE};
    (void)dm_http_reply_ex(u64ConnID, &stResp);
  }
  dm_free(pcData);
}

static void bf__fh_serve_file_reply(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcCorsOrigin,
                                    dm_in bool_t bHeadOnly, dm_in const char *pcPath,
                                    dm_in const char *pcMime)
{
  bf__fh_serve_file_reply_ex(u64ConnID, pcCorsOrigin, bHeadOnly, pcPath, pcMime, DM_FALSE, NULL);
}

static void bf__thumb_gen_work(dm_io dm_work_st *pstWork)
{
  bf__thumb_work_st *pstW = container_of(pstWork, bf__thumb_work_st, stWork);
  char acOut[512];
  size_t uOutLen = 0u;
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;

  pstW->bThumbReady = DM_FALSE;
  if (DM_FALSE == bf__fh_file_exists("/usr/bin/sips"))
    return;

  {
    const char *apcArgs[] = {"-Z",
                             "640",
                             "-s",
                             "format",
                             "jpeg",
                             "-s",
                             "formatOptions",
                             "78",
                             pstW->acSrcPath,
                             "--out",
                             pstW->acTmpThumbPath,
                             NULL};
    memset(&stOpt, 0, sizeof(stOpt));
    memset(&stRes, 0, sizeof(stRes));
    stOpt.pcExe = "/usr/bin/sips";
    stOpt.ppcArgs = apcArgs;
    stOpt.u32TimeoutMs = 4000u;
    stOpt.u32MaxOutBytes = sizeof(acOut) - 1u;
    stOpt.bHideWindow = DM_TRUE;
    stOpt.bMergeStderr = DM_TRUE;
    if ((DM_OK == dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut) - 1u, &uOutLen, &stRes)) &&
        (DM_FALSE == stRes.bTimedOut) && (0 == stRes.iExitCode) &&
        (DM_TRUE == bf__fh_file_exists(pstW->acTmpThumbPath)))
    {
      dm_fs_st stRen;
      memset(&stRen, 0, sizeof(stRen));
      if (0 == dm_fs_rename(NULL, &stRen, pstW->acTmpThumbPath, pstW->acThumbPath, NULL))
      {
        pstW->bThumbReady = DM_TRUE;
      }
      dm_fs_req_cleanup(&stRen);
    }
    if (DM_FALSE == pstW->bThumbReady)
    {
      dm_fs_st stUnl;
      memset(&stUnl, 0, sizeof(stUnl));
      (void)dm_fs_unlink(NULL, &stUnl, pstW->acTmpThumbPath, NULL);
      dm_fs_req_cleanup(&stUnl);
    }
  }
}

static void bf__thumb_gen_after(dm_io dm_work_st *pstWork, dm_in int iStatus)
{
  bf__thumb_work_st *pstW = container_of(pstWork, bf__thumb_work_st, stWork);
  const char *pcOrigin = ('\0' != pstW->acCorsOrigin[0]) ? pstW->acCorsOrigin : NULL;

  if ((0 == iStatus) && (DM_TRUE == pstW->bThumbReady))
  {
    bf__fh_serve_file_reply(pstW->u64ConnID, pcOrigin, pstW->bHeadOnly, pstW->acThumbPath,
                            "image/jpeg");
  }
  else
  {
    /* 缩略图生成失败优雅回退原图 */
    bf__fh_serve_file_reply(pstW->u64ConnID, pcOrigin, pstW->bHeadOnly, pstW->acSrcPath,
                            pstW->acOrigMime);
  }
  dm_free_tag(pstW);
}

static bool_t bf__fh_build_thumb_paths(dm_in const char *pcSrcPath, dm_out char *pcThumbPath,
                                       dm_in size_t uCap, dm_out char *pcTmpPath,
                                       dm_in size_t uTmpCap)
{
  char acAttachDir[896];
  char acThumbDir[928];
  char acKeyIn[1120];
  dm_fs_st stFs;
  int64 i64Mtime = 0;
  uint64 u64Size = 0u;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  char acHex[DM_SHA256_HEX_SIZE];
  int iN = 0;

  if (DM_FALSE == bf_biz_tool_get_managed_attach_dir(acAttachDir, sizeof(acAttachDir)))
  {
    return DM_FALSE;
  }
  iN = snprintf(acThumbDir, sizeof(acThumbDir), "%s/.thumbs", acAttachDir);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acThumbDir)))
    return DM_FALSE;
  if (DM_OK != dm_fs_mkdir_p(acThumbDir, 0700))
    return DM_FALSE;

  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcSrcPath, NULL))
  {
    const dm_stat_st *pstSb = dm_fs_get_statbuf(&stFs);
    i64Mtime = (int64)pstSb->st_mtim.tv_sec;
    u64Size = (uint64)pstSb->st_size;
  }
  dm_fs_req_cleanup(&stFs);

  (void)snprintf(acKeyIn, sizeof(acKeyIn), "%s|%lld|%llu", pcSrcPath, (long long)i64Mtime,
                 (unsigned long long)u64Size);
  memset(au8Dig, 0, sizeof(au8Dig));
  memset(acHex, 0, sizeof(acHex));
  (void)dm_sha256_buf(acKeyIn, strlen(acKeyIn), au8Dig);
  (void)dm_sha256_to_hex(au8Dig, acHex, sizeof(acHex));
  acHex[24] = '\0';

  iN = snprintf(pcThumbPath, uCap, "%s/%s.jpg", acThumbDir, acHex);
  if ((iN <= 0) || ((size_t)iN >= uCap))
    return DM_FALSE;
  iN = snprintf(pcTmpPath, uTmpCap, "%s/%s_%lld.tmp.jpg", acThumbDir, acHex,
                (long long)bf_now_utc_ms());
  if ((iN <= 0) || ((size_t)iN >= uTmpCap))
    return DM_FALSE;
  return DM_TRUE;
}

static bool_t bf__preview_try_thumb(dm_in const dm_http_req_st *pstReq,
                                    dm_in const char *pcCorsOrigin, dm_in bool_t bHeadOnly,
                                    dm_in const char *pcPath, dm_in const char *pcMime)
{
  char acThumbPath[1024];
  char acTmpPath[1056];
  bf__thumb_work_st *pstW = NULL;

  if (DM_FALSE == bf__fh_build_thumb_paths(pcPath, acThumbPath, sizeof(acThumbPath), acTmpPath,
                                           sizeof(acTmpPath)))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bf__fh_file_exists(acThumbPath))
  {
    bf__fh_serve_file_reply(pstReq->u64ConnID, pcCorsOrigin, bHeadOnly, acThumbPath, "image/jpeg");
    return DM_TRUE;
  }
  pstW = (bf__thumb_work_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if (NULL == pstW)
  {
    return DM_FALSE;
  }
  pstW->u64ConnID = pstReq->u64ConnID;
  pstW->bHeadOnly = bHeadOnly;
  if (NULL != pcCorsOrigin)
  {
    bf_str_copy(pstW->acCorsOrigin, sizeof(pstW->acCorsOrigin), pcCorsOrigin);
  }
  bf_str_copy(pstW->acSrcPath, sizeof(pstW->acSrcPath), pcPath);
  bf_str_copy(pstW->acThumbPath, sizeof(pstW->acThumbPath), acThumbPath);
  bf_str_copy(pstW->acTmpThumbPath, sizeof(pstW->acTmpThumbPath), acTmpPath);
  bf_str_copy(pstW->acOrigMime, sizeof(pstW->acOrigMime), pcMime);
  if (0 == dm_queue_work(dm_default_loop(), &pstW->stWork, bf__thumb_gen_work, bf__thumb_gen_after))
  {
    return DM_TRUE;
  }
  dm_free_tag(pstW);
  return DM_FALSE;
}

void bf__on_http_file_preview(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  const char *pcCorsOrigin = NULL;
  const char *pcMime = NULL;
  char acPath[1024], acMimeHint[96], acTokName[160], acQName[256], acFlag[16];
  bool_t bHeadOnly = DM_FALSE;
  bool_t bDownload = DM_FALSE;
  uint32 u32Rem = 0u;
  int iRc = DM_OK;

  (void)pvUser;
  if ((NULL == pstReq) || (NULL == pstReq->pcPath))
    return;
  if ((DM_FALSE == g_stLocalRpc.bInited) || (DM_TRUE == bf__rpc_session_is_switching()))
  {
    bf__upload_reply_err(pstReq->u64ConnID, NULL, 503,
                         bf__rpc_session_is_switching() ? BF_SEC_E_ACCOUNT_SWITCHING
                                                        : DM_LINK_ERR_STATE,
                         "account switch in progress");
    return;
  }
  if ((NULL != pstReq->pcOrigin) && ('\0' != pstReq->pcOrigin[0]))
  {
    if (DM_FALSE == bf__rpc_http_origin_is_allowed(pstReq->pcOrigin))
    {
      bf__upload_reply_err(pstReq->u64ConnID, NULL, 403, DM_PERM, "origin not allowed");
      return;
    }
    pcCorsOrigin = pstReq->pcOrigin;
  }
  if ((NULL != pstReq->pcMethod) && (0 == strcmp(pstReq->pcMethod, "OPTIONS")))
  {
    (void)bf__rpc_http_reply_cors(pstReq->u64ConnID, pcCorsOrigin, 204, "text/plain", NULL, 0u);
    return;
  }
  if ((NULL == pstReq->pcMethod) ||
      ((0 != strcmp(pstReq->pcMethod, "GET")) && (0 != strcmp(pstReq->pcMethod, "HEAD"))))
  {
    bf__upload_reply_err(pstReq->u64ConnID, pcCorsOrigin, 405, DM_INVALID, "method not allowed");
    return;
  }
  bHeadOnly = (0 == strcmp(pstReq->pcMethod, "HEAD")) ? DM_TRUE : DM_FALSE;
  if (0 != strncmp(pstReq->pcPath, "/file/", 6u))
  {
    bf__upload_reply_err(pstReq->u64ConnID, pcCorsOrigin, 404, DM_NOT_FOUND, "not found");
    return;
  }
  memset(acPath, 0, sizeof(acPath));
  memset(acMimeHint, 0, sizeof(acMimeHint));
  memset(acTokName, 0, sizeof(acTokName));
  if (DM_TRUE == bHeadOnly)
    iRc = bf_biz_tool_file_preview_token_peek_ex(pstReq->pcPath + 6u, bf_now_utc_ms(), acPath,
                                                 sizeof(acPath), acMimeHint, sizeof(acMimeHint),
                                                 acTokName, sizeof(acTokName), &u32Rem);
  else
    iRc = bf_biz_tool_file_preview_token_consume_ex(pstReq->pcPath + 6u, bf_now_utc_ms(), acPath,
                                                    sizeof(acPath), acMimeHint, sizeof(acMimeHint),
                                                    acTokName, sizeof(acTokName), &u32Rem);
  if (DM_OK != iRc)
  {
    bf__upload_reply_err(pstReq->u64ConnID, pcCorsOrigin, (DM_PERM == iRc) ? 403 : 404, iRc,
                         "preview token invalid or expired");
    return;
  }

  if (('\0' != acMimeHint[0]) && (0 != strcmp(acMimeHint, "application/octet-stream")))
    pcMime = acMimeHint;
  else
  {
    pcMime = bf__http_mime_from_path(acPath);
    if (0 == strcmp(pcMime, "application/octet-stream"))
      pcMime = bf__http_mime_sniff_file(acPath);
  }
  if ((DM_TRUE == bf__fh_query_get(pstReq->pcQuery, "download", acFlag, sizeof(acFlag))) &&
      (0 == strcmp(acFlag, "1")))
    bDownload = DM_TRUE;

  if (DM_TRUE == bDownload)
  {
    const char *pcDlName = ('\0' != acTokName[0]) ? acTokName : acPath;
    if ((DM_TRUE == bf__fh_query_get(pstReq->pcQuery, "filename", acQName, sizeof(acQName))) &&
        ('\0' != acQName[0]))
      pcDlName = acQName;
    bf__fh_serve_file_reply_ex(pstReq->u64ConnID, pcCorsOrigin, bHeadOnly, acPath, pcMime, DM_TRUE,
                               pcDlName);
    return;
  }
  if ((DM_TRUE == bf__fh_query_get(pstReq->pcQuery, "thumb", acFlag, sizeof(acFlag))) &&
      (0 == strcmp(acFlag, "1")) && (DM_TRUE == bf__fh_is_thumbable_raster_image(pcMime)) &&
      (DM_TRUE == bf__preview_try_thumb(pstReq, pcCorsOrigin, bHeadOnly, acPath, pcMime)))
    return;

  bf__fh_serve_file_reply_ex(pstReq->u64ConnID, pcCorsOrigin, bHeadOnly, acPath, pcMime, DM_FALSE,
                             NULL);
}
