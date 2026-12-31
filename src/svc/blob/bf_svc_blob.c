/**
 ******************************************************************************
 * @file    bf_svc_blob.c
 * @brief   M7 附件与大文件存储服务实现（SHA-256 CAS、50MB/256KB 硬限、
 *          32 并发乱序区间合并分块上传、读时二次完整性校验、计费网 512KB/s
 *          令牌桶限速与独占 blob_index 持久化）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.blob"

#include "bf_svc_blob_priv.h"

#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

typedef int (*bf_svc_blob_dl_chunk_cb)(dm_in uint64 u64Offset, dm_in const uint8 *pu8Data,
                                       dm_in uint32 u32Len, dm_io void *pvUser);

bf__blob_mgr_st g_stBlob;

/* 扩展迁移与下载流式接口声明（不改动冻结公开头 bf_svc_blob.h） */
int bf_svc_blob_migrate_db(dm_in dm_db_st *pstDb);
void bf_svc_blob_set_metered_cap(dm_in uint64 u64CapBytes);
bool_t bf__blob_get_data_dir(dm_out char *pcOut, dm_in size_t uCap);
void blob_peer_reset_all(void);
int bf_svc_blob_download_stream(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                dm_in bool_t bMeteredNet, dm_in bf_svc_blob_dl_chunk_cb pfChunk,
                                dm_io void *pvUser, dm_out char **ppcAckJson);

static char *bf__blob_make_err_ack(dm_in int iCode, dm_in const char *pcMsg)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstRoot = NULL;
  char *pcOut = NULL;

  if (NULL == pstDoc)
  {
    return NULL;
  }
  pstRoot = dm_json_mut_obj(pstDoc);
  if (NULL == pstRoot)
  {
    dm_json_mut_free(pstDoc);
    return NULL;
  }
  dm_json_mut_set_root(pstDoc, pstRoot);
  (void)dm_json_mut_obj_add_bool(pstDoc, pstRoot, "ok", DM_FALSE);
  (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "code", (int64)iCode);
  (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "msg", (NULL != pcMsg) ? pcMsg : "error");
  pcOut = dm_json_write(pstDoc, NULL);
  dm_json_mut_free(pstDoc);
  return pcOut;
}

static void bf__blob_set_err_ack(dm_out char **ppcAckJson, dm_in int iCode, dm_in const char *pcMsg)
{
  if (NULL != ppcAckJson)
  {
    *ppcAckJson = bf__blob_make_err_ack(iCode, pcMsg);
  }
}

static int bf__blob_merge_range(dm_io bf__blob_upload_sess_st *pstSess, dm_in uint64 u64Start,
                                dm_in uint64 u64End)
{
  bf__blob_range_st astTmp[BF_BLOB__RANGE_MAX];
  uint32 u32Out = 0u;
  uint32 u32I = 0u;
  bool_t bInserted = DM_FALSE;

  if (u64Start >= u64End)
  {
    return DM_INVALID;
  }
  for (u32I = 0u; u32I < pstSess->u32RangeCnt; u32I++)
  {
    bf__blob_range_st stCur = pstSess->astRanges[u32I];
    if (stCur.u64End < u64Start)
    {
      if (u32Out >= BF_BLOB__RANGE_MAX)
      {
        return DM_OVERFLOW;
      }
      astTmp[u32Out++] = stCur;
    }
    else if (u64End < stCur.u64Start)
    {
      if (DM_FALSE == bInserted)
      {
        if (u32Out >= BF_BLOB__RANGE_MAX)
        {
          return DM_OVERFLOW;
        }
        astTmp[u32Out].u64Start = u64Start;
        astTmp[u32Out].u64End = u64End;
        u32Out++;
        bInserted = DM_TRUE;
      }
      if (u32Out >= BF_BLOB__RANGE_MAX)
      {
        return DM_OVERFLOW;
      }
      astTmp[u32Out++] = stCur;
    }
    else
    {
      if (stCur.u64Start < u64Start)
      {
        u64Start = stCur.u64Start;
      }
      if (stCur.u64End > u64End)
      {
        u64End = stCur.u64End;
      }
    }
  }
  if (DM_FALSE == bInserted)
  {
    if (u32Out >= BF_BLOB__RANGE_MAX)
    {
      return DM_OVERFLOW;
    }
    astTmp[u32Out].u64Start = u64Start;
    astTmp[u32Out].u64End = u64End;
    u32Out++;
  }
  memcpy(pstSess->astRanges, astTmp, (size_t)u32Out * sizeof(bf__blob_range_st));
  pstSess->u32RangeCnt = u32Out;
  return DM_OK;
}

static void bf__blob_sess_close_locked(dm_io bf__blob_upload_sess_st *pstSess,
                                       dm_in bool_t bUnlinkTmp)
{
  if (DM_TRUE == pstSess->bFdOpen)
  {
    dm_fs_st stCloseReq;
    memset(&stCloseReq, 0, sizeof(stCloseReq));
    (void)dm_fs_close(NULL, &stCloseReq, pstSess->iFd, NULL);
    dm_fs_req_cleanup(&stCloseReq);
    pstSess->bFdOpen = DM_FALSE;
    pstSess->iFd = -1;
  }
  if ((DM_TRUE == bUnlinkTmp) && ('\0' != pstSess->acTmpPath[0]))
  {
    bf__blob_unlink_quiet(pstSess->acTmpPath);
  }
  memset(pstSess, 0, sizeof(*pstSess));
}

int bf_svc_blob_migrate_db(dm_in dm_db_st *pstDb)
{
  static const char *const s_apcBlobSqls[] = {
      "CREATE TABLE IF NOT EXISTS blob_index ("
      "  attach_id         INTEGER PRIMARY KEY AUTOINCREMENT,"
      "  sha256            TEXT    NOT NULL UNIQUE,"
      "  origin_device_id  TEXT    NOT NULL DEFAULT 'local',"
      "  size_bytes        INTEGER NOT NULL,"
      "  mime_type         TEXT    NOT NULL DEFAULT 'application/octet-stream',"
      "  thumb_rel_path    TEXT    NOT NULL DEFAULT '',"
      "  local_cached_path TEXT    NOT NULL DEFAULT '',"
      "  last_access_ms    INTEGER NOT NULL"
      ");"
      "CREATE INDEX IF NOT EXISTS idx_blob_index_lru ON blob_index (last_access_ms ASC);"};

  if (NULL == pstDb)
  {
    return DM_INVALID;
  }
  return dm_db_migrate(pstDb, "svc_blob", s_apcBlobSqls, (uint32)ARRAY_SIZE(s_apcBlobSqls));
}

int bf_svc_blob_init(dm_in const bf_svc_blob_opt_st *pstOpt)
{
  dm_db_st *pstInitDb = NULL;
  int iRc = DM_OK;

  if ((NULL == pstOpt) || (NULL == pstOpt->pcDataDir) || ('\0' == pstOpt->pcDataDir[0]))
  {
    return DM_INVALID;
  }
  if (strlen(pstOpt->pcDataDir) >= BF_BLOB__DATA_DIR_CAP)
  {
    return DM_OVERFLOW;
  }
  if (DM_TRUE == g_stBlob.bInit)
  {
    return DM_EXISTS;
  }

  memset(&g_stBlob, 0, sizeof(g_stBlob));
  if (DM_OK != dm_mutex_init(&g_stBlob.stLock))
  {
    return DM_IO;
  }
  bf_str_copy(g_stBlob.acDataDir, sizeof(g_stBlob.acDataDir), pstOpt->pcDataDir);
  g_stBlob.u32MeteredRateBps =
      (pstOpt->u32MeteredRateBps > 0u) ? pstOpt->u32MeteredRateBps : BF_BLOB_METERED_BPS;
  g_stBlob.u64MeteredCapBytes = BF_BLOB__DEFAULT_METERED_CAP;

  iRc = dm_fs_mkdir_p(g_stBlob.acDataDir, 0700);
  if (DM_OK != iRc)
  {
    dm_mutex_destroy(&g_stBlob.stLock);
    memset(&g_stBlob, 0, sizeof(g_stBlob));
    return iRc;
  }
  g_stBlob.bInit = DM_TRUE;

  pstInitDb = dm_db_init_handle();
  if (NULL != pstInitDb)
  {
    iRc = bf_svc_blob_migrate_db(pstInitDb);
    if (DM_OK != iRc)
    {
      bf_svc_blob_fini();
      return iRc;
    }
  }
  return DM_OK;
}

void bf_svc_blob_fini(void)
{
  uint32 u32I = 0u;

  blob_peer_reset_all();
  if (DM_FALSE == g_stBlob.bInit)
  {
    return;
  }
  dm_mutex_lock(&g_stBlob.stLock);
  for (u32I = 0u; u32I < BF_BLOB_SESS_MAX; u32I++)
  {
    if (DM_TRUE == g_stBlob.astSess[u32I].bUsed)
    {
      bf__blob_sess_close_locked(&g_stBlob.astSess[u32I], DM_TRUE);
    }
  }
  dm_mutex_unlock(&g_stBlob.stLock);
  dm_mutex_destroy(&g_stBlob.stLock);
  memset(&g_stBlob, 0, sizeof(g_stBlob));
}

void bf_svc_blob_set_metered_cap(dm_in uint64 u64CapBytes)
{
  if (DM_FALSE == g_stBlob.bInit)
  {
    return;
  }
  dm_mutex_lock(&g_stBlob.stLock);
  g_stBlob.u64MeteredCapBytes =
      (u64CapBytes > 0u) ? u64CapBytes : (uint64)BF_BLOB__DEFAULT_METERED_CAP;
  dm_mutex_unlock(&g_stBlob.stLock);
}

static bf__blob_upload_sess_st *bf__blob_acquire_upload_slot_locked(dm_in uint32 u32OwnerID)
{
  uint32 u32I = 0u;
  bf__blob_upload_sess_st *pstSlot = NULL;

  for (u32I = 0u; u32I < BF_BLOB_SESS_MAX; u32I++)
  {
    if (DM_TRUE == g_stBlob.astSess[u32I].bUsed)
    {
      if (g_stBlob.astSess[u32I].u32OwnerID == u32OwnerID)
      {
        bf__blob_sess_close_locked(&g_stBlob.astSess[u32I], DM_TRUE);
        return &g_stBlob.astSess[u32I];
      }
    }
    else if (NULL == pstSlot)
    {
      pstSlot = &g_stBlob.astSess[u32I];
    }
  }
  return pstSlot;
}

static void bf__blob_write_init_ack(dm_out char **ppcAckJson, dm_in const char *pcUploadID)
{
  dm_json_mut_doc_t *pstAck = NULL;
  dm_json_mut_val_t *pstAckRoot = NULL;

  if (NULL == ppcAckJson)
  {
    return;
  }
  pstAck = dm_json_mut_new(DM_FALSE);
  if (NULL == pstAck)
  {
    return;
  }
  pstAckRoot = dm_json_mut_obj(pstAck);
  if (NULL != pstAckRoot)
  {
    dm_json_mut_set_root(pstAck, pstAckRoot);
    (void)dm_json_mut_obj_add_bool(pstAck, pstAckRoot, "ok", DM_TRUE);
    (void)dm_json_mut_obj_add_str(pstAck, pstAckRoot, "upload_id", pcUploadID);
    (void)dm_json_mut_obj_add_u64(pstAck, pstAckRoot, "chunk_size", (uint64)BF_BLOB_CHUNK_MAX);
    (void)dm_json_mut_obj_add_u64(pstAck, pstAckRoot, "window", (uint64)BF_BLOB_WINDOW_MAX);
    *ppcAckJson = dm_json_write(pstAck, NULL);
  }
  dm_json_mut_free(pstAck);
}

int blob_upload_init(dm_in const bf_blob_upload_init_req_st *pstReq, dm_out char **ppcAckJson)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcUploadID = NULL;
  const char *pcFileName = NULL;
  const char *pcMime = NULL;
  int64 i64ProjID = 0;
  int64 i64Size = 0;
  int iJsonErr = DM_OK;
  bf__blob_upload_sess_st *pstSlot = NULL;
  char acAttachDir[BF_BLOB__PATH_CAP];
  char acTmpPath[BF_BLOB__PATH_CAP];
  dm_fs_st stOpenReq;
  int iOpenRc = 0;
  int iNeed = 0;

  if (NULL != ppcAckJson)
  {
    *ppcAckJson = NULL;
  }
  if ((DM_FALSE == g_stBlob.bInit) || (NULL == pstReq) || (NULL == pstReq->pcInitJson) ||
      (0u == pstReq->uJsonLen))
  {
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "invalid init request");
    return DM_INVALID;
  }

  pstDoc = dm_json_read(pstReq->pcInitJson, pstReq->uJsonLen, 8192u, &iJsonErr);
  if (NULL == pstDoc)
  {
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "invalid init json");
    return DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcUploadID = dm_json_str(pstRoot, "/upload_id", "");
  pcFileName = dm_json_str(pstRoot, "/filename", "");
  pcMime = dm_json_str(pstRoot, "/mime_type", "application/octet-stream");
  i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  i64Size = dm_json_int(pstRoot, "/size_bytes", -1);

  if ((DM_FALSE == bf__blob_filename_valid(pcFileName)) || (i64Size <= 0))
  {
    dm_json_doc_free(pstDoc);
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "invalid filename or zero size");
    return DM_INVALID;
  }
  if ((uint64)i64Size > (uint64)BF_BLOB_FILE_MAX)
  {
    dm_json_doc_free(pstDoc);
    bf__blob_set_err_ack(ppcAckJson, DM_OVERFLOW, "file exceeds 50MB limit");
    return DM_OVERFLOW;
  }
  if (DM_TRUE == pstReq->bMeteredNet)
  {
    uint64 u64Cap = 0u;
    dm_mutex_lock(&g_stBlob.stLock);
    u64Cap = g_stBlob.u64MeteredCapBytes;
    dm_mutex_unlock(&g_stBlob.stLock);
    if ((uint64)i64Size > u64Cap)
    {
      dm_json_doc_free(pstDoc);
      bf__blob_set_err_ack(ppcAckJson, BF_BLOB__E_METERED_CAP, "metered network size cap");
      return BF_BLOB__E_METERED_CAP;
    }
  }

  iNeed = snprintf(acAttachDir, sizeof(acAttachDir), "%s/files/attachments/proj_%lld",
                   g_stBlob.acDataDir, (long long)((i64ProjID > 0) ? i64ProjID : 0));
  if ((iNeed < 0) || ((size_t)iNeed >= sizeof(acAttachDir)))
  {
    dm_json_doc_free(pstDoc);
    return DM_OVERFLOW;
  }
  iNeed = snprintf(acTmpPath, sizeof(acTmpPath), "%s/.upl_%u_%u.tmp", acAttachDir,
                   (unsigned)pstReq->u32OwnerID, (unsigned)pstReq->u32OwnerGen);
  if ((iNeed < 0) || ((size_t)iNeed >= sizeof(acTmpPath)))
  {
    dm_json_doc_free(pstDoc);
    return DM_OVERFLOW;
  }

  dm_mutex_lock(&g_stBlob.stLock);
  pstSlot = bf__blob_acquire_upload_slot_locked(pstReq->u32OwnerID);
  if (NULL == pstSlot)
  {
    dm_mutex_unlock(&g_stBlob.stLock);
    dm_json_doc_free(pstDoc);
    if (NULL != ppcAckJson)
    {
      *ppcAckJson = bf__blob_make_err_ack(DM_BUSY, "upload session table full");
    }
    return DM_BUSY;
  }

  if (DM_OK != dm_fs_mkdir_p(acAttachDir, 0700))
  {
    dm_mutex_unlock(&g_stBlob.stLock);
    dm_json_doc_free(pstDoc);
    return DM_IO;
  }

  memset(&stOpenReq, 0, sizeof(stOpenReq));
  iOpenRc = dm_fs_open(NULL, &stOpenReq, acTmpPath, UV_FS_O_CREAT | UV_FS_O_RDWR | UV_FS_O_TRUNC,
                       0600, NULL);
  dm_fs_req_cleanup(&stOpenReq);
  if (iOpenRc < 0)
  {
    dm_mutex_unlock(&g_stBlob.stLock);
    dm_json_doc_free(pstDoc);
    return DM_IO;
  }

  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32OwnerID = pstReq->u32OwnerID;
  pstSlot->u32OwnerGen = pstReq->u32OwnerGen;
  pstSlot->i64ProjID = (i64ProjID > 0) ? i64ProjID : 0;
  pstSlot->u64ExpectedSize = (uint64)i64Size;
  pstSlot->bMeteredNet = pstReq->bMeteredNet;
  pstSlot->iFd = (dm_file)iOpenRc;
  pstSlot->bFdOpen = DM_TRUE;
  bf_str_copy(pstSlot->acUploadID, sizeof(pstSlot->acUploadID), pcUploadID);
  bf_str_copy(pstSlot->acFileName, sizeof(pstSlot->acFileName), pcFileName);
  bf_str_copy(pstSlot->acMimeType, sizeof(pstSlot->acMimeType), pcMime);
  bf_str_copy(pstSlot->acRemoteDevID, sizeof(pstSlot->acRemoteDevID),
              (NULL != pstReq->pcRemoteDevID) ? pstReq->pcRemoteDevID : "local");
  bf_str_copy(pstSlot->acTmpPath, sizeof(pstSlot->acTmpPath), acTmpPath);
  bf_str_copy(pstSlot->acAttachDir, sizeof(pstSlot->acAttachDir), acAttachDir);
  dm_mutex_unlock(&g_stBlob.stLock);

  bf__blob_write_init_ack(ppcAckJson, pcUploadID);
  dm_json_doc_free(pstDoc);
  return DM_OK;
}

int blob_upload_chunk(dm_in uint32 u32OwnerID, dm_in uint64 u64Offset, dm_in const uint8 *pu8Data,
                      dm_in uint32 u32Len)
{
  uint32 u32I = 0u;
  bf__blob_upload_sess_st *pstSess = NULL;
  dm_fs_st stWriteReq;
  dm_buf_st stBuf;
  int iWrRc = 0;
  int iRc = DM_OK;

  if ((DM_FALSE == g_stBlob.bInit) || (NULL == pu8Data) || (0u == u32Len))
  {
    return DM_INVALID;
  }
  if (u32Len > BF_BLOB_CHUNK_MAX)
  {
    return DM_OVERFLOW;
  }

  dm_mutex_lock(&g_stBlob.stLock);
  for (u32I = 0u; u32I < BF_BLOB_SESS_MAX; u32I++)
  {
    if ((DM_TRUE == g_stBlob.astSess[u32I].bUsed) &&
        (g_stBlob.astSess[u32I].u32OwnerID == u32OwnerID))
    {
      pstSess = &g_stBlob.astSess[u32I];
      break;
    }
  }
  if ((NULL == pstSess) || (DM_FALSE == pstSess->bFdOpen))
  {
    dm_mutex_unlock(&g_stBlob.stLock);
    return DM_NOT_FOUND;
  }
  if ((u64Offset > pstSess->u64ExpectedSize) ||
      ((uint64)u32Len > (pstSess->u64ExpectedSize - u64Offset)))
  {
    bf__blob_sess_close_locked(pstSess, DM_TRUE);
    dm_mutex_unlock(&g_stBlob.stLock);
    return DM_OVERFLOW;
  }

  stBuf = dm_buf_init((char *)pu8Data, u32Len);
  memset(&stWriteReq, 0, sizeof(stWriteReq));
  iWrRc = dm_fs_write(NULL, &stWriteReq, pstSess->iFd, &stBuf, 1u, (int64)u64Offset, NULL);
  dm_fs_req_cleanup(&stWriteReq);
  if (iWrRc != (int)u32Len)
  {
    bf__blob_sess_close_locked(pstSess, DM_TRUE);
    dm_mutex_unlock(&g_stBlob.stLock);
    return DM_IO;
  }

  iRc = bf__blob_merge_range(pstSess, u64Offset, u64Offset + (uint64)u32Len);
  if (DM_OK != iRc)
  {
    bf__blob_sess_close_locked(pstSess, DM_TRUE);
  }
  dm_mutex_unlock(&g_stBlob.stLock);
  return iRc;
}

static int
bf__blob_verify_and_materialize(dm_in const char *pcTmpPath, dm_in const char *pcExpectedSha,
                                dm_in const char *pcAttachDir, dm_in const char *pcAttachPath,
                                dm_out bf_blob_cas_put_res_st *pstPutRes, dm_out char **ppcAckJson)
{
  uint8 au8Digest[DM_SHA256_DIGEST_SIZE];
  char acActualHex[DM_SHA256_HEX_SIZE];
  dm_fs_st stReq;
  int iRc = dm_sha256_file(pcTmpPath, au8Digest);

  if (DM_OK == iRc)
  {
    iRc = dm_sha256_to_hex(au8Digest, acActualHex, sizeof(acActualHex));
  }
  if ((DM_OK != iRc) || (DM_TRUE != dm_crypto_const_eq(acActualHex, pcExpectedSha, 64u)))
  {
    bf__blob_unlink_quiet(pcTmpPath);
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "sha256 mismatch");
    return DM_INVALID;
  }

  iRc = blob_cas_commit_file(pcTmpPath, pcExpectedSha, pstPutRes);
  if (DM_OK != iRc)
  {
    bf__blob_unlink_quiet(pcTmpPath);
    bf__blob_set_err_ack(ppcAckJson, iRc, "cas commit failed");
    return iRc;
  }

  /* 物化附件到项目目录：优先硬链接指向 CAS，跨卷回退原子拷贝并严检返回值 */
  bf__blob_unlink_quiet(pcAttachPath);
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_link(NULL, &stReq, pstPutRes->acCasPath, pcAttachPath, NULL);
  dm_fs_req_cleanup(&stReq);
  if (0 != iRc)
  {
    iRc = bf__blob_copy_atomic(pstPutRes->acCasPath, pcAttachDir, pcAttachPath, "mat");
    if (DM_OK != iRc)
    {
      bf__blob_unlink_quiet(pcAttachPath);
      bf__blob_set_err_ack(ppcAckJson, iRc, "materialize attachment failed");
      return iRc;
    }
  }
  return DM_OK;
}

static void bf__blob_write_commit_ack(dm_out char **ppcAckJson, dm_in const char *pcShaHex,
                                      dm_in bool_t bDedupHit, dm_in uint64 u64Size,
                                      dm_in const char *pcRelPath)
{
  dm_json_mut_doc_t *pstAck = NULL;
  dm_json_mut_val_t *pstAckRoot = NULL;

  if (NULL == ppcAckJson)
  {
    return;
  }
  pstAck = dm_json_mut_new(DM_FALSE);
  if (NULL == pstAck)
  {
    return;
  }
  pstAckRoot = dm_json_mut_obj(pstAck);
  if (NULL != pstAckRoot)
  {
    dm_json_mut_set_root(pstAck, pstAckRoot);
    (void)dm_json_mut_obj_add_bool(pstAck, pstAckRoot, "ok", DM_TRUE);
    (void)dm_json_mut_obj_add_str(pstAck, pstAckRoot, "sha256", pcShaHex);
    (void)dm_json_mut_obj_add_bool(pstAck, pstAckRoot, "cas_dedup", bDedupHit);
    (void)dm_json_mut_obj_add_u64(pstAck, pstAckRoot, "size_bytes", u64Size);
    (void)dm_json_mut_obj_add_str(pstAck, pstAckRoot, "rel_path", pcRelPath);
    *ppcAckJson = dm_json_write(pstAck, NULL);
  }
  dm_json_mut_free(pstAck);
}

int blob_upload_commit(dm_in uint32 u32OwnerID, dm_in const char *pcCommitJson, dm_in size_t uLen,
                       dm_out char **ppcAckJson)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcShaHex = NULL;
  const char *pcUploadID = NULL;
  char acExpectedSha[DM_SHA256_HEX_SIZE];
  char acCommitUploadID[BF_BLOB__UPLOAD_ID_CAP];
  uint32 u32I = 0u;
  bf__blob_upload_sess_st *pstSess = NULL;
  char acTmpPath[BF_BLOB__PATH_CAP];
  char acAttachDir[BF_BLOB__PATH_CAP];
  char acAttachPath[BF_BLOB__PATH_CAP];
  char acRelPath[256];
  uint64 u64Size = 0u;
  int64 i64ProjID = 0;
  dm_fs_st stReq;
  bf_blob_cas_put_res_st stPutRes;
  int iRc = DM_OK;
  int iNeed = 0;

  if (NULL != ppcAckJson)
  {
    *ppcAckJson = NULL;
  }
  if ((DM_FALSE == g_stBlob.bInit) || (NULL == pcCommitJson) || (0u == uLen))
  {
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "invalid commit request");
    return DM_INVALID;
  }

  pstDoc = dm_json_read(pcCommitJson, uLen, 4096u, &iRc);
  if (NULL == pstDoc)
  {
    blob_upload_cleanup(u32OwnerID, DM_TRUE);
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "invalid commit json");
    return DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcUploadID = dm_json_str(pstRoot, "/upload_id", "");
  pcShaHex = dm_json_str(pstRoot, "/sha256", "");
  if (DM_FALSE == bf__blob_sha256_valid(pcShaHex))
  {
    dm_json_doc_free(pstDoc);
    blob_upload_cleanup(u32OwnerID, DM_TRUE);
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "invalid sha256 format");
    return DM_INVALID;
  }
  bf_str_copy(acCommitUploadID, sizeof(acCommitUploadID), pcUploadID);
  bf_str_copy(acExpectedSha, sizeof(acExpectedSha), pcShaHex);
  dm_json_doc_free(pstDoc);

  dm_mutex_lock(&g_stBlob.stLock);
  for (u32I = 0u; u32I < BF_BLOB_SESS_MAX; u32I++)
  {
    if ((DM_TRUE == g_stBlob.astSess[u32I].bUsed) &&
        (g_stBlob.astSess[u32I].u32OwnerID == u32OwnerID))
    {
      pstSess = &g_stBlob.astSess[u32I];
      break;
    }
  }
  if ((NULL == pstSess) || (DM_FALSE == pstSess->bFdOpen))
  {
    dm_mutex_unlock(&g_stBlob.stLock);
    bf__blob_set_err_ack(ppcAckJson, DM_NOT_FOUND, "upload session not found");
    return DM_NOT_FOUND;
  }

  /* 严格核验 commit.upload_id 与当前会话一致 */
  if (0 != strcmp(acCommitUploadID, pstSess->acUploadID))
  {
    bf__blob_sess_close_locked(pstSess, DM_TRUE);
    dm_mutex_unlock(&g_stBlob.stLock);
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "upload_id mismatch");
    return DM_INVALID;
  }

  /* 核验已收区间恰好合并为完整单段 [0, expected_size] */
  if ((1u != pstSess->u32RangeCnt) || (0u != pstSess->astRanges[0].u64Start) ||
      (pstSess->u64ExpectedSize != pstSess->astRanges[0].u64End))
  {
    bf__blob_sess_close_locked(pstSess, DM_TRUE);
    dm_mutex_unlock(&g_stBlob.stLock);
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "incomplete upload ranges");
    return DM_INVALID;
  }

  memset(&stReq, 0, sizeof(stReq));
  (void)dm_fs_fsync(NULL, &stReq, pstSess->iFd, NULL);
  dm_fs_req_cleanup(&stReq);

  bf_str_copy(acTmpPath, sizeof(acTmpPath), pstSess->acTmpPath);
  bf_str_copy(acAttachDir, sizeof(acAttachDir), pstSess->acAttachDir);
  u64Size = pstSess->u64ExpectedSize;
  i64ProjID = pstSess->i64ProjID;
  iNeed = snprintf(acAttachPath, sizeof(acAttachPath), "%s/%s", pstSess->acAttachDir,
                   pstSess->acFileName);
  if ((iNeed < 0) || ((size_t)iNeed >= sizeof(acAttachPath)))
  {
    bf__blob_sess_close_locked(pstSess, DM_TRUE);
    dm_mutex_unlock(&g_stBlob.stLock);
    return DM_OVERFLOW;
  }
  iNeed = snprintf(acRelPath, sizeof(acRelPath), "files/attachments/proj_%lld/%s",
                   (long long)i64ProjID, pstSess->acFileName);
  if ((iNeed < 0) || ((size_t)iNeed >= sizeof(acRelPath)))
  {
    bf__blob_sess_close_locked(pstSess, DM_TRUE);
    dm_mutex_unlock(&g_stBlob.stLock);
    return DM_OVERFLOW;
  }

  /* 关闭 fd 但暂不删除 .tmp，先在锁外流式计算 SHA-256 并提交 CAS */
  bf__blob_sess_close_locked(pstSess, DM_FALSE);
  dm_mutex_unlock(&g_stBlob.stLock);

  iRc = bf__blob_verify_and_materialize(acTmpPath, acExpectedSha, acAttachDir, acAttachPath,
                                        &stPutRes, ppcAckJson);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  bf__blob_write_commit_ack(ppcAckJson, acExpectedSha, stPutRes.bDedupHit, u64Size, acRelPath);
  return DM_OK;
}

void blob_upload_cleanup(dm_in uint32 u32OwnerID, dm_in bool_t bUnlinkTmp)
{
  uint32 u32I = 0u;

  if (DM_FALSE == g_stBlob.bInit)
  {
    return;
  }
  dm_mutex_lock(&g_stBlob.stLock);
  for (u32I = 0u; u32I < BF_BLOB_SESS_MAX; u32I++)
  {
    if ((DM_TRUE == g_stBlob.astSess[u32I].bUsed) &&
        (g_stBlob.astSess[u32I].u32OwnerID == u32OwnerID))
    {
      bf__blob_sess_close_locked(&g_stBlob.astSess[u32I], bUnlinkTmp);
      break;
    }
  }
  dm_mutex_unlock(&g_stBlob.stLock);
}

static int bf__blob_index_upsert_db(dm_in dm_db_st *pstDb, dm_in const bf_blob_index_rec_st *pstRec)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstRec) ||
      (DM_FALSE == bf__blob_sha256_valid(pstRec->pcSha256Hex)) || (pstRec->i64SizeBytes <= 0))
  {
    return DM_INVALID;
  }

  iRc = dm_db_prep(pstDb,
                   "INSERT INTO blob_index("
                   "  sha256, origin_device_id, size_bytes, mime_type,"
                   "  thumb_rel_path, local_cached_path, last_access_ms"
                   ") VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7) "
                   "ON CONFLICT(sha256) DO UPDATE SET "
                   "  last_access_ms = excluded.last_access_ms,"
                   "  local_cached_path = CASE WHEN excluded.local_cached_path != '' "
                   "    THEN excluded.local_cached_path ELSE blob_index.local_cached_path END,"
                   "  thumb_rel_path = CASE WHEN excluded.thumb_rel_path != '' "
                   "    THEN excluded.thumb_rel_path ELSE blob_index.thumb_rel_path END;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = dm_db_bind_text(pstStmt, 1, pstRec->pcSha256Hex, -1);
  if (DM_OK == iRc)
  {
    iRc = dm_db_bind_text(
        pstStmt, 2, (NULL != pstRec->pcOriginDeviceID) ? pstRec->pcOriginDeviceID : "local", -1);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_bind_int64(pstStmt, 3, pstRec->i64SizeBytes);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_bind_text(
        pstStmt, 4, (NULL != pstRec->pcMimeType) ? pstRec->pcMimeType : "application/octet-stream",
        -1);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_bind_text(pstStmt, 5,
                          (NULL != pstRec->pcThumbRelPath) ? pstRec->pcThumbRelPath : "", -1);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_bind_text(pstStmt, 6,
                          (NULL != pstRec->pcLocalCachedPath) ? pstRec->pcLocalCachedPath : "", -1);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_bind_int64(pstStmt, 7, pstRec->i64LastAccessMs);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_step(pstStmt);
  }
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? DM_OK : iRc;
}

int blob_index_upsert(dm_in dm_db_st *pstDb, dm_in const bf_blob_index_rec_st *pstRec)
{
  return bf__blob_index_upsert_db(pstDb, pstRec);
}

bool_t bf__blob_get_data_dir(dm_out char *pcOut, dm_in size_t uCap)
{
  if ((NULL == pcOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  if ((DM_FALSE == g_stBlob.bInit) || ('\0' == g_stBlob.acDataDir[0]))
  {
    return DM_FALSE;
  }
  bf_str_copy(pcOut, uCap, g_stBlob.acDataDir);
  return DM_TRUE;
}

static void bf__blob_set_dl_ok_ack(dm_out char **ppcAckJson, dm_in const char *pcShaHex,
                                   dm_in uint64 u64FileSize)
{
  dm_json_mut_doc_t *pstAck = NULL;
  dm_json_mut_val_t *pstAckRoot = NULL;

  if (NULL == ppcAckJson)
  {
    return;
  }
  pstAck = dm_json_mut_new(DM_FALSE);
  if (NULL == pstAck)
  {
    return;
  }
  pstAckRoot = dm_json_mut_obj(pstAck);
  if (NULL != pstAckRoot)
  {
    dm_json_mut_set_root(pstAck, pstAckRoot);
    (void)dm_json_mut_obj_add_bool(pstAck, pstAckRoot, "ok", DM_TRUE);
    (void)dm_json_mut_obj_add_bool(pstAck, pstAckRoot, "eof", DM_TRUE);
    (void)dm_json_mut_obj_add_str(pstAck, pstAckRoot, "sha256", pcShaHex);
    (void)dm_json_mut_obj_add_u64(pstAck, pstAckRoot, "size_bytes", u64FileSize);
    *ppcAckJson = dm_json_write(pstAck, NULL);
  }
  dm_json_mut_free(pstAck);
}

static int bf__blob_open_and_stream_chunks(dm_in const char *pcCasPath, dm_in uint64 u64Offset,
                                           dm_in uint64 u64FileSize, dm_in bool_t bMeteredNet,
                                           dm_in uint32 u32RateBps,
                                           dm_in bf_svc_blob_dl_chunk_cb pfChunk,
                                           dm_io void *pvUser)
{
  dm_fs_st stReq;
  uint8 *pu8ChunkBuf = NULL;
  int iFd = -1;
  uint64 u64Cur = u64Offset;
  uint64 u64StartNs = 0u;
  uint64 u64SentBytes = 0u;
  int iRc = DM_OK;

  memset(&stReq, 0, sizeof(stReq));
  iFd = dm_fs_open(NULL, &stReq, pcCasPath, UV_FS_O_RDONLY, 0, NULL);
  dm_fs_req_cleanup(&stReq);
  if (iFd < 0)
  {
    return DM_IO;
  }

  pu8ChunkBuf = (uint8 *)dm_malloc_tag(BF_BLOB_CHUNK_MAX, DM_MEM_TAG_SCENARIO);
  if (NULL == pu8ChunkBuf)
  {
    memset(&stReq, 0, sizeof(stReq));
    (void)dm_fs_close(NULL, &stReq, (dm_file)iFd, NULL);
    dm_fs_req_cleanup(&stReq);
    return DM_ALLOC;
  }

  u64StartNs = dm_hrtime();
  while (u64Cur < u64FileSize)
  {
    uint64 u64Remain = u64FileSize - u64Cur;
    uint32 u32Want =
        (u64Remain > (uint64)BF_BLOB_CHUNK_MAX) ? BF_BLOB_CHUNK_MAX : (uint32)u64Remain;
    dm_buf_st stBuf = dm_buf_init((char *)pu8ChunkBuf, u32Want);
    int iRd = 0;

    memset(&stReq, 0, sizeof(stReq));
    iRd = dm_fs_read(NULL, &stReq, (dm_file)iFd, &stBuf, 1u, (int64)u64Cur, NULL);
    dm_fs_req_cleanup(&stReq);
    if (iRd <= 0)
    {
      iRc = DM_IO;
      break;
    }

    if (NULL != pfChunk)
    {
      iRc = pfChunk(u64Cur, pu8ChunkBuf, (uint32)iRd, pvUser);
      if (DM_OK != iRc)
      {
        break;
      }
    }
    u64Cur += (uint64)iRd;
    u64SentBytes += (uint64)iRd;

    /* 计费网络令牌桶节流（默认 512 KB/s） */
    if ((DM_TRUE == bMeteredNet) && (u32RateBps > 0u))
    {
      uint64 u64ExpectedMs = (u64SentBytes * 1000ULL) / (uint64)u32RateBps;
      uint64 u64ElapsedMs = (dm_hrtime() - u64StartNs) / 1000000ULL;
      if (u64ExpectedMs > u64ElapsedMs)
      {
        dm_sleep((unsigned int)(u64ExpectedMs - u64ElapsedMs));
      }
    }
  }

  dm_free_tag(pu8ChunkBuf);
  memset(&stReq, 0, sizeof(stReq));
  (void)dm_fs_close(NULL, &stReq, (dm_file)iFd, NULL);
  dm_fs_req_cleanup(&stReq);
  return iRc;
}

int bf_svc_blob_download_stream(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                dm_in bool_t bMeteredNet, dm_in bf_svc_blob_dl_chunk_cb pfChunk,
                                dm_io void *pvUser, dm_out char **ppcAckJson)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcShaHex = NULL;
  char acShaHex[DM_SHA256_HEX_SIZE];
  char acCasPath[BF_BLOB__PATH_CAP];
  uint64 u64Offset = 0u;
  uint64 u64MaxBytes = 0u;
  uint64 u64FileSize = 0u;
  uint64 u64MeteredCap = 0u;
  uint32 u32RateBps = 0u;
  uint8 au8Digest[DM_SHA256_DIGEST_SIZE];
  char acActualHex[DM_SHA256_HEX_SIZE];
  int iRc = DM_OK;

  if (NULL != ppcAckJson)
  {
    *ppcAckJson = NULL;
  }
  if ((DM_FALSE == g_stBlob.bInit) || (NULL == pcReqJson) || (0u == uReqLen))
  {
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "invalid attach_req");
    return DM_INVALID;
  }

  pstDoc = dm_json_read(pcReqJson, uReqLen, 4096u, &iRc);
  if (NULL == pstDoc)
  {
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "invalid attach_req json");
    return DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcShaHex = dm_json_str(pstRoot, "/sha256", "");
  u64Offset = dm_json_u64(pstRoot, "/offset", 0u);
  u64MaxBytes = dm_json_u64(pstRoot, "/max_bytes", (uint64)BF_BLOB_FILE_MAX);
  if (DM_FALSE == bf__blob_sha256_valid(pcShaHex))
  {
    dm_json_doc_free(pstDoc);
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "invalid sha256");
    return DM_INVALID;
  }
  bf_str_copy(acShaHex, sizeof(acShaHex), pcShaHex);
  dm_json_doc_free(pstDoc);

  iRc = bf__blob_build_cas_paths(acShaHex, NULL, 0u, acCasPath, sizeof(acCasPath));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_FALSE == bf__blob_file_exists(acCasPath, &u64FileSize))
  {
    bf__blob_set_err_ack(ppcAckJson, DM_NOT_FOUND, "blob not found");
    return DM_NOT_FOUND;
  }

  dm_mutex_lock(&g_stBlob.stLock);
  u64MeteredCap = g_stBlob.u64MeteredCapBytes;
  u32RateBps = g_stBlob.u32MeteredRateBps;
  dm_mutex_unlock(&g_stBlob.stLock);

  if ((DM_TRUE == bMeteredNet) && (u64FileSize > u64MeteredCap))
  {
    bf__blob_set_err_ack(ppcAckJson, BF_BLOB__E_METERED_CAP, "metered cap exceeded");
    return BF_BLOB__E_METERED_CAP;
  }
  if ((u64FileSize > u64MaxBytes) || (u64Offset > u64FileSize))
  {
    bf__blob_set_err_ack(ppcAckJson, DM_RANGE, "offset or size out of range");
    return DM_RANGE;
  }

  /* 校验完整 CAS 正本完整性后再断点分块下发 */
  iRc = dm_sha256_file(acCasPath, au8Digest);
  if (DM_OK == iRc)
  {
    iRc = dm_sha256_to_hex(au8Digest, acActualHex, sizeof(acActualHex));
  }
  if ((DM_OK != iRc) || (DM_TRUE != dm_crypto_const_eq(acActualHex, acShaHex, 64u)))
  {
    bf__blob_set_err_ack(ppcAckJson, DM_INVALID, "cas sha256 corrupt");
    return DM_INVALID;
  }

  iRc = bf__blob_open_and_stream_chunks(acCasPath, u64Offset, u64FileSize, bMeteredNet, u32RateBps,
                                        pfChunk, pvUser);
  if (DM_OK != iRc)
  {
    if (NULL != ppcAckJson)
    {
      *ppcAckJson = bf__blob_make_err_ack(iRc, "stream aborted");
    }
    return iRc;
  }

  bf__blob_set_dl_ok_ack(ppcAckJson, acShaHex, u64FileSize);
  return DM_OK;
}
