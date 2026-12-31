/**
 ******************************************************************************
 * @file    bf_svc_blob_index.c
 * @brief   M7 blob_index 异步入库与 CAS pin 事务回滚（归属 L1 svc/blob，零其他 svc/biz 依赖）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.blob.idx"

#include "svc/blob/bf_svc_blob_index.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"

#include <dm/mem.h>

#include <string.h>

#define BF_BLOB_PIN_RB_MAX 16u

typedef struct bf__blob_idx_upsert_job
{
  char acSha[65];
  char acOrigin[64];
  int64 i64SizeBytes;
  char acMime[128];
  char acCasPath[512];
  int64 i64NowMs;
} bf__blob_idx_upsert_job_st;

typedef struct bf__blob_pin_rb_job
{
  char aacSha[BF_BLOB_PIN_RB_MAX][65];
  char aacCasPath[BF_BLOB_PIN_RB_MAX][512];
  uint32 u32Count;
} bf__blob_pin_rb_job_st;

static int bf__blob_idx_upsert_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf__blob_idx_upsert_job_st *pstJ = (const bf__blob_idx_upsert_job_st *)pvUser;
  bf_blob_index_rec_st stRec;

  if ((NULL == pstDb) || (NULL == pstJ) || ('\0' == pstJ->acSha[0]))
  {
    return DM_INVALID;
  }
  memset(&stRec, 0, sizeof(stRec));
  stRec.pcSha256Hex = pstJ->acSha;
  stRec.pcOriginDeviceID = pstJ->acOrigin;
  stRec.i64SizeBytes = pstJ->i64SizeBytes;
  stRec.pcMimeType = pstJ->acMime;
  stRec.pcLocalCachedPath = pstJ->acCasPath;
  stRec.i64LastAccessMs = pstJ->i64NowMs;
  return blob_index_upsert(pstDb, &stRec);
}

static void bf__blob_idx_upsert_done(dm_in int iRc, dm_io void *pvUser)
{
  if (DM_OK != iRc)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "BLOB_IDX_DB_FAIL", .i32Rc = iRc}), "err=%s",
                dm_errno_str(iRc));
  }
  if (NULL != pvUser)
  {
    dm_free_tag(pvUser);
  }
}

int bf_svc_blob_index_upsert_async(dm_in const char *pcSha256Hex, dm_in const char *pcOriginDev,
                                   dm_in int64 i64SizeBytes, dm_in const char *pcMimeOpt,
                                   dm_in const char *pcCasPath)
{
  bf__blob_idx_upsert_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pcSha256Hex) || ('\0' == pcSha256Hex[0]))
  {
    return DM_INVALID;
  }
  pstJ = (bf__blob_idx_upsert_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  bf_str_copy(pstJ->acSha, sizeof(pstJ->acSha), pcSha256Hex);
  bf_str_copy(pstJ->acOrigin, sizeof(pstJ->acOrigin),
              ((NULL != pcOriginDev) && ('\0' != pcOriginDev[0])) ? pcOriginDev : "local");
  pstJ->i64SizeBytes = i64SizeBytes;
  bf_str_copy(pstJ->acMime, sizeof(pstJ->acMime),
              ((NULL != pcMimeOpt) && ('\0' != pcMimeOpt[0])) ? pcMimeOpt
                                                              : "application/octet-stream");
  bf_str_copy(pstJ->acCasPath, sizeof(pstJ->acCasPath), (NULL != pcCasPath) ? pcCasPath : "");
  pstJ->i64NowMs = bf_now_utc_ms();

  iRc = dm_db_submit(bf__blob_idx_upsert_db_job, bf__blob_idx_upsert_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

static int bf__blob_pin_rb_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf__blob_pin_rb_job_st *pstRb = (const bf__blob_pin_rb_job_st *)pvUser;
  uint32 u32I = 0u;

  if ((NULL == pstDb) || (NULL == pstRb))
  {
    return DM_OK;
  }
  for (u32I = 0u; u32I < pstRb->u32Count; u32I++)
  {
    blob_cas_pin_rollback_db(pstDb, pstRb->aacSha[u32I], pstRb->aacCasPath[u32I]);
  }
  return DM_OK;
}

static void bf__blob_pin_rb_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__blob_pin_rb_job_st *pstRb = (bf__blob_pin_rb_job_st *)pvUser;
  uint32 u32I = 0u;

  if (NULL == pstRb)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    for (u32I = 0u; u32I < pstRb->u32Count; u32I++)
    {
      blob_cas_pin_release_no_unlink(pstRb->aacSha[u32I]);
    }
  }
  dm_free_tag(pstRb);
}

int bf_svc_blob_cas_pin_rollback_async(dm_in const char (*pacSha)[65],
                                       dm_in const char (*pacCasPath)[512], dm_in uint32 u32Count)
{
  bf__blob_pin_rb_job_st *pstRb = NULL;
  uint32 u32I = 0u;
  uint32 u32Use = (u32Count > BF_BLOB_PIN_RB_MAX) ? BF_BLOB_PIN_RB_MAX : u32Count;
  int iRc = DM_OK;

  if ((0u == u32Use) || (NULL == pacSha) || (NULL == pacCasPath))
  {
    return DM_OK;
  }
  pstRb = (bf__blob_pin_rb_job_st *)dm_calloc_tag(1u, sizeof(*pstRb), DM_MEM_TAG_SCENARIO);
  if (NULL == pstRb)
  {
    for (u32I = 0u; u32I < u32Use; u32I++)
    {
      blob_cas_pin_release_no_unlink(pacSha[u32I]);
    }
    return DM_ALLOC;
  }
  pstRb->u32Count = u32Use;
  for (u32I = 0u; u32I < u32Use; u32I++)
  {
    bf_str_copy(pstRb->aacSha[u32I], sizeof(pstRb->aacSha[u32I]), pacSha[u32I]);
    bf_str_copy(pstRb->aacCasPath[u32I], sizeof(pstRb->aacCasPath[u32I]), pacCasPath[u32I]);
  }
  iRc = dm_db_submit(bf__blob_pin_rb_db_job, bf__blob_pin_rb_done, pstRb);
  if (DM_OK != iRc)
  {
    for (u32I = 0u; u32I < u32Use; u32I++)
    {
      blob_cas_pin_release_no_unlink(pstRb->aacSha[u32I]);
    }
    dm_free_tag(pstRb);
  }
  return iRc;
}
