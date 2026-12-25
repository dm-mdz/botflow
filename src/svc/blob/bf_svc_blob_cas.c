/**
 ******************************************************************************
 * @file    bf_svc_blob_cas.c
 * @brief   M7 附件与大文件存储服务 CAS 存取与路径/校验子域实现
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.blob"

#include "bf_svc_blob_priv.h"

#include <dm/crypto.h>
#include <dm/fs_util.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

static char bf__blob_ascii_lower(dm_in char cCh)
{
  if ((cCh >= 'A') && (cCh <= 'Z'))
  {
    return (char)(cCh + ('a' - 'A'));
  }
  return cCh;
}

static bool_t bf__blob_ci_eq(dm_in const char *pcA, dm_in size_t uALen, dm_in const char *pcB)
{
  size_t uI = 0u;
  size_t uBLen = strlen(pcB);

  if (uALen != uBLen)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uALen; uI++)
  {
    if (bf__blob_ascii_lower(pcA[uI]) != bf__blob_ascii_lower(pcB[uI]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

/* 严格校验 64 位小写 SHA-256 hex（TC-SVC-036：拒绝大写与非 64 长度） */
bool_t bf__blob_sha256_valid(dm_in const char *pcHex)
{
  size_t uI = 0u;

  if (NULL == pcHex)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < 64u; uI++)
  {
    char cCh = pcHex[uI];
    bool_t bDigit = ((cCh >= '0') && (cCh <= '9')) ? DM_TRUE : DM_FALSE;
    bool_t bLowerHex = ((cCh >= 'a') && (cCh <= 'f')) ? DM_TRUE : DM_FALSE;
    if ((DM_FALSE == bDigit) && (DM_FALSE == bLowerHex))
    {
      return DM_FALSE;
    }
  }
  return ('\0' == pcHex[64]) ? DM_TRUE : DM_FALSE;
}

/* 严格文件名防路径穿越与 Windows 保留设备名校验（03 册 §4.2 / TC-SVC-025） */
bool_t bf__blob_filename_valid(dm_in const char *pcName)
{
  static const char *const s_apcReserved[] = {
      "CON",  "PRN",  "AUX",  "NUL",  "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7",
      "COM8", "COM9", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
  size_t uLen = 0u;
  size_t uI = 0u;
  size_t uStemLen = 0u;

  if (NULL == pcName)
  {
    return DM_FALSE;
  }
  uLen = strlen(pcName);
  if ((0u == uLen) || (uLen > BF_BLOB__FILENAME_MAX))
  {
    return DM_FALSE;
  }
  if ((' ' == pcName[0]) || (' ' == pcName[uLen - 1u]) || ('.' == pcName[uLen - 1u]))
  {
    return DM_FALSE;
  }
  /* 拦截内部上传临时文件保留前缀 ".upl_" */
  if ((uLen >= 5u) && (DM_TRUE == bf__blob_ci_eq(pcName, 5u, ".upl_")))
  {
    return DM_FALSE;
  }

  for (uI = 0u; uI < uLen; uI++)
  {
    unsigned char u8Ch = (unsigned char)pcName[uI];
    if ((u8Ch < 0x20u) || (0x7Fu == u8Ch) || ('/' == pcName[uI]) || ('\\' == pcName[uI]) ||
        (':' == pcName[uI]))
    {
      return DM_FALSE;
    }
    if (('.' == pcName[uI]) && ((uI + 1u) < uLen) && ('.' == pcName[uI + 1u]))
    {
      return DM_FALSE;
    }
    if (('%' == pcName[uI]) && ((uI + 2u) < uLen))
    {
      char c1 = bf__blob_ascii_lower(pcName[uI + 1u]);
      char c2 = bf__blob_ascii_lower(pcName[uI + 2u]);
      if ((('2' == c1) && (('e' == c2) || ('f' == c2))) || (('5' == c1) && ('c' == c2)))
      {
        return DM_FALSE;
      }
    }
  }

  uStemLen = uLen;
  for (uI = 0u; uI < uLen; uI++)
  {
    if ('.' == pcName[uI])
    {
      uStemLen = uI;
      break;
    }
  }
  /* 基名去尾空白与尾点后再判 Windows 保留设备名（拦截 "CON .txt" 等变体） */
  while ((uStemLen > 0u) && ((' ' == pcName[uStemLen - 1u]) || ('.' == pcName[uStemLen - 1u])))
  {
    uStemLen--;
  }
  for (uI = 0u; uI < ARRAY_SIZE(s_apcReserved); uI++)
  {
    if (DM_TRUE == bf__blob_ci_eq(pcName, uStemLen, s_apcReserved[uI]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

bool_t bf__blob_file_exists(dm_in const char *pcPath, dm_out uint64 *pu64SizeOut)
{
  dm_fs_st stReq;
  int iRc = 0;

  if (NULL != pu64SizeOut)
  {
    *pu64SizeOut = 0u;
  }
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_stat(NULL, &stReq, pcPath, NULL);
  if (0 == iRc)
  {
    if (NULL != pu64SizeOut)
    {
      *pu64SizeOut = (uint64)stReq.statbuf.st_size;
    }
    dm_fs_req_cleanup(&stReq);
    return DM_TRUE;
  }
  dm_fs_req_cleanup(&stReq);
  return DM_FALSE;
}

void bf__blob_unlink_quiet(dm_in const char *pcPath)
{
  dm_fs_st stReq;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return;
  }
  memset(&stReq, 0, sizeof(stReq));
  (void)dm_fs_unlink(NULL, &stReq, pcPath, NULL);
  dm_fs_req_cleanup(&stReq);
}

int bf__blob_build_cas_paths(dm_in const char *pcSha256Hex, dm_out char *pcDirBuf,
                             dm_in size_t uDirCap, dm_out char *pcFileBuf, dm_in size_t uFileCap)
{
  int iNeed = 0;

  if ((DM_FALSE == g_stBlob.bInit) || (DM_FALSE == bf__blob_sha256_valid(pcSha256Hex)))
  {
    return DM_INVALID;
  }
  if ((NULL != pcDirBuf) && (uDirCap > 0u))
  {
    iNeed = snprintf(pcDirBuf, uDirCap, "%s/files/blobs/sha256/%c%c/%c%c", g_stBlob.acDataDir,
                     pcSha256Hex[0], pcSha256Hex[1], pcSha256Hex[2], pcSha256Hex[3]);
    if ((iNeed < 0) || ((size_t)iNeed >= uDirCap))
    {
      return DM_OVERFLOW;
    }
  }
  if ((NULL != pcFileBuf) && (uFileCap > 0u))
  {
    iNeed = snprintf(pcFileBuf, uFileCap, "%s/files/blobs/sha256/%c%c/%c%c/%s", g_stBlob.acDataDir,
                     pcSha256Hex[0], pcSha256Hex[1], pcSha256Hex[2], pcSha256Hex[3], pcSha256Hex);
    if ((iNeed < 0) || ((size_t)iNeed >= uFileCap))
    {
      return DM_OVERFLOW;
    }
  }
  return DM_OK;
}

/* 同目录随机临时文件拷贝后原子 rename，杜绝跨卷半写文件竞争 */
int bf__blob_copy_atomic(dm_in const char *pcSrcPath, dm_in const char *pcDstDir,
                         dm_in const char *pcDstPath, dm_in const char *pcTag)
{
  uint8 au8Rand[8];
  char acStage[BF_BLOB__PATH_CAP];
  dm_fs_st stReq;
  int iNeed = 0;
  int iRc = 0;

  if (DM_OK != dm_crypto_random(au8Rand, sizeof(au8Rand)))
  {
    uint64 u64T = dm_hrtime();
    memcpy(au8Rand, &u64T, sizeof(au8Rand));
  }
  iNeed = snprintf(acStage, sizeof(acStage), "%s/.%s_%02x%02x%02x%02x%02x%02x%02x%02x.tmp",
                   pcDstDir, pcTag, (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                   (unsigned)au8Rand[2], (unsigned)au8Rand[3], (unsigned)au8Rand[4],
                   (unsigned)au8Rand[5], (unsigned)au8Rand[6], (unsigned)au8Rand[7]);
  if ((iNeed < 0) || ((size_t)iNeed >= sizeof(acStage)))
  {
    return DM_OVERFLOW;
  }

  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_copyfile(NULL, &stReq, pcSrcPath, acStage, 0, NULL);
  dm_fs_req_cleanup(&stReq);
  if (0 != iRc)
  {
    bf__blob_unlink_quiet(acStage);
    return DM_IO;
  }

  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_rename(NULL, &stReq, acStage, pcDstPath, NULL);
  dm_fs_req_cleanup(&stReq);
  if (0 != iRc)
  {
    bf__blob_unlink_quiet(acStage);
    return DM_IO;
  }
  return DM_OK;
}

static bf__blob_inflight_st *bf__blob_inflight_find_locked(dm_in const char *pcSha256Hex)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_BLOB__INFLIGHT_MAX; u32I++)
  {
    if ((g_stBlob.astInflight[u32I].u32RefCount > 0u) &&
        (0 == strcmp(g_stBlob.astInflight[u32I].acSha256Hex, pcSha256Hex)))
    {
      return &g_stBlob.astInflight[u32I];
    }
  }
  return NULL;
}

static bf__blob_inflight_st *bf__blob_inflight_alloc_locked(dm_in const char *pcSha256Hex)
{
  uint32 u32I = 0u;
  bf__blob_inflight_st *pstExisting = bf__blob_inflight_find_locked(pcSha256Hex);
  if (NULL != pstExisting)
  {
    return pstExisting;
  }
  for (u32I = 0u; u32I < BF_BLOB__INFLIGHT_MAX; u32I++)
  {
    if (0u == g_stBlob.astInflight[u32I].u32RefCount)
    {
      memset(&g_stBlob.astInflight[u32I], 0, sizeof(g_stBlob.astInflight[u32I]));
      bf_str_copy(g_stBlob.astInflight[u32I].acSha256Hex,
                  sizeof(g_stBlob.astInflight[u32I].acSha256Hex), pcSha256Hex);
      return &g_stBlob.astInflight[u32I];
    }
  }
  return NULL;
}

static void bf__blob_inflight_dec_locked(dm_io bf__blob_inflight_st *pstSlot)
{
  if ((NULL == pstSlot) || (0u == pstSlot->u32RefCount))
  {
    return;
  }
  pstSlot->u32RefCount--;
  if (0u == pstSlot->u32RefCount)
  {
    memset(pstSlot, 0, sizeof(*pstSlot));
  }
}

static void bf__blob_inflight_promote_locked(dm_in const char *pcSha256Hex)
{
  bf__blob_inflight_st *pstSlot = bf__blob_inflight_find_locked(pcSha256Hex);
  if (NULL != pstSlot)
  {
    pstSlot->bCreatedUncommitted = DM_FALSE;
  }
}

void bf__blob_inflight_promote(dm_in const char *pcSha256Hex)
{
  if ((DM_FALSE == g_stBlob.bInit) || (DM_FALSE == bf__blob_sha256_valid(pcSha256Hex)))
  {
    return;
  }
  dm_mutex_lock(&g_stBlob.stLock);
  bf__blob_inflight_promote_locked(pcSha256Hex);
  dm_mutex_unlock(&g_stBlob.stLock);
}

int blob_cas_put_buffer(dm_in const uint8 *pu8Data, dm_in size_t uLen,
                        dm_out bf_blob_cas_put_res_st *pstOut)
{
  uint8 au8Digest[DM_SHA256_DIGEST_SIZE];
  char acHex[DM_SHA256_HEX_SIZE];
  char acCasDir[BF_BLOB__PATH_CAP];
  char acCasPath[BF_BLOB__PATH_CAP];
  int iRc = DM_OK;

  if ((DM_FALSE == g_stBlob.bInit) || (NULL == pu8Data) || (0u == uLen) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  if (uLen > (size_t)BF_BLOB_FILE_MAX)
  {
    return DM_OVERFLOW;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  iRc = dm_sha256_buf(pu8Data, uLen, au8Digest);
  if (DM_OK == iRc)
  {
    iRc = dm_sha256_to_hex(au8Digest, acHex, sizeof(acHex));
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = bf__blob_build_cas_paths(acHex, acCasDir, sizeof(acCasDir), acCasPath, sizeof(acCasPath));
  if (DM_OK != iRc)
  {
    return iRc;
  }

  bf_str_copy(pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex), acHex);
  bf_str_copy(pstOut->acCasPath, sizeof(pstOut->acCasPath), acCasPath);

  dm_mutex_lock(&g_stBlob.stLock);
  if (DM_TRUE == bf__blob_file_exists(acCasPath, NULL))
  {
    bf__blob_inflight_promote_locked(acHex);
    dm_mutex_unlock(&g_stBlob.stLock);
    pstOut->bDedupHit = DM_TRUE;
    return DM_OK;
  }
  dm_mutex_unlock(&g_stBlob.stLock);

  iRc = dm_fs_mkdir_p(acCasDir, 0700);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_fs_write_atomic(acCasPath, pu8Data, uLen, 0600);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  dm_mutex_lock(&g_stBlob.stLock);
  bf__blob_inflight_promote_locked(acHex);
  dm_mutex_unlock(&g_stBlob.stLock);
  pstOut->bDedupHit = DM_FALSE;
  return DM_OK;
}

int blob_cas_get_buffer(dm_in const char *pcSha256Hex, dm_in size_t uMaxBytes,
                        dm_out uint8 **ppu8Out, dm_out size_t *puLenOut)
{
  char acCasPath[BF_BLOB__PATH_CAP];
  size_t uLimit = 0u;
  char *pcRaw = NULL;
  size_t uReadLen = 0u;
  uint8 au8Digest[DM_SHA256_DIGEST_SIZE];
  char acActualHex[DM_SHA256_HEX_SIZE];
  uint8 *pu8Tagged = NULL;
  int iRc = DM_OK;

  if (NULL != ppu8Out)
  {
    *ppu8Out = NULL;
  }
  if (NULL != puLenOut)
  {
    *puLenOut = 0u;
  }
  /* 入口严格校验 64 位小写 SHA-256，非法直接拒返 DM_INVALID，绝不触碰文件系统（TC-SVC-036） */
  if ((DM_FALSE == g_stBlob.bInit) || (NULL == ppu8Out) || (NULL == puLenOut) ||
      (DM_FALSE == bf__blob_sha256_valid(pcSha256Hex)))
  {
    return DM_INVALID;
  }

  uLimit = ((0u == uMaxBytes) || (uMaxBytes > (size_t)BF_BLOB_FILE_MAX)) ? (size_t)BF_BLOB_FILE_MAX
                                                                         : uMaxBytes;
  iRc = bf__blob_build_cas_paths(pcSha256Hex, NULL, 0u, acCasPath, sizeof(acCasPath));
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = dm_fs_read_file(acCasPath, uLimit, &pcRaw, &uReadLen);
  if (DM_RANGE == iRc)
  {
    return DM_OVERFLOW;
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* 读时二次 SHA-256 完整性校验 + 常时间比对（TC-SVC-024） */
  iRc = dm_sha256_buf(pcRaw, uReadLen, au8Digest);
  if (DM_OK == iRc)
  {
    iRc = dm_sha256_to_hex(au8Digest, acActualHex, sizeof(acActualHex));
  }
  if ((DM_OK != iRc) || (DM_TRUE != dm_crypto_const_eq(acActualHex, pcSha256Hex, 64u)))
  {
    BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "CAS_INTEGRITY_FAIL", .i32Rc = iRc}),
                 "expected=%s actual=%s path=%s", pcSha256Hex, (DM_OK == iRc) ? acActualHex : "err",
                 acCasPath);
    dm_free(pcRaw);
    return DM_INVALID;
  }

  pu8Tagged = (uint8 *)dm_malloc_tag(uReadLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pu8Tagged)
  {
    dm_free(pcRaw);
    return DM_ALLOC;
  }
  if (uReadLen > 0u)
  {
    memcpy(pu8Tagged, pcRaw, uReadLen);
  }
  pu8Tagged[uReadLen] = 0u;
  dm_free(pcRaw);

  *ppu8Out = pu8Tagged;
  *puLenOut = uReadLen;
  return DM_OK;
}

int blob_cas_commit_file(dm_in const char *pcTmpPath, dm_in const char *pcSha256Hex,
                         dm_out bf_blob_cas_put_res_st *pstOut)
{
  char acCasDir[BF_BLOB__PATH_CAP];
  char acCasPath[BF_BLOB__PATH_CAP];
  dm_fs_st stReq;
  int iRc = DM_OK;

  if ((DM_FALSE == g_stBlob.bInit) || (NULL == pcTmpPath) || ('\0' == pcTmpPath[0]) ||
      (NULL == pstOut) || (DM_FALSE == bf__blob_sha256_valid(pcSha256Hex)))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  iRc = bf__blob_build_cas_paths(pcSha256Hex, acCasDir, sizeof(acCasDir), acCasPath,
                                 sizeof(acCasPath));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bf_str_copy(pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex), pcSha256Hex);
  bf_str_copy(pstOut->acCasPath, sizeof(pstOut->acCasPath), acCasPath);

  dm_mutex_lock(&g_stBlob.stLock);
  if (DM_TRUE == bf__blob_file_exists(acCasPath, NULL))
  {
    bf__blob_inflight_promote_locked(pcSha256Hex);
    dm_mutex_unlock(&g_stBlob.stLock);
    bf__blob_unlink_quiet(pcTmpPath);
    pstOut->bDedupHit = DM_TRUE;
    return DM_OK;
  }
  iRc = dm_fs_mkdir_p(acCasDir, 0700);
  if (DM_OK != iRc)
  {
    dm_mutex_unlock(&g_stBlob.stLock);
    return iRc;
  }
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_rename(NULL, &stReq, pcTmpPath, acCasPath, NULL);
  dm_fs_req_cleanup(&stReq);
  if (0 == iRc)
  {
    bf__blob_inflight_promote_locked(pcSha256Hex);
    dm_mutex_unlock(&g_stBlob.stLock);
    pstOut->bDedupHit = DM_FALSE;
    return DM_OK;
  }
  dm_mutex_unlock(&g_stBlob.stLock);

  iRc = bf__blob_copy_atomic(pcTmpPath, acCasDir, acCasPath, "cas");
  dm_mutex_lock(&g_stBlob.stLock);
  if (DM_OK == iRc)
  {
    bf__blob_inflight_promote_locked(pcSha256Hex);
    dm_mutex_unlock(&g_stBlob.stLock);
    bf__blob_unlink_quiet(pcTmpPath);
    pstOut->bDedupHit = DM_FALSE;
    return DM_OK;
  }
  if (DM_TRUE == bf__blob_file_exists(acCasPath, NULL))
  {
    bf__blob_inflight_promote_locked(pcSha256Hex);
    dm_mutex_unlock(&g_stBlob.stLock);
    bf__blob_unlink_quiet(pcTmpPath);
    pstOut->bDedupHit = DM_TRUE;
    return DM_OK;
  }
  dm_mutex_unlock(&g_stBlob.stLock);
  return iRc;
}

static int bf__blob_make_stage_path(dm_in const char *pcDstDir, dm_out char *pcStage,
                                    dm_in size_t uCap)
{
  uint8 au8Rand[8];
  int iNeed = 0;

  if (DM_OK != dm_crypto_random(au8Rand, sizeof(au8Rand)))
  {
    uint64 u64T = dm_hrtime();
    memcpy(au8Rand, &u64T, sizeof(au8Rand));
  }
  iNeed = snprintf(pcStage, uCap, "%s/.pin_%02x%02x%02x%02x%02x%02x%02x%02x.tmp", pcDstDir,
                   (unsigned)au8Rand[0], (unsigned)au8Rand[1], (unsigned)au8Rand[2],
                   (unsigned)au8Rand[3], (unsigned)au8Rand[4], (unsigned)au8Rand[5],
                   (unsigned)au8Rand[6], (unsigned)au8Rand[7]);
  return ((iNeed > 0) && ((size_t)iNeed < uCap)) ? DM_OK : DM_OVERFLOW;
}

int blob_cas_commit_file_pinned(dm_in const char *pcTmpPath, dm_in const char *pcSha256Hex,
                                dm_out bf_blob_cas_put_res_st *pstOut)
{
  char acCasDir[BF_BLOB__PATH_CAP];
  char acCasPath[BF_BLOB__PATH_CAP];
  char acStage[BF_BLOB__PATH_CAP];
  bf__blob_inflight_st *pstSlot = NULL;
  dm_fs_st stReq;
  int iRc = DM_OK;

  if ((DM_FALSE == g_stBlob.bInit) || (NULL == pcTmpPath) || ('\0' == pcTmpPath[0]) ||
      (NULL == pstOut) || (DM_FALSE == bf__blob_sha256_valid(pcSha256Hex)))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  iRc = bf__blob_build_cas_paths(pcSha256Hex, acCasDir, sizeof(acCasDir), acCasPath,
                                 sizeof(acCasPath));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bf_str_copy(pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex), pcSha256Hex);
  bf_str_copy(pstOut->acCasPath, sizeof(pstOut->acCasPath), acCasPath);

  dm_mutex_lock(&g_stBlob.stLock);
  pstSlot = bf__blob_inflight_alloc_locked(pcSha256Hex);
  if (NULL == pstSlot)
  {
    dm_mutex_unlock(&g_stBlob.stLock);
    return DM_BUSY;
  }
  pstSlot->u32RefCount++;

  if (DM_TRUE == bf__blob_file_exists(acCasPath, NULL))
  {
    dm_mutex_unlock(&g_stBlob.stLock);
    bf__blob_unlink_quiet(pcTmpPath);
    pstOut->bDedupHit = DM_TRUE;
    return DM_OK;
  }
  iRc = dm_fs_mkdir_p(acCasDir, 0700);
  if (DM_OK != iRc)
  {
    bf__blob_inflight_dec_locked(pstSlot);
    dm_mutex_unlock(&g_stBlob.stLock);
    return iRc;
  }
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_rename(NULL, &stReq, pcTmpPath, acCasPath, NULL);
  dm_fs_req_cleanup(&stReq);
  if (0 == iRc)
  {
    pstSlot->bCreatedUncommitted = DM_TRUE;
    dm_mutex_unlock(&g_stBlob.stLock);
    pstOut->bDedupHit = DM_FALSE;
    return DM_OK;
  }
  /* Cross-volume fallback: release lock during disk copy while keeping u32RefCount pinned */
  dm_mutex_unlock(&g_stBlob.stLock);

  iRc = bf__blob_make_stage_path(acCasDir, acStage, sizeof(acStage));
  if (DM_OK == iRc)
  {
    memset(&stReq, 0, sizeof(stReq));
    iRc = (0 == dm_fs_copyfile(NULL, &stReq, pcTmpPath, acStage, 0, NULL)) ? DM_OK : DM_IO;
    dm_fs_req_cleanup(&stReq);
  }

  dm_mutex_lock(&g_stBlob.stLock);
  pstSlot = bf__blob_inflight_find_locked(pcSha256Hex);
  if (DM_OK != iRc)
  {
    bf__blob_inflight_dec_locked(pstSlot);
    dm_mutex_unlock(&g_stBlob.stLock);
    bf__blob_unlink_quiet(acStage);
    return iRc;
  }
  if (DM_TRUE == bf__blob_file_exists(acCasPath, NULL))
  {
    dm_mutex_unlock(&g_stBlob.stLock);
    bf__blob_unlink_quiet(acStage);
    bf__blob_unlink_quiet(pcTmpPath);
    pstOut->bDedupHit = DM_TRUE;
    return DM_OK;
  }
  memset(&stReq, 0, sizeof(stReq));
  iRc = (0 == dm_fs_rename(NULL, &stReq, acStage, acCasPath, NULL)) ? DM_OK : DM_IO;
  dm_fs_req_cleanup(&stReq);
  if (DM_OK == iRc)
  {
    if (NULL != pstSlot)
    {
      pstSlot->bCreatedUncommitted = DM_TRUE;
    }
    dm_mutex_unlock(&g_stBlob.stLock);
    bf__blob_unlink_quiet(pcTmpPath);
    pstOut->bDedupHit = DM_FALSE;
    return DM_OK;
  }
  bf__blob_inflight_dec_locked(pstSlot);
  dm_mutex_unlock(&g_stBlob.stLock);
  bf__blob_unlink_quiet(acStage);
  return iRc;
}

void blob_cas_pin_commit(dm_in const char *pcSha256Hex)
{
  bf__blob_inflight_st *pstSlot = NULL;
  if ((DM_FALSE == g_stBlob.bInit) || (DM_FALSE == bf__blob_sha256_valid(pcSha256Hex)))
  {
    return;
  }
  dm_mutex_lock(&g_stBlob.stLock);
  pstSlot = bf__blob_inflight_find_locked(pcSha256Hex);
  if (NULL != pstSlot)
  {
    pstSlot->bCreatedUncommitted = DM_FALSE;
    bf__blob_inflight_dec_locked(pstSlot);
  }
  dm_mutex_unlock(&g_stBlob.stLock);
}

void blob_cas_pin_release_no_unlink(dm_in const char *pcSha256Hex)
{
  bf__blob_inflight_st *pstSlot = NULL;
  if ((DM_FALSE == g_stBlob.bInit) || (DM_FALSE == bf__blob_sha256_valid(pcSha256Hex)))
  {
    return;
  }
  dm_mutex_lock(&g_stBlob.stLock);
  pstSlot = bf__blob_inflight_find_locked(pcSha256Hex);
  if (NULL != pstSlot)
  {
    bf__blob_inflight_dec_locked(pstSlot);
  }
  dm_mutex_unlock(&g_stBlob.stLock);
}

void blob_cas_pin_rollback_db(dm_in dm_db_st *pstDb, dm_in const char *pcSha256Hex,
                              dm_in const char *pcCasPath)
{
  bf_blob_idx_state_et eIdx = BF_BLOB_IDX_ERR;
  bf__blob_inflight_st *pstSlot = NULL;

  if ((DM_FALSE == g_stBlob.bInit) || (DM_FALSE == bf__blob_sha256_valid(pcSha256Hex)))
  {
    return;
  }
  eIdx = blob_index_lookup_state_db(pstDb, pcSha256Hex);
  if (BF_BLOB_IDX_ERR == eIdx)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "CAS_ROLLBACK_SKIP_DB_ERR", .i32Rc = DM_IO}), "sha=%s",
                pcSha256Hex);
    blob_cas_pin_release_no_unlink(pcSha256Hex);
    return;
  }
  if (BF_BLOB_IDX_EXISTS == eIdx)
  {
    blob_cas_pin_commit(pcSha256Hex);
    return;
  }

  dm_mutex_lock(&g_stBlob.stLock);
  pstSlot = bf__blob_inflight_find_locked(pcSha256Hex);
  if (NULL != pstSlot)
  {
    if ((1u == pstSlot->u32RefCount) && (DM_TRUE == pstSlot->bCreatedUncommitted))
    {
      bf__blob_unlink_quiet(pcCasPath);
      memset(pstSlot, 0, sizeof(*pstSlot));
    }
    else
    {
      bf__blob_inflight_dec_locked(pstSlot);
    }
  }
  dm_mutex_unlock(&g_stBlob.stLock);
}
