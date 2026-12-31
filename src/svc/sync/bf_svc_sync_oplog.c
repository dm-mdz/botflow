/**
 ******************************************************************************
 * @file    bf_svc_sync_oplog.c
 * @brief   M3 同步 oplog 异步拉取封装（从 L3 local_rpc 剥离 dm_db_submit，归属 L1 svc/sync）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sync.oplog"

#include "bf_svc_sync_priv.h"
#include "common/bf_common_util.h"

#include <dm/mem.h>

#include <string.h>

typedef struct bf__sync_oplog_job
{
  char acPeerID[BF_SYNC_DEV_CAP];
  int64 i64SinceMs;
  int64 i64NowMs;
  char *pcRawResp;
  bf_sync_oplog_pull_done_cb pfDone;
  void *pvUser;
} bf__sync_oplog_job_st;

static int sync_oplog__pull_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__sync_oplog_job_st *pstJ = (bf__sync_oplog_job_st *)pvUser;

  if ((NULL == pstDb) || (NULL == pstJ))
  {
    return DM_INVALID;
  }
  return sync_oplog_pull_db(pstDb, pstJ->acPeerID, pstJ->i64SinceMs, pstJ->i64NowMs,
                            &pstJ->pcRawResp);
}

static void sync_oplog__pull_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__sync_oplog_job_st *pstJ = (bf__sync_oplog_job_st *)pvUser;

  if (NULL == pstJ)
  {
    return;
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pcRawResp, pstJ->pvUser);
  }
  if (NULL != pstJ->pcRawResp)
  {
    dm_free_tag(pstJ->pcRawResp);
  }
  dm_free_tag(pstJ);
}

int sync_oplog_pull_async(dm_in const char *pcPeerID, dm_in int64 i64SinceMs, dm_in int64 i64NowMs,
                          dm_in bf_sync_oplog_pull_done_cb pfDone, dm_io void *pvUser)
{
  bf__sync_oplog_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (NULL == pfDone)
  {
    return DM_INVALID;
  }
  pstJ = (bf__sync_oplog_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  bf_str_copy(pstJ->acPeerID, sizeof(pstJ->acPeerID), (NULL != pcPeerID) ? pcPeerID : "");
  pstJ->i64SinceMs = i64SinceMs;
  pstJ->i64NowMs = i64NowMs;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(sync_oplog__pull_db_job, sync_oplog__pull_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
