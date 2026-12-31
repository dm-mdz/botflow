/**
 ******************************************************************************
 * @file    bf_svc_proc_persist.c
 * @brief   M1 进程管理 proc_pids.json 原子持久化与开机孤儿核对清理
 *          （自 bf_svc_proc.c 拆出保持单域内聚）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.proc.persist"

#include "bf_mem_tags.h"
#include "bf_svc_proc_priv.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"

#include <dm/fs_util.h>
#include <dm/json.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

int bf__proc_pids_path(dm_out char *pcOut, dm_in size_t uCap)
{
  int iN = 0;

  if ('\0' == g_stProcMgr.acDataDir[0])
  {
    return DM_NOT_FOUND;
  }
  iN = snprintf(pcOut, uCap, "%s/proc_pids.json", g_stProcMgr.acDataDir);
  if ((iN <= 0) || ((size_t)iN >= uCap))
  {
    return DM_OVERFLOW;
  }
  return DM_OK;
}

void bf__proc_persist_lock_ensure(void)
{
  if (DM_FALSE == g_stProcMgr.bPersistLockInited)
  {
    if (0 == dm_mutex_init(&g_stProcMgr.stPersistLock))
    {
      g_stProcMgr.bPersistLockInited = DM_TRUE;
    }
  }
  return;
}

static char *bf__proc_build_pids_json(dm_in bool_t bIncludeActiveSlots, dm_out size_t *puLenOut)
{
  bf_jbuf_st stJb;
  uint32 u32Idx = 0u;
  bool_t bFirst = DM_TRUE;
  char acTmp[160];
  int iN = 0;

  *puLenOut = 0u;
  if (DM_OK != bf_jbuf_init(&stJb, 512u, BF_MEM_TAG_PROC))
  {
    return NULL;
  }
  stJb.uMaxCap = BF__PROC_PIDS_JSON_CAP;
  iN = snprintf(acTmp, sizeof(acTmp),
                "{\"schema_version\":1,\"host_pid\":%d,\"updated_ms\":%llu,\"procs\":[",
                (int)dm_os_getpid(), (unsigned long long)bf_now_utc_ms());
  if ((iN <= 0) || (DM_OK != bf_jbuf_append_n(&stJb, acTmp, (size_t)iN)))
  {
    bf_jbuf_fini(&stJb);
    return NULL;
  }
  if (DM_TRUE == bIncludeActiveSlots)
  {
    for (u32Idx = 0u; u32Idx < BF_PROC_MAX; u32Idx++)
    {
      const bf__proc_slot_st *pstS = &g_stProcMgr.astSlots[u32Idx];
      if ((BF_PROC_ST_FREE == pstS->u8State) || (pstS->iPid <= 0) || (0u == pstS->u64StartMs))
      {
        continue;
      }
      if ((DM_FALSE == bFirst) && (DM_OK != bf_jbuf_append_c(&stJb, ',')))
      {
        break;
      }
      bFirst = DM_FALSE;
      iN = snprintf(acTmp, sizeof(acTmp),
                    "{\"pid\":%d,\"start_ms\":%llu,\"kind\":%u,\"label\":", pstS->iPid,
                    (unsigned long long)pstS->u64StartMs, (unsigned int)pstS->u8Kind);
      if ((iN <= 0) || (DM_OK != bf_jbuf_append_n(&stJb, acTmp, (size_t)iN)) ||
          (DM_OK != bf_jbuf_append_json_str(&stJb, pstS->acLabel)) ||
          (DM_OK != bf_jbuf_append_c(&stJb, '}')))
      {
        break;
      }
    }
  }
  if (DM_OK != bf_jbuf_append_n(&stJb, "]}", 2u))
  {
    bf_jbuf_fini(&stJb);
    return NULL;
  }
  *puLenOut = stJb.uLen;
  return stJb.pcBuf;
}

static void bf__proc_persist_work_cb(dm_in dm_work_st *pstWork)
{
  bf__proc_persist_req_st *pstReq =
      (bf__proc_persist_req_st *)dm_req_get_data((const dm_req_st *)pstWork);
  uint64 u64Latest = 0u;

  if ((NULL == pstReq) || (NULL == pstReq->pcJson))
  {
    return;
  }
  if (DM_TRUE == g_stProcMgr.bPersistLockInited)
  {
    dm_mutex_lock(&g_stProcMgr.stPersistLock);
  }
  u64Latest = atomic_load_explicit(&g_stProcMgr.u64PersistSeq, memory_order_acquire);
  if ((pstReq->u64Seq >= u64Latest) && (pstReq->u64Seq > g_stProcMgr.u64PersistedSeq))
  {
    (void)dm_fs_write_atomic(pstReq->acPath, pstReq->pcJson, pstReq->uJsonLen,
                             BF__PROC_PIDS_FILE_MODE);
    g_stProcMgr.u64PersistedSeq = pstReq->u64Seq;
  }
  if (DM_TRUE == g_stProcMgr.bPersistLockInited)
  {
    dm_mutex_unlock(&g_stProcMgr.stPersistLock);
  }
  return;
}

static void bf__proc_persist_after_cb(dm_in dm_work_st *pstWork, dm_in int iStatus)
{
  bf__proc_persist_req_st *pstReq =
      (bf__proc_persist_req_st *)dm_req_get_data((const dm_req_st *)pstWork);

  (void)iStatus;
  if (g_stProcMgr.u32PersistInFlight > 0u)
  {
    g_stProcMgr.u32PersistInFlight--;
  }
  if (NULL != pstReq)
  {
    if (NULL != pstReq->pcJson)
    {
      dm_free_tag(pstReq->pcJson);
      pstReq->pcJson = NULL;
    }
    dm_free_tag(pstReq);
  }
  return;
}

void bf__proc_pids_persist_drain(void)
{
  uint32 u32Spins = 0u;

  while ((g_stProcMgr.u32PersistInFlight > 0u) && (u32Spins < 2000u))
  {
    if (0 == dm_run(dm_default_loop(), DM_RUN_ONCE))
    {
      break;
    }
    u32Spins++;
  }
  return;
}

void bf__proc_pids_persist(void)
{
  char acPath[BF__PROC_PATH_CAP];
  char *pcJson = NULL;
  size_t uLen = 0u;
  bf__proc_persist_req_st *pstReq = NULL;
  size_t uPathLen = 0u;

  if (DM_OK != bf__proc_pids_path(acPath, sizeof(acPath)))
  {
    return;
  }
  bf__proc_persist_lock_ensure();
  pcJson = bf__proc_build_pids_json(DM_TRUE, &uLen);
  if (NULL == pcJson)
  {
    return;
  }
  pstReq = (bf__proc_persist_req_st *)dm_calloc_tag(1u, sizeof(bf__proc_persist_req_st),
                                                    BF_MEM_TAG_PROC);
  if (NULL == pstReq)
  {
    dm_free_tag(pcJson);
    return;
  }
  uPathLen = strlen(acPath);
  memcpy(pstReq->acPath, acPath, uPathLen + 1u);
  pstReq->pcJson = pcJson;
  pstReq->uJsonLen = uLen;
  pstReq->u64Seq =
      atomic_fetch_add_explicit(&g_stProcMgr.u64PersistSeq, 1u, memory_order_acq_rel) + 1u;
  dm_req_set_data((dm_req_st *)&pstReq->stWork, pstReq);

  if (0 != dm_queue_work(dm_default_loop(), &pstReq->stWork, bf__proc_persist_work_cb,
                         bf__proc_persist_after_cb))
  {
    dm_free_tag(pstReq->pcJson);
    dm_free_tag(pstReq);
  }
  else
  {
    g_stProcMgr.u32PersistInFlight++;
  }
  return;
}

void bf__proc_pids_persist_empty_sync(dm_in const char *pcPath)
{
  char *pcJson = NULL;
  size_t uLen = 0u;
  uint64 u64Seq = 0u;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return;
  }
  pcJson = bf__proc_build_pids_json(DM_FALSE, &uLen);
  if (NULL == pcJson)
  {
    return;
  }
  u64Seq = atomic_fetch_add_explicit(&g_stProcMgr.u64PersistSeq, 1u, memory_order_acq_rel) + 1u;
  if (DM_TRUE == g_stProcMgr.bPersistLockInited)
  {
    dm_mutex_lock(&g_stProcMgr.stPersistLock);
  }
  (void)dm_fs_write_atomic(pcPath, pcJson, uLen, BF__PROC_PIDS_FILE_MODE);
  g_stProcMgr.u64PersistedSeq = u64Seq;
  if (DM_TRUE == g_stProcMgr.bPersistLockInited)
  {
    dm_mutex_unlock(&g_stProcMgr.stPersistLock);
  }
  dm_free_tag(pcJson);
  return;
}

int bf_svc_proc_reap_orphans(dm_out uint32 *pu32Cleaned, dm_out uint32 *pu32Skipped)
{
  char acPath[BF__PROC_PATH_CAP];
  char *pcRaw = NULL;
  size_t uRawLen = 0u;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iSelfPid = (int)dm_os_getpid();
  uint32 u32Cleaned = 0u;
  uint32 u32Skipped = 0u;
  uint32 u32Idx = 0u;
  int iErr = DM_OK;
  int iRc = DM_OK;

  if (NULL != pu32Cleaned)
  {
    *pu32Cleaned = 0u;
  }
  if (NULL != pu32Skipped)
  {
    *pu32Skipped = 0u;
  }

  if (DM_OK != bf__proc_pids_path(acPath, sizeof(acPath)))
  {
    return DM_OK;
  }

  iRc = dm_fs_read_file(acPath, BF__PROC_PIDS_JSON_CAP, &pcRaw, &uRawLen);
  if (DM_NOT_FOUND == iRc)
  {
    return DM_OK;
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }

  pstDoc = dm_json_read(pcRaw, uRawLen, BF__PROC_PIDS_JSON_CAP, &iErr);
  dm_free(pcRaw);
  if (NULL != pstDoc)
  {
    pstRoot = dm_json_doc_root(pstDoc);
    for (u32Idx = 0u; u32Idx < BF_PROC_MAX; u32Idx++)
    {
      char acPtrPid[48];
      char acPtrStart[48];
      int64 i64Pid = 0;
      uint64 u64RecStart = 0u;
      uint64 u64CurStart = 0u;
      int iStartRc = DM_OK;

      (void)snprintf(acPtrPid, sizeof(acPtrPid), "/procs/%u/pid", u32Idx);
      i64Pid = dm_json_int(pstRoot, acPtrPid, -1);
      if (i64Pid < 0)
      {
        break;
      }
      (void)snprintf(acPtrStart, sizeof(acPtrStart), "/procs/%u/start_ms", u32Idx);
      u64RecStart = dm_json_u64(pstRoot, acPtrStart, 0u);
      if ((i64Pid <= 0) || (0u == u64RecStart) || ((int)i64Pid == iSelfPid))
      {
        continue;
      }

      iStartRc = dm_proc_start_ms((int)i64Pid, &u64CurStart);
      if (DM_NOT_FOUND == iStartRc)
      {
        continue;
      }
      if (DM_OK != iStartRc)
      {
        continue;
      }
      if (u64CurStart != u64RecStart)
      {
        DM_LOG_DEBUG("svc.proc: orphan skipped pid=%d rec=%llu cur=%llu (NOT_MINE=%d)", (int)i64Pid,
                     (unsigned long long)u64RecStart, (unsigned long long)u64CurStart,
                     BF_PROC_E_NOT_MINE);
        u32Skipped++;
      }
      else
      {
        (void)dm_proc_kill_tree((int)i64Pid);
        BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "PROC_ORPHAN_REAPED"}), "pid=%d start_ms=%llu",
                    (int)i64Pid, (unsigned long long)u64RecStart);
        u32Cleaned++;
      }
    }
    dm_json_doc_free(pstDoc);
  }

  bf__proc_pids_persist_empty_sync(acPath);
  if (NULL != pu32Cleaned)
  {
    *pu32Cleaned = u32Cleaned;
  }
  if (NULL != pu32Skipped)
  {
    *pu32Skipped = u32Skipped;
  }
  return DM_OK;
}
