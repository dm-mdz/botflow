/**
 ******************************************************************************
 * @file    bf_svc_blob_frame.c
 * @brief   M7 BLOB 跨端分片拉取协议处理（0x10..0x15）、60s 空闲上传会话清理与
 *          blob_index 只读查重接口（零跨 svc 依赖，严守 BF-ARCH-01/02）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.blob.frame"

#include "bf_svc_blob_priv.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

extern bool_t bf__blob_get_data_dir(dm_out char *pcOut, dm_in size_t uCap);

#define BF_BLOB__PEER_SESS_MAX 32u
#define BF_BLOB__PEER_IDLE_MS 60000LL
#define BF_BLOB__PEER_ID_CAP 64u

typedef struct bf__blob_peer_sess
{
  bool_t bUsed;
  uint32 u32OwnerID;
  char acPeerID[BF_BLOB__PEER_ID_CAP];
  int64 i64LastActiveMs;
} bf__blob_peer_sess_st;

typedef struct bf__blob_idx_job
{
  char acSha[65];
  char acOrigin[BF_BLOB__PEER_ID_CAP];
  int64 i64Size;
  char acPath[512];
  int64 i64NowMs;
} bf__blob_idx_job_st;

static bf__blob_peer_sess_st g_astBlobPeerSess[BF_BLOB__PEER_SESS_MAX];

static uint32 bf__bf_owner_for_peer(dm_in const char *pcPeerID)
{
  uint32 u32H = 2166136261u;
  size_t uI = 0u;
  for (uI = 0u; (NULL != pcPeerID) && ('\0' != pcPeerID[uI]); uI++)
  {
    u32H ^= (uint32)(unsigned char)pcPeerID[uI];
    u32H *= 16777619u;
  }
  return (0u == u32H) ? 1u : u32H;
}

static void bf__bf_touch_sess(dm_in uint32 u32OwnerID, dm_in const char *pcPeerID,
                              dm_in bool_t bRemove)
{
  uint32 u32I = 0u;
  bf__blob_peer_sess_st *pstFree = NULL;

  for (u32I = 0u; u32I < BF_BLOB__PEER_SESS_MAX; u32I++)
  {
    if ((DM_TRUE == g_astBlobPeerSess[u32I].bUsed) &&
        (g_astBlobPeerSess[u32I].u32OwnerID == u32OwnerID))
    {
      if (DM_TRUE == bRemove)
      {
        memset(&g_astBlobPeerSess[u32I], 0, sizeof(g_astBlobPeerSess[u32I]));
      }
      else
      {
        g_astBlobPeerSess[u32I].i64LastActiveMs = bf_now_utc_ms();
      }
      return;
    }
    if ((NULL == pstFree) && (DM_FALSE == g_astBlobPeerSess[u32I].bUsed))
    {
      pstFree = &g_astBlobPeerSess[u32I];
    }
  }
  if ((DM_FALSE == bRemove) && (NULL != pstFree))
  {
    pstFree->bUsed = DM_TRUE;
    pstFree->u32OwnerID = u32OwnerID;
    bf_str_copy(pstFree->acPeerID, sizeof(pstFree->acPeerID), pcPeerID);
    pstFree->i64LastActiveMs = bf_now_utc_ms();
  }
}

static int bf__bf_idx_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf__blob_idx_job_st *pstJ = (const bf__blob_idx_job_st *)pvUser;
  bf_blob_index_rec_st stRec;

  memset(&stRec, 0, sizeof(stRec));
  stRec.pcSha256Hex = pstJ->acSha;
  stRec.pcOriginDeviceID = pstJ->acOrigin;
  stRec.i64SizeBytes = pstJ->i64Size;
  stRec.pcMimeType = "application/octet-stream";
  stRec.pcLocalCachedPath = pstJ->acPath;
  stRec.i64LastAccessMs = pstJ->i64NowMs;
  return blob_index_upsert(pstDb, &stRec);
}

void bf_svc_blob_set_committed_cb(dm_in bf_blob_committed_cb pfCb, dm_io void *pvUser)
{
  if (DM_TRUE != g_stBlob.bInit)
  {
    return;
  }
  dm_mutex_lock(&g_stBlob.stLock);
  g_stBlob.pfCommittedCb = pfCb;
  g_stBlob.pvCommittedUser = pvUser;
  dm_mutex_unlock(&g_stBlob.stLock);
}

static void bf__bf_idx_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__blob_idx_job_st *pstJ = (bf__blob_idx_job_st *)pvUser;
  bf_blob_committed_cb pfCb = NULL;
  void *pvCbUser = NULL;

  if ((DM_OK == iRc) && (NULL != pstJ) && (DM_TRUE == g_stBlob.bInit))
  {
    dm_mutex_lock(&g_stBlob.stLock);
    pfCb = g_stBlob.pfCommittedCb;
    pvCbUser = g_stBlob.pvCommittedUser;
    dm_mutex_unlock(&g_stBlob.stLock);
    if (NULL != pfCb)
    {
      pfCb(pstJ->acSha, pstJ->acPath, pvCbUser);
    }
  }
  if (NULL != pstJ)
  {
    dm_free_tag(pstJ);
  }
}

static void bf__bf_handle_attach_req(dm_in const char *pcPeerID, dm_in const uint8 *pu8Data,
                                     dm_in uint32 u32Len, dm_in bf_blob_send_frame_fn pfSend,
                                     dm_io void *pvSendUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const char *pcSha = NULL;
  const char *pcReqID = NULL;
  uint8 *pu8Raw = NULL;
  size_t uRawLen = 0u;
  char acInit[384];
  char acCommit[256];
  size_t uOff = 0u;
  int iLen = 0;

  if (NULL == pfSend)
  {
    return;
  }
  pstDoc = dm_json_read((const char *)pu8Data, (size_t)u32Len, 4096u, &iErr);
  if (NULL == pstDoc)
  {
    return;
  }
  pcSha = dm_json_str(dm_json_doc_root(pstDoc), "/sha256", "");
  pcReqID = dm_json_str(dm_json_doc_root(pstDoc), "/req_id", "pull");
  if ((64u != strlen(pcSha)) ||
      (DM_OK != blob_cas_get_buffer(pcSha, BF_BLOB_FILE_MAX, &pu8Raw, &uRawLen)))
  {
    dm_json_doc_free(pstDoc);
    return;
  }
  iLen = snprintf(acInit, sizeof(acInit),
                  "{\"upload_id\":\"%s\",\"filename\":\"blob_%.12s.bin\","
                  "\"mime_type\":\"application/octet-stream\",\"proj_id\":0,\"size_bytes\":%llu}",
                  pcReqID, pcSha, (unsigned long long)uRawLen);
  if ((iLen > 0) && ((size_t)iLen < sizeof(acInit)))
  {
    (void)pfSend(pcPeerID, BF_BLOB_FRAME_UPLOAD_INIT, acInit, (uint32)iLen, pvSendUser);
  }
  while (uOff < uRawLen)
  {
    uint32 u32Chunk = (uint32)(((uRawLen - uOff) > (size_t)BF_BLOB_CHUNK_MIN) ? BF_BLOB_CHUNK_MIN
                                                                              : (uRawLen - uOff));
    uint8 *pu8Pkt = (uint8 *)dm_malloc_tag(8u + (size_t)u32Chunk, DM_MEM_TAG_LINK_FRAME);
    if (NULL == pu8Pkt)
    {
      break;
    }
    pu8Pkt[0] = (uint8)((uint64)uOff >> 56u);
    pu8Pkt[1] = (uint8)((uint64)uOff >> 48u);
    pu8Pkt[2] = (uint8)((uint64)uOff >> 40u);
    pu8Pkt[3] = (uint8)((uint64)uOff >> 32u);
    pu8Pkt[4] = (uint8)((uint64)uOff >> 24u);
    pu8Pkt[5] = (uint8)((uint64)uOff >> 16u);
    pu8Pkt[6] = (uint8)((uint64)uOff >> 8u);
    pu8Pkt[7] = (uint8)((uint64)uOff & 0xFFu);
    memcpy(pu8Pkt + 8u, pu8Raw + uOff, (size_t)u32Chunk);
    (void)pfSend(pcPeerID, BF_BLOB_FRAME_UPLOAD_CHUNK, pu8Pkt, 8u + u32Chunk, pvSendUser);
    dm_free_tag(pu8Pkt);
    uOff += (size_t)u32Chunk;
  }
  iLen = snprintf(acCommit, sizeof(acCommit), "{\"upload_id\":\"%s\",\"sha256\":\"%s\"}", pcReqID,
                  pcSha);
  if ((iLen > 0) && ((size_t)iLen < sizeof(acCommit)))
  {
    (void)pfSend(pcPeerID, BF_BLOB_FRAME_UPLOAD_COMMIT, acCommit, (uint32)iLen, pvSendUser);
  }
  dm_free_tag(pu8Raw);
  dm_json_doc_free(pstDoc);
}

static void bf__bf_handle_commit(dm_in const char *pcPeerID, dm_in uint32 u32Owner,
                                 dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                                 dm_in bf_blob_send_frame_fn pfSend, dm_io void *pvSendUser)
{
  char *pcAck = NULL;
  int iErr = DM_OK;
  dm_json_doc_t *pstAck = NULL;
  bf__blob_idx_job_st *pstJ = NULL;

  if ((DM_OK == blob_upload_commit(u32Owner, (const char *)pu8Data, (size_t)u32Len, &pcAck)) &&
      (NULL != pcAck))
  {
    pstAck = dm_json_read(pcAck, strlen(pcAck), 4096u, &iErr);
    if (NULL != pstAck)
    {
      pstJ = (bf__blob_idx_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
      if (NULL != pstJ)
      {
        const dm_json_val_t *pstR = dm_json_doc_root(pstAck);
        bf_str_copy(pstJ->acSha, sizeof(pstJ->acSha), dm_json_str(pstR, "/sha256", ""));
        bf_str_copy(pstJ->acOrigin, sizeof(pstJ->acOrigin), pcPeerID);
        pstJ->i64Size = dm_json_int(pstR, "/size_bytes", 0);
        bf_str_copy(pstJ->acPath, sizeof(pstJ->acPath), dm_json_str(pstR, "/rel_path", ""));
        pstJ->i64NowMs = bf_now_utc_ms();
        if (DM_OK != dm_db_submit(bf__bf_idx_db_job, bf__bf_idx_done, pstJ))
        {
          dm_free_tag(pstJ);
        }
      }
      dm_json_doc_free(pstAck);
    }
    if (NULL != pfSend)
    {
      (void)pfSend(pcPeerID, BF_BLOB_FRAME_UPLOAD_ACK, pcAck, (uint32)strlen(pcAck), pvSendUser);
    }
  }
  bf__bf_touch_sess(u32Owner, pcPeerID, DM_TRUE);
  if (NULL != pcAck)
  {
    dm_json_free(pcAck);
  }
}

bf_blob_idx_state_et blob_index_lookup_state_db(dm_in dm_db_st *pstDb,
                                                dm_in const char *pcSha256Hex)
{
  dm_stmt_st *pstStmt = NULL;
  int iStep = 0;

  if ((NULL == pstDb) || (DM_FALSE == bf__blob_sha256_valid(pcSha256Hex)))
  {
    return BF_BLOB_IDX_ERR;
  }
  if (DM_OK != dm_db_prep(pstDb, "SELECT 1 FROM blob_index WHERE sha256=?1;", &pstStmt))
  {
    return BF_BLOB_IDX_ERR;
  }
  if (DM_OK != dm_db_bind_text(pstStmt, 1, pcSha256Hex, -1))
  {
    dm_db_finalize(pstStmt);
    return BF_BLOB_IDX_ERR;
  }
  iStep = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_DB_ROW == iStep)
  {
    return BF_BLOB_IDX_EXISTS;
  }
  if (DM_DB_DONE == iStep)
  {
    return BF_BLOB_IDX_ABSENT;
  }
  return BF_BLOB_IDX_ERR;
}

bool_t blob_index_exists_db(dm_in dm_db_st *pstDb, dm_in const char *pcSha256Hex)
{
  return (BF_BLOB_IDX_EXISTS == blob_index_lookup_state_db(pstDb, pcSha256Hex)) ? DM_TRUE
                                                                                : DM_FALSE;
}

static bool_t bf__bf_sha256_valid(dm_in const char *pcHex)
{
  size_t uI = 0u;

  if (NULL == pcHex)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < 64u; uI++)
  {
    char cCh = pcHex[uI];
    bool_t bOk =
        (((cCh >= '0') && (cCh <= '9')) || ((cCh >= 'a') && (cCh <= 'f'))) ? DM_TRUE : DM_FALSE;
    if (DM_FALSE == bOk)
    {
      return DM_FALSE;
    }
  }
  return ('\0' == pcHex[64]) ? DM_TRUE : DM_FALSE;
}

static void bf__bf_norm_slashes_inplace(dm_io char *pcPath)
{
  size_t uI = 0u;
  size_t uLen = 0u;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return;
  }
  for (uI = 0u; '\0' != pcPath[uI]; uI++)
  {
    if ('\\' == pcPath[uI])
    {
      pcPath[uI] = '/';
    }
  }
  uLen = strlen(pcPath);
  while ((uLen > 1u) && ('/' == pcPath[uLen - 1u]))
  {
    if ((3u == uLen) && (':' == pcPath[1]))
    {
      break;
    }
    pcPath[--uLen] = '\0';
  }
}

static bool_t bf__bf_is_abs_path(dm_in const char *pcPath)
{
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  if ('/' == pcPath[0])
  {
    return DM_TRUE;
  }
  if ((((pcPath[0] >= 'A') && (pcPath[0] <= 'Z')) || ((pcPath[0] >= 'a') && (pcPath[0] <= 'z'))) &&
      (':' == pcPath[1]))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf__bf_has_dotdot(dm_in const char *pcPath)
{
  size_t uLen = 0u;
  size_t uI = 0u;
  size_t uSeg = 0u;

  if (NULL == pcPath)
  {
    return DM_TRUE;
  }
  uLen = strlen(pcPath);
  for (uI = 0u; uI <= uLen; uI++)
  {
    if ((uI == uLen) || ('/' == pcPath[uI]) || ('\\' == pcPath[uI]))
    {
      if ((2u == (uI - uSeg)) && ('.' == pcPath[uSeg]) && ('.' == pcPath[uSeg + 1u]))
      {
        return DM_TRUE;
      }
      uSeg = uI + 1u;
    }
  }
  return DM_FALSE;
}

static bool_t bf__bf_is_regular_file(dm_in const char *pcPath, dm_out int64 *pi64SizeOut)
{
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;

  if (NULL != pi64SizeOut)
  {
    *pi64SizeOut = 0;
  }
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL))
  {
    const dm_stat_st *pstSb = dm_fs_get_statbuf(&stFs);
    if (0100000u == ((uint64)pstSb->st_mode & 0170000u))
    {
      bOk = DM_TRUE;
      if (NULL != pi64SizeOut)
      {
        *pi64SizeOut = (int64)pstSb->st_size;
      }
    }
  }
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

static bool_t bf__bf_resolve_candidate(dm_in const char *pcDataDir, dm_in const char *pcCachedPath,
                                       dm_out char *pcOut, dm_in size_t uCap)
{
  char acCand[512];
  int iN = 0;

  if ((NULL == pcCachedPath) || ('\0' == pcCachedPath[0]) ||
      (DM_TRUE == bf__bf_has_dotdot(pcCachedPath)))
  {
    return DM_FALSE;
  }
  memset(acCand, 0, sizeof(acCand));
  if (DM_TRUE == bf__bf_is_abs_path(pcCachedPath))
  {
    bf_str_copy(acCand, sizeof(acCand), pcCachedPath);
  }
  else if ((NULL != pcDataDir) && ('\0' != pcDataDir[0]))
  {
    iN = snprintf(acCand, sizeof(acCand), "%s/%s", pcDataDir, pcCachedPath);
    if ((iN <= 0) || ((size_t)iN >= sizeof(acCand)))
    {
      return DM_FALSE;
    }
  }
  else
  {
    return DM_FALSE;
  }
  bf__bf_norm_slashes_inplace(acCand);
  if (DM_FALSE == bf__bf_is_regular_file(acCand, NULL))
  {
    return DM_FALSE;
  }
  bf_str_copy(pcOut, uCap, acCand);
  return DM_TRUE;
}

int blob_index_resolve_local_path_db(dm_in dm_db_st *pstDb, dm_in const char *pcSha256Hex,
                                     dm_out char *pcPathOut, dm_in size_t uPathCap,
                                     dm_out char *pcMimeOutOpt, dm_in size_t uMimeCap)
{
  char acDataDir[384];
  char acCached[512];
  char acCasPath[512];
  dm_stmt_st *pstStmt = NULL;
  int iN = 0;

  if ((NULL != pcPathOut) && (uPathCap > 0u))
  {
    pcPathOut[0] = '\0';
  }
  if ((NULL != pcMimeOutOpt) && (uMimeCap > 0u))
  {
    pcMimeOutOpt[0] = '\0';
  }
  if ((NULL == pstDb) || (NULL == pcPathOut) || (0u == uPathCap) ||
      (DM_FALSE == bf__bf_sha256_valid(pcSha256Hex)))
  {
    return DM_INVALID;
  }

  memset(acDataDir, 0, sizeof(acDataDir));
  if (DM_TRUE == bf__blob_get_data_dir(acDataDir, sizeof(acDataDir)))
  {
    bf__bf_norm_slashes_inplace(acDataDir);
  }

  memset(acCached, 0, sizeof(acCached));
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT local_cached_path, mime_type FROM blob_index WHERE sha256=?1;",
                          &pstStmt))
  {
    (void)dm_db_bind_text(pstStmt, 1, pcSha256Hex, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_str_copy(acCached, sizeof(acCached), dm_db_col_text(pstStmt, 0));
      if ((NULL != pcMimeOutOpt) && (uMimeCap > 0u))
      {
        bf_str_copy(pcMimeOutOpt, uMimeCap, dm_db_col_text(pstStmt, 1));
      }
    }
    dm_db_finalize(pstStmt);
  }

  if (DM_TRUE == bf__bf_resolve_candidate(acDataDir, acCached, pcPathOut, uPathCap))
  {
    return DM_OK;
  }

  if ('\0' != acDataDir[0])
  {
    iN = snprintf(acCasPath, sizeof(acCasPath), "%s/files/blobs/sha256/%c%c/%c%c/%s", acDataDir,
                  pcSha256Hex[0], pcSha256Hex[1], pcSha256Hex[2], pcSha256Hex[3], pcSha256Hex);
    if ((iN > 0) && ((size_t)iN < sizeof(acCasPath)) &&
        (DM_TRUE == bf__bf_is_regular_file(acCasPath, NULL)))
    {
      bf_str_copy(pcPathOut, uPathCap, acCasPath);
      return DM_OK;
    }
  }
  return DM_NOT_FOUND;
}

static void bf__bf_stage_cas_from_local(dm_in const char *pcLocalPath, dm_in const char *pcShaHex,
                                        dm_out char *pcCasPathOut, dm_in size_t uCap)
{
  char acDataDir[384];
  char acCasDir[448];
  char acCasPath[512];
  char acStage[544];
  dm_fs_st stCp;
  bf_blob_cas_put_res_st stRes;
  int iN = 0;

  if ((NULL != pcCasPathOut) && (uCap > 0u))
  {
    pcCasPathOut[0] = '\0';
  }
  if (DM_FALSE == bf__blob_get_data_dir(acDataDir, sizeof(acDataDir)))
  {
    return;
  }
  bf__bf_norm_slashes_inplace(acDataDir);
  iN = snprintf(acCasDir, sizeof(acCasDir), "%s/files/blobs/sha256/%c%c/%c%c", acDataDir,
                pcShaHex[0], pcShaHex[1], pcShaHex[2], pcShaHex[3]);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acCasDir)))
  {
    return;
  }
  iN = snprintf(acCasPath, sizeof(acCasPath), "%s/%s", acCasDir, pcShaHex);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acCasPath)))
  {
    return;
  }
  if (DM_TRUE == bf__bf_is_regular_file(acCasPath, NULL))
  {
    /* S1223-152656 BE P2: promote active inflight slot so sibling rollback cannot unlink */
    bf__blob_inflight_promote(pcShaHex);
    bf_str_copy(pcCasPathOut, uCap, acCasPath);
    return;
  }
  if (DM_OK != dm_fs_mkdir_p(acCasDir, 0700))
  {
    return;
  }
  iN = snprintf(acStage, sizeof(acStage), "%s/.idx_%lld.tmp", acCasDir, (long long)bf_now_utc_ms());
  if ((iN <= 0) || ((size_t)iN >= sizeof(acStage)))
  {
    return;
  }
  memset(&stCp, 0, sizeof(stCp));
  if (0 == dm_fs_copyfile(NULL, &stCp, pcLocalPath, acStage, 0, NULL))
  {
    dm_fs_req_cleanup(&stCp);
    memset(&stRes, 0, sizeof(stRes));
    if (DM_OK == blob_cas_commit_file(acStage, pcShaHex, &stRes))
    {
      bf__bf_norm_slashes_inplace(stRes.acCasPath);
      bf_str_copy(pcCasPathOut, uCap, stRes.acCasPath);
    }
    else
    {
      dm_fs_st stUnl;
      memset(&stUnl, 0, sizeof(stUnl));
      (void)dm_fs_unlink(NULL, &stUnl, acStage, NULL);
      dm_fs_req_cleanup(&stUnl);
    }
  }
  else
  {
    dm_fs_req_cleanup(&stCp);
  }
}

int blob_index_ensure_local_file_db(dm_in dm_db_st *pstDb, dm_in const char *pcLocalPath,
                                    dm_in const char *pcKnownSha256Opt, dm_in const char *pcMimeOpt,
                                    dm_in const char *pcOriginDevOpt, dm_out char *pcShaOutOpt,
                                    dm_in size_t uShaOutCap)
{
  int64 i64Size = 0;
  char acShaHex[DM_SHA256_HEX_SIZE];
  char acCasPath[512];
  char acLocalNorm[512];
  bf_blob_index_rec_st stRec;

  if ((NULL != pcShaOutOpt) && (uShaOutCap > 0u))
  {
    pcShaOutOpt[0] = '\0';
  }
  if ((NULL == pstDb) || (NULL == pcLocalPath) || ('\0' == pcLocalPath[0]))
  {
    return DM_INVALID;
  }
  if (DM_FALSE == bf__bf_is_regular_file(pcLocalPath, &i64Size))
  {
    return DM_NOT_FOUND;
  }
  if ((i64Size <= 0) || ((uint64)i64Size > (uint64)BF_BLOB_FILE_MAX))
  {
    return DM_INVALID;
  }

  memset(acShaHex, 0, sizeof(acShaHex));
  if (DM_TRUE == bf__bf_sha256_valid(pcKnownSha256Opt))
  {
    bf_str_copy(acShaHex, sizeof(acShaHex), pcKnownSha256Opt);
  }
  else
  {
    uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
    int iRc = dm_sha256_file(pcLocalPath, au8Dig);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    iRc = dm_sha256_to_hex(au8Dig, acShaHex, sizeof(acShaHex));
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  if ((NULL != pcShaOutOpt) && (uShaOutCap > 0u))
  {
    bf_str_copy(pcShaOutOpt, uShaOutCap, acShaHex);
  }

  memset(acCasPath, 0, sizeof(acCasPath));
  bf__bf_stage_cas_from_local(pcLocalPath, acShaHex, acCasPath, sizeof(acCasPath));

  memset(acLocalNorm, 0, sizeof(acLocalNorm));
  bf_str_copy(acLocalNorm, sizeof(acLocalNorm), pcLocalPath);
  bf__bf_norm_slashes_inplace(acLocalNorm);

  memset(&stRec, 0, sizeof(stRec));
  stRec.pcSha256Hex = acShaHex;
  stRec.pcOriginDeviceID =
      ((NULL != pcOriginDevOpt) && ('\0' != pcOriginDevOpt[0])) ? pcOriginDevOpt : "local";
  stRec.i64SizeBytes = i64Size;
  stRec.pcMimeType =
      ((NULL != pcMimeOpt) && ('\0' != pcMimeOpt[0])) ? pcMimeOpt : "application/octet-stream";
  stRec.pcLocalCachedPath = ('\0' != acCasPath[0]) ? acCasPath : acLocalNorm;
  stRec.i64LastAccessMs = bf_now_utc_ms();
  return blob_index_upsert(pstDb, &stRec);
}

void blob_peer_on_frame(dm_in const char *pcPeerID, dm_in uint16 u16SubOp,
                        dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                        dm_in bf_blob_send_frame_fn pfSend, dm_io void *pvSendUser)
{
  uint32 u32Owner = bf__bf_owner_for_peer(pcPeerID);
  char *pcAck = NULL;

  if (BF_BLOB_FRAME_ATTACH_REQ == u16SubOp)
  {
    bf__bf_handle_attach_req(pcPeerID, pu8Data, u32Len, pfSend, pvSendUser);
  }
  else if (BF_BLOB_FRAME_UPLOAD_INIT == u16SubOp)
  {
    bf_blob_upload_init_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.u32OwnerID = u32Owner;
    stReq.u32OwnerGen = 1u;
    stReq.pcRemoteDevID = pcPeerID;
    stReq.pcInitJson = (const char *)pu8Data;
    stReq.uJsonLen = (size_t)u32Len;
    if (DM_OK == blob_upload_init(&stReq, &pcAck))
    {
      bf__bf_touch_sess(u32Owner, pcPeerID, DM_FALSE);
    }
    if (NULL != pcAck)
    {
      dm_json_free(pcAck);
    }
  }
  else if ((BF_BLOB_FRAME_UPLOAD_CHUNK == u16SubOp) && (u32Len > 8u))
  {
    uint64 u64Off = ((uint64)pu8Data[0] << 56u) | ((uint64)pu8Data[1] << 48u) |
                    ((uint64)pu8Data[2] << 40u) | ((uint64)pu8Data[3] << 32u) |
                    ((uint64)pu8Data[4] << 24u) | ((uint64)pu8Data[5] << 16u) |
                    ((uint64)pu8Data[6] << 8u) | (uint64)pu8Data[7];
    if (DM_OK == blob_upload_chunk(u32Owner, u64Off, pu8Data + 8u, u32Len - 8u))
    {
      bf__bf_touch_sess(u32Owner, pcPeerID, DM_FALSE);
    }
  }
  else if (BF_BLOB_FRAME_UPLOAD_COMMIT == u16SubOp)
  {
    bf__bf_handle_commit(pcPeerID, u32Owner, pu8Data, u32Len, pfSend, pvSendUser);
  }
}

void blob_peer_sweep_idle(void)
{
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_BLOB__PEER_SESS_MAX; u32I++)
  {
    if ((DM_TRUE == g_astBlobPeerSess[u32I].bUsed) &&
        ((i64Now - g_astBlobPeerSess[u32I].i64LastActiveMs) > BF_BLOB__PEER_IDLE_MS))
    {
      blob_upload_cleanup(g_astBlobPeerSess[u32I].u32OwnerID, DM_TRUE);
      memset(&g_astBlobPeerSess[u32I], 0, sizeof(g_astBlobPeerSess[u32I]));
    }
  }
}

void blob_peer_reset_all(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_BLOB__PEER_SESS_MAX; u32I++)
  {
    if (DM_TRUE == g_astBlobPeerSess[u32I].bUsed)
    {
      if (DM_TRUE == g_stBlob.bInit)
      {
        blob_upload_cleanup(g_astBlobPeerSess[u32I].u32OwnerID, DM_TRUE);
      }
      memset(&g_astBlobPeerSess[u32I], 0, sizeof(g_astBlobPeerSess[u32I]));
    }
  }
}
