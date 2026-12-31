/**
 ******************************************************************************
 * @file    bf_svc_sync_reconcile.c
 * @brief   M3 算法 B（30 天墓碑清理与 oplog_pull）与算法 C（事务包裹 60s 摘要对账、
 *          BF-258 全分支子哈希清理、主线程安全入队/发帧）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sync"

#include "bf_svc_sync_priv.h"
#include "common/bf_dfx_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stReconcileEmptyDelRlBkt;

/* ========================================================================== */
/* 算法 B：30 天墓碑清理与 dev.sync.oplog_pull(6411) 超期全量重建拦截          */
/* ========================================================================== */

int sync_tombstone_gc_db(dm_in dm_db_st *pstDb, dm_in int64 i64NowMs, dm_out uint32 *pu32Purged)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64Cutoff = 0;
  int iRc = DM_OK;
  uint32 u32Cnt = 0u;

  if (NULL == pstDb)
  {
    return DM_INVALID;
  }
  if (DM_TRUE != g_stSync.bIsPrimary)
  {
    return DM_OK;
  }
  if (i64NowMs <= 0)
  {
    i64NowMs = sync__now_ms();
  }
  i64Cutoff = i64NowMs - BF_SYNC_TOMBSTONE_KEEP_MS;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "DELETE FROM sync_tombstone WHERE deleted_ms < ?1;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64Cutoff);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == iRc)
  {
    int iChg = dm_db_changes(pstDb);
    if (iChg > 0)
    {
      u32Cnt = (uint32)iChg;
    }
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  if (DM_OK == iRc)
  {
    g_stSync.stStats.u64TombstonesPurged += (uint64)u32Cnt;
    if (NULL != pu32Purged)
    {
      *pu32Purged = u32Cnt;
    }
  }
  return iRc;
}

int sync_oplog_pull_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID, dm_in int64 i64SinceMs,
                       dm_in int64 i64NowMs, dm_out char **ppcRespJson)
{
  dm_stmt_st *pstStmt = NULL;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 512u;
  bool_t bFirst = DM_TRUE;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == ppcRespJson))
  {
    return DM_INVALID;
  }
  *ppcRespJson = NULL;
  if (i64NowMs <= 0)
  {
    i64NowMs = sync__now_ms();
  }
  if ((i64SinceMs > 0) && (i64SinceMs < (i64NowMs - BF_SYNC_TOMBSTONE_KEEP_MS)))
  {
    return BF_SYNC_E_SNAPSHOT_REQUIRED;
  }

  pcBuf = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    return DM_ALLOC;
  }
  pcBuf[0] = '\0';
  if (!sync__buf_append(&pcBuf, &uLen, &uCap, "{\"ok\":true,\"tombstones\":[", 25u))
  {
    dm_free_tag(pcBuf);
    return DM_ALLOC;
  }

  iRc = dm_db_prep(pstDb,
                   "SELECT entity_type, entity_uid, deleted_ms, epoch FROM sync_tombstone "
                   "WHERE deleted_ms >= ?1 ORDER BY deleted_ms ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_free_tag(pcBuf);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64SinceMs);
  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    const char *pcT = dm_db_col_text(pstStmt, 0);
    const char *pcU = dm_db_col_text(pstStmt, 1);
    int64 i64D = dm_db_col_int64(pstStmt, 2);
    int64 i64E = dm_db_col_int64(pstStmt, 3);
    char acTail[64];
    int iTL = snprintf(acTail, sizeof(acTail), ",\"deleted_ms\":%lld,\"epoch\":%lld}",
                       (long long)i64D, (long long)i64E);
    bf__sync_entity_st *pstEnt = sync__find_entity(pcT);
    if ((NULL != pstEnt) && (DM_FALSE == sync__proj_gate_allow_db(pstDb, pstEnt, pcU, NULL)))
    {
      continue;
    }
    if (((DM_FALSE == bFirst) && !sync__buf_append(&pcBuf, &uLen, &uCap, ",", 1u)) ||
        !sync__buf_append(&pcBuf, &uLen, &uCap, "{\"entity_type\":", 15u) ||
        !sync__append_json_escaped(&pcBuf, &uLen, &uCap, pcT) ||
        !sync__buf_append(&pcBuf, &uLen, &uCap, ",\"uid\":", 7u) ||
        !sync__append_json_escaped(&pcBuf, &uLen, &uCap, pcU) ||
        !sync__buf_append(&pcBuf, &uLen, &uCap, acTail, (size_t)iTL))
    {
      iRc = DM_ALLOC;
      break;
    }
    bFirst = DM_FALSE;
  }
  dm_db_finalize(pstStmt);

  if ((DM_OK != iRc) || !sync__buf_append(&pcBuf, &uLen, &uCap, "]}", 2u))
  {
    dm_free_tag(pcBuf);
    return (DM_OK != iRc) ? iRc : DM_ALLOC;
  }
  if ((NULL != pcPeerID) && ('\0' != pcPeerID[0]))
  {
    (void)sync__cursor_upsert_db(pstDb, pcPeerID, g_stSync.u64LocalSeq, 0, i64NowMs);
  }
  *ppcRespJson = pcBuf;
  return DM_OK;
}

/* ========================================================================== */
/* 算法 C：60s SHA-256 摘要对账与 BF-258 双重防误删（全事务包裹）             */
/* ========================================================================== */

static int sync__cmp_uid_ptr(const void *pvA, const void *pvB)
{
  const char *const *ppcA = (const char *const *)pvA;
  const char *const *ppcB = (const char *const *)pvB;
  return strcmp(*ppcA, *ppcB);
}

#define BF_SYNC_RECONCILE_BSEARCH_THRESHOLD 64u
#define BF_SYNC_DIGEST_FRAME_LIMIT (BF_CHAN_MAX_FRAME_SYNC - 256u)

typedef struct bf__sync_uid_list
{
  char *pcPool;
  const char **ppcUids;
  uint32 u32Cnt;
  bool_t bSorted;
} bf__sync_uid_list_st;

static void sync__uid_list_free(dm_io bf__sync_uid_list_st *pstList)
{
  if (NULL == pstList)
  {
    return;
  }
  if (NULL != pstList->ppcUids)
  {
    dm_free_tag(pstList->ppcUids);
  }
  if (NULL != pstList->pcPool)
  {
    dm_free_tag(pstList->pcPool);
  }
  memset(pstList, 0, sizeof(*pstList));
}

static int sync__uid_list_parse(dm_in const char *pcArrJson, dm_out bf__sync_uid_list_st *pstOut)
{
  size_t uLen = 0u;
  size_t uP = 0u;
  size_t uPoolOff = 0u;
  uint32 u32Cap = 0u;

  memset(pstOut, 0, sizeof(*pstOut));
  if (NULL == pcArrJson)
  {
    return DM_OK;
  }
  uLen = strlen(pcArrJson);
  uP = sync__skip_ws(pcArrJson, 0u, uLen);
  if ((uP >= uLen) || ('[' != pcArrJson[uP]))
  {
    return DM_OK;
  }
  pstOut->pcPool = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pstOut->pcPool)
  {
    return DM_ALLOC;
  }
  uP++;
  while (uP < uLen)
  {
    size_t uEnd = 0u;
    size_t uDecLen = 0u;

    uP = sync__skip_ws(pcArrJson, uP, uLen);
    if ((uP >= uLen) || (']' == pcArrJson[uP]) || !sync__scan_json_str(pcArrJson, uLen, uP, &uEnd))
    {
      break;
    }
    if (pstOut->u32Cnt >= u32Cap)
    {
      uint32 u32NewCap = (0u == u32Cap) ? 64u : (u32Cap * 2u);
      const char **ppcNew =
          (NULL == pstOut->ppcUids)
              ? (const char **)dm_malloc_tag((size_t)u32NewCap * sizeof(char *),
                                             DM_MEM_TAG_SCENARIO)
              : (const char **)dm_realloc_tag(pstOut->ppcUids, (size_t)u32NewCap * sizeof(char *));
      if (NULL == ppcNew)
      {
        sync__uid_list_free(pstOut);
        return DM_ALLOC;
      }
      pstOut->ppcUids = ppcNew;
      u32Cap = u32NewCap;
    }
    if (!sync__json_unescape_str(pcArrJson + uP + 1u, (uEnd - uP) - 2u, pstOut->pcPool + uPoolOff,
                                 (uLen + 1u) - uPoolOff, &uDecLen))
    {
      sync__uid_list_free(pstOut);
      return DM_JSON_SYNTAX;
    }
    pstOut->ppcUids[pstOut->u32Cnt++] = pstOut->pcPool + uPoolOff;
    uPoolOff += uDecLen + 1u;
    uP = sync__skip_ws(pcArrJson, uEnd, uLen);
    if ((uP < uLen) && (',' == pcArrJson[uP]))
    {
      uP++;
    }
  }
  return DM_OK;
}

static void sync__uid_list_sort(dm_io bf__sync_uid_list_st *pstList)
{
  if ((NULL != pstList) && (pstList->u32Cnt > 1u) && (NULL != pstList->ppcUids))
  {
    qsort(pstList->ppcUids, pstList->u32Cnt, sizeof(const char *), sync__cmp_uid_ptr);
  }
  if (NULL != pstList)
  {
    pstList->bSorted = DM_TRUE;
  }
}

static bool_t sync__uid_list_contains(dm_in const bf__sync_uid_list_st *pstList,
                                      dm_in const char *pcUid)
{
  uint32 u32I = 0u;
  if ((NULL == pstList) || (0u == pstList->u32Cnt) || (NULL == pstList->ppcUids) || (NULL == pcUid))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == pstList->bSorted)
  {
    const char *pcKey = pcUid;
    return (NULL != bsearch(&pcKey, pstList->ppcUids, pstList->u32Cnt, sizeof(const char *),
                            sync__cmp_uid_ptr))
               ? DM_TRUE
               : DM_FALSE;
  }
  for (u32I = 0u; u32I < pstList->u32Cnt; u32I++)
  {
    if (0 == strcmp(pstList->ppcUids[u32I], pcUid))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

/* 统一 Extra 实体删除路径：所有删除分支均先清级联子实体 sync_entity_hash 再删本实体 */
static int sync__reconcile_delete_extra_db(dm_in dm_db_st *pstDb,
                                           dm_in const bf__sync_entity_st *pstEnt,
                                           dm_in const char *pcType, dm_in const char *pcUid)
{
  char aacKids[64][96];
  uint32 u32K = 0u;
  uint32 u32KCnt = 0u;
  bool_t bPrevApplying = sync__is_applying_remote();
  int iRc = DM_OK;

  sync__set_applying_remote(DM_TRUE);
  if (NULL != g_stSync.pfChildren)
  {
    u32KCnt = g_stSync.pfChildren(pstDb, pcType, pcUid, aacKids, 64u, g_stSync.pvGuardUser);
    for (u32K = 0u; u32K < u32KCnt; u32K++)
    {
      iRc = sync__hash_delete_db(pstDb, NULL, aacKids[u32K]);
      if (DM_OK != iRc)
      {
        sync__set_applying_remote(bPrevApplying);
        return iRc;
      }
      g_stSync.stStats.u64Bf258CascadeCleaned++;
    }
  }
  iRc = sync__hash_delete_db(pstDb, pcType, pcUid);
  if ((DM_OK == iRc) && (NULL != pstEnt->stReg.pfDelete))
  {
    iRc = pstEnt->stReg.pfDelete(pstDb, pcUid, pstEnt->stReg.pvCtx);
  }
  sync__set_applying_remote(bPrevApplying);
  return iRc;
}

static int sync__reconcile_handle_extra_db(dm_in dm_db_st *pstDb,
                                           dm_in const bf__sync_entity_st *pstEnt,
                                           dm_in const char *pcType, dm_in const char *pcUid,
                                           dm_in int64 i64Now, dm_in bool_t bPrimaryEmpty,
                                           dm_io uint32 *pu32Missing, dm_io uint32 *pu32Deleted,
                                           dm_io uint32 *pu32Protected,
                                           dm_io uint32 *pu32EmptyBlocked)
{
  bool_t bInTomb = DM_FALSE;
  bool_t bInHash = DM_FALSE;
  char acHash[DM_SHA256_HEX_SIZE];
  int64 i64Created = 0;
  int iRc = DM_OK;

  if (DM_FALSE == sync__proj_gate_allow_db(pstDb, pstEnt, pcUid, NULL))
  {
    return DM_OK;
  }
  (void)sync__tombstone_exists_db(pstDb, pcType, pcUid, &bInTomb);
  (void)sync__hash_get_db(pstDb, pcType, pcUid, acHash, &bInHash);
  if (DM_TRUE == bInTomb)
  {
    iRc = sync__reconcile_delete_extra_db(pstDb, pstEnt, pcType, pcUid);
    if (DM_OK == iRc)
    {
      (*pu32Deleted)++;
    }
    return iRc;
  }

  if (DM_TRUE == bPrimaryEmpty)
  {
    if ((NULL == pstEnt->stReg.pfDelete) && (DM_FALSE == pstEnt->stReg.bPrimaryAuthoritative))
    {
      bool_t bPrev = sync__is_applying_remote();
      (void)sync__hash_delete_db(pstDb, pcType, pcUid);
      sync__set_applying_remote(DM_FALSE);
      (void)sync__dirty_enqueue_from_db(pcType, pcUid, DM_FALSE, NULL);
      sync__set_applying_remote(bPrev);
      (*pu32Protected)++;
      return DM_OK;
    }
    if (DM_FALSE == bInHash)
    {
      i64Created = (NULL != g_stSync.pfCreatedMs)
                       ? g_stSync.pfCreatedMs(pstDb, pcType, pcUid, g_stSync.pvGuardUser)
                       : 0;
      if ((i64Created > 0) && ((i64Now - i64Created) < BF_SYNC_BF258_GUARD_MS))
      {
        bool_t bPrev = sync__is_applying_remote();
        sync__set_applying_remote(DM_FALSE);
        (void)sync__dirty_enqueue_from_db(pcType, pcUid, DM_FALSE, NULL);
        sync__set_applying_remote(bPrev);
        g_stSync.stStats.u64Bf258Protected++;
        (*pu32Protected)++;
        return DM_OK;
      }
    }
    *pu32Missing = 1u;
    (*pu32Protected)++;
    (*pu32EmptyBlocked)++;
    g_stSync.stStats.u64EmptyDigestBlocked++;
    return DM_OK;
  }

  if (DM_TRUE == bInHash)
  {
    iRc = sync__reconcile_delete_extra_db(pstDb, pstEnt, pcType, pcUid);
    if (DM_OK == iRc)
    {
      (*pu32Deleted)++;
    }
    return iRc;
  }

  i64Created = (NULL != g_stSync.pfCreatedMs)
                   ? g_stSync.pfCreatedMs(pstDb, pcType, pcUid, g_stSync.pvGuardUser)
                   : 0;
  if ((i64Created > 0) && ((i64Now - i64Created) < BF_SYNC_BF258_GUARD_MS))
  {
    /* 严禁在 DB 线程调用 dm_timer_start：仅持锁入队并唤醒主循环武装定时器 */
    bool_t bPrev = sync__is_applying_remote();
    sync__set_applying_remote(DM_FALSE);
    (void)sync__dirty_enqueue_from_db(pcType, pcUid, DM_FALSE, NULL);
    sync__set_applying_remote(bPrev);
    g_stSync.stStats.u64Bf258Protected++;
    (*pu32Protected)++;
    return DM_OK;
  }

  iRc = sync__reconcile_delete_extra_db(pstDb, pstEnt, pcType, pcUid);
  if (DM_OK == iRc)
  {
    (*pu32Deleted)++;
  }
  return iRc;
}

static int sync__reconcile_diff_full_db(dm_in dm_db_st *pstDb,
                                        dm_in const bf__sync_entity_st *pstEnt,
                                        dm_in const bf_sync_digest_st *pstPrimary,
                                        dm_in const bf_sync_digest_st *pstLocal, dm_in int64 i64Now,
                                        dm_io uint32 *pu32Missing, dm_io uint32 *pu32Deleted,
                                        dm_io uint32 *pu32Protected)
{
  bf__sync_uid_list_st stPrim;
  bf__sync_uid_list_st stLoc;
  bool_t bPrimaryEmpty = (0u == pstPrimary->u32LiveCount) ? DM_TRUE : DM_FALSE;
  uint32 u32EmptyBlocked = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  memset(&stPrim, 0, sizeof(stPrim));
  memset(&stLoc, 0, sizeof(stLoc));
  iRc = sync__uid_list_parse(pstPrimary->pcLiveUidsJson, &stPrim);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  /* 截断/不完整防御：live_uids 为空或条数与 live_count 不一致时硬禁止 Extra 删除 */
  if ((pstPrimary->u32LiveCount > 0u) &&
      ((0u == stPrim.u32Cnt) || (stPrim.u32Cnt != pstPrimary->u32LiveCount)))
  {
    sync__uid_list_free(&stPrim);
    *pu32Missing = 1u;
    return DM_OK;
  }
  iRc = sync__uid_list_parse(pstLocal->pcLiveUidsJson, &stLoc);
  if (DM_OK != iRc)
  {
    sync__uid_list_free(&stPrim);
    return iRc;
  }
  if ((stPrim.u32Cnt > BF_SYNC_RECONCILE_BSEARCH_THRESHOLD) ||
      (stLoc.u32Cnt > BF_SYNC_RECONCILE_BSEARCH_THRESHOLD))
  {
    sync__uid_list_sort(&stPrim);
    sync__uid_list_sort(&stLoc);
  }
  for (u32I = 0u; u32I < stPrim.u32Cnt; u32I++)
  {
    if (DM_FALSE == sync__uid_list_contains(&stLoc, stPrim.ppcUids[u32I]))
    {
      (*pu32Missing)++;
    }
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < stLoc.u32Cnt); u32I++)
  {
    if (DM_FALSE == sync__uid_list_contains(&stPrim, stLoc.ppcUids[u32I]))
    {
      iRc = sync__reconcile_handle_extra_db(pstDb, pstEnt, pstPrimary->acEntityType,
                                            stLoc.ppcUids[u32I], i64Now, bPrimaryEmpty, pu32Missing,
                                            pu32Deleted, pu32Protected, &u32EmptyBlocked);
    }
  }
  if (u32EmptyBlocked > 0u)
  {
    BF_DFX_WARN_RL(&g_stReconcileEmptyDelRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "RECONCILE_EMPTY_DEL_BLOCKED"}), "count=%u entity=%s",
                   (unsigned)u32EmptyBlocked, pstPrimary->acEntityType);
  }
  sync__uid_list_free(&stLoc);
  sync__uid_list_free(&stPrim);
  return iRc;
}

int sync_reconcile_apply_digest_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID,
                                   dm_in const bf_sync_digest_st *pstPrimaryDigest,
                                   dm_out uint32 *pu32MissingCnt, dm_out uint32 *pu32DeletedCnt,
                                   dm_out uint32 *pu32ProtectedCnt)
{
  bf__sync_entity_st *pstEnt = NULL;
  bf_sync_digest_st stLocal;
  int64 i64Now = sync__now_ms();
  uint32 u32Missing = 0u;
  uint32 u32Deleted = 0u;
  uint32 u32Protected = 0u;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstPrimaryDigest))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == g_stSync.bIsPrimary)
  {
    g_stSync.stStats.u64DigestRejected++;
    static bf_dfx_rl_bucket_st s_stDigOnPrimRl;
    BF_DFX_WARN_RL(&s_stDigOnPrimRl, 60000u, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "DIGEST_REJECT_ON_PRIMARY", .i32Rc = DM_PERM}),
                   "peer=%s entity=%s", (NULL != pcPeerID) ? pcPeerID : "",
                   pstPrimaryDigest->acEntityType);
    return DM_PERM;
  }
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]) || ('\0' == g_stSync.acPrimaryDevID[0]) ||
      (0 != strcmp(pcPeerID, g_stSync.acPrimaryDevID)))
  {
    g_stSync.stStats.u64DigestRejected++;
    static bf_dfx_rl_bucket_st s_stDigNonPrimRl;
    BF_DFX_WARN_RL(&s_stDigNonPrimRl, 60000u, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "DIGEST_REJECT_NON_PRIMARY", .i32Rc = DM_PERM}),
                   "peer=%s expected=%s entity=%s", (NULL != pcPeerID) ? pcPeerID : "",
                   g_stSync.acPrimaryDevID, pstPrimaryDigest->acEntityType);
    return DM_PERM;
  }
  if ((pstPrimaryDigest->u64Epoch > 0u) && (pstPrimaryDigest->u64Epoch < g_stSync.u64ClusterEpoch))
  {
    g_stSync.stStats.u64StaleEpochRejected++;
    g_stSync.stStats.u64DigestRejected++;
    static bf_dfx_rl_bucket_st s_stDigStaleRl;
    BF_DFX_WARN_RL(
        &s_stDigStaleRl, 60000u, 3u,
        (&(bf_dfx_ctx_st){.pcOp = "DIGEST_REJECT_STALE_EPOCH", .i32Rc = BF_CLUSTER_E_STALE_EPOCH}),
        "peer=%s entity=%s epoch=%llu local=%llu", pcPeerID, pstPrimaryDigest->acEntityType,
        (unsigned long long)pstPrimaryDigest->u64Epoch,
        (unsigned long long)g_stSync.u64ClusterEpoch);
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  pstEnt = sync__find_entity(pstPrimaryDigest->acEntityType);
  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfDigest))
  {
    return BF_SYNC_E_ENTITY_UNREG;
  }

  memset(&stLocal, 0, sizeof(stLocal));
  iRc = pstEnt->stReg.pfDigest(pstDb, &stLocal, pstEnt->stReg.pvCtx);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* 全程包裹在单事务内：Extra 删表 + 子哈希清理 + cursor 更新严格原子化 */
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    if (NULL != stLocal.pcLiveUidsJson)
    {
      dm_free_tag(stLocal.pcLiveUidsJson);
    }
    return iRc;
  }

  if ((stLocal.u32LiveCount != pstPrimaryDigest->u32LiveCount) ||
      (0 != strcmp(stLocal.acSha256Hex, pstPrimaryDigest->acSha256Hex)))
  {
    if ((DM_TRUE == pstPrimaryDigest->bTruncated) ||
        ((pstPrimaryDigest->u32LiveCount > 0u) && (NULL == pstPrimaryDigest->pcLiveUidsJson)))
    {
      /* 截断摘要硬禁止执行 Extra 删除，仅置 u32Missing=1 触发增量与墓碑补齐 */
      u32Missing = 1u;
    }
    else
    {
      iRc = sync__reconcile_diff_full_db(pstDb, pstEnt, pstPrimaryDigest, &stLocal, i64Now,
                                         &u32Missing, &u32Deleted, &u32Protected);
      if ((DM_OK == iRc) && (0u == u32Missing) && (0u == u32Deleted) && (0u == u32Protected) &&
          (0 != strcmp(stLocal.acSha256Hex, pstPrimaryDigest->acSha256Hex)))
      {
        /* BF-847 Pillar 3: UID 集合一致但状态摘要（exec_device_id/bind_epoch）漂移，触发补拉 */
        u32Missing = 1u;
      }
    }
  }

  if ((DM_OK == iRc) && (NULL != pcPeerID) && ('\0' != pcPeerID[0]))
  {
    iRc = sync__cursor_upsert_db(pstDb, pcPeerID, 0u, i64Now, i64Now);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }

  if (NULL != stLocal.pcLiveUidsJson)
  {
    dm_free_tag(stLocal.pcLiveUidsJson);
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (NULL != pu32MissingCnt)
  {
    *pu32MissingCnt = u32Missing;
  }
  if (NULL != pu32DeletedCnt)
  {
    *pu32DeletedCnt = u32Deleted;
  }
  if (NULL != pu32ProtectedCnt)
  {
    *pu32ProtectedCnt = u32Protected;
  }
  return DM_OK;
}

static bf__sync_tx_frame_st *
sync__reconcile_build_digest_frame(dm_in const bf_sync_digest_st *pstDig)
{
  const char *pcUids = (NULL != pstDig->pcLiveUidsJson) ? pstDig->pcLiveUidsJson : "[]";
  size_t uUidsLen = strlen(pcUids);
  char acHead[320];
  int iHL = 0;

  iHL = snprintf(acHead, sizeof(acHead),
                 "{\"type\":\"digest\",\"epoch\":%llu,\"entity_type\":\"%s\","
                 "\"sha256_hex\":\"%s\",\"live_count\":%u,\"truncated\":false,\"live_uids\":",
                 (unsigned long long)g_stSync.u64ClusterEpoch, pstDig->acEntityType,
                 pstDig->acSha256Hex, (unsigned)pstDig->u32LiveCount);
  if ((iHL <= 0) || ((size_t)iHL >= sizeof(acHead)))
  {
    return NULL;
  }
  if ((DM_TRUE == pstDig->bTruncated) ||
      (((size_t)iHL + uUidsLen + 1u) > BF_SYNC_DIGEST_FRAME_LIMIT))
  {
    char acCompact[352];
    int iCL =
        snprintf(acCompact, sizeof(acCompact),
                 "{\"type\":\"digest\",\"epoch\":%llu,\"entity_type\":\"%s\","
                 "\"sha256_hex\":\"%s\",\"live_count\":%u,\"truncated\":true,\"live_uids\":[]}",
                 (unsigned long long)g_stSync.u64ClusterEpoch, pstDig->acEntityType,
                 pstDig->acSha256Hex, (unsigned)pstDig->u32LiveCount);
    if ((iCL <= 0) || ((size_t)iCL >= sizeof(acCompact)))
    {
      return NULL;
    }
    return sync__tx_frame_new(NULL, BF_SYNC_OP_DIGEST, (uint32)g_stSync.u64LocalSeq, acCompact,
                              (uint32)iCL, DM_FALSE);
  }
  {
    size_t uCap = (size_t)iHL + uUidsLen + 2u;
    size_t uLen = 0u;
    char *pcEnv = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
    bf__sync_tx_frame_st *pstNode = NULL;
    if (NULL == pcEnv)
    {
      return NULL;
    }
    pcEnv[0] = '\0';
    if (sync__buf_append(&pcEnv, &uLen, &uCap, acHead, (size_t)iHL) &&
        sync__buf_append(&pcEnv, &uLen, &uCap, pcUids, uUidsLen) &&
        sync__buf_append(&pcEnv, &uLen, &uCap, "}", 1u))
    {
      pstNode = sync__tx_frame_new(NULL, BF_SYNC_OP_DIGEST, (uint32)g_stSync.u64LocalSeq, pcEnv,
                                   (uint32)uLen, DM_FALSE);
    }
    dm_free_tag(pcEnv);
    return pstNode;
  }
}

static int sync__reconcile_step_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser);

int sync__reconcile_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  uint32 u32I = 0u;
  bf__sync_tx_frame_st *pstHead = NULL;
  bf__sync_tx_frame_st *pstTail = NULL;

  if (NULL != pvUser)
  {
    return sync__reconcile_step_db_job(pstDb, pvUser);
  }
  if (NULL == pstDb)
  {
    return DM_INVALID;
  }
  if (DM_TRUE != g_stSync.bIsPrimary)
  {
    return DM_OK;
  }
  for (u32I = 0u; u32I < BF_SYNC_ENTITY_MAX; u32I++)
  {
    bf_sync_digest_st stDig;
    bf__sync_tx_frame_st *pstNode = NULL;

    if ((DM_TRUE != g_stSync.astEntities[u32I].bUsed) ||
        (NULL == g_stSync.astEntities[u32I].stReg.pfDigest))
    {
      continue;
    }
    memset(&stDig, 0, sizeof(stDig));
    if (DM_OK != g_stSync.astEntities[u32I].stReg.pfDigest(pstDb, &stDig,
                                                           g_stSync.astEntities[u32I].stReg.pvCtx))
    {
      continue;
    }
    pstNode = sync__reconcile_build_digest_frame(&stDig);
    if (NULL != pstNode)
    {
      if (NULL == pstTail)
      {
        pstHead = pstNode;
        pstTail = pstNode;
      }
      else
      {
        pstTail->pstNext = pstNode;
        pstTail = pstNode;
      }
    }
    if (NULL != stDig.pcLiveUidsJson)
    {
      dm_free_tag(stDig.pcLiveUidsJson);
    }
  }

  /* 严禁 DB 线程直接发包：交由主循环异步回调统一调用 peer_send_chan */
  if (NULL != pstHead)
  {
    sync__tx_queue_append_and_wake(pstHead, pstTail);
  }
  return DM_OK;
}

typedef struct sync__rec_pace_state
{
  bool_t bActive;
  bool_t bDeferred;
  bool_t bPendingRerun;
  uint64 u64Gen;
  uint32 u32EntIdx;
  uint32 u32DoneEnts;
  uint64 u64StartMonoMs;
  int64 i64MaxStepMs;
  char acReason[32];
} sync__rec_pace_state_st;

typedef struct sync__rec_step_job
{
  uint64 u64Gen;
  uint32 u32EntIdx;
  uint64 u64StepStartMonoMs;
  uint32 u32LiveCount;
  char acEntityType[BF_SYNC_TYPE_CAP];
} sync__rec_step_job_st;

static sync__rec_pace_state_st g_stRecPace;
static bf_dfx_rl_bucket_st g_stRecDoneRlBkt;

static int sync__reconcile_submit_next(void);

static uint32 sync__rec_find_next_ent(dm_in uint32 u32From)
{
  for (uint32 u32I = u32From; u32I < BF_SYNC_ENTITY_MAX; u32I++)
  {
    if ((DM_TRUE == g_stSync.astEntities[u32I].bUsed) &&
        (NULL != g_stSync.astEntities[u32I].stReg.pfDigest))
      return u32I;
  }
  return BF_SYNC_ENTITY_MAX;
}

void sync__reconcile_pace_reset(void)
{
  uint64 u64Next = g_stRecPace.u64Gen + 1u;
  memset(&g_stRecPace, 0, sizeof(g_stRecPace));
  g_stRecPace.u64Gen = u64Next;
}

static int sync__reconcile_step_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sync__rec_step_job_st *pstJ = (sync__rec_step_job_st *)pvUser;
  bf__sync_entity_st stEntCopy;
  bf_sync_digest_st stDig;
  int iDigRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJ) || (DM_TRUE != g_stSync.bInited) ||
      (DM_TRUE != g_stSync.bIsPrimary) || (pstJ->u64Gen != g_stRecPace.u64Gen) ||
      (pstJ->u32EntIdx >= BF_SYNC_ENTITY_MAX))
    return DM_OK;
  stEntCopy = g_stSync.astEntities[pstJ->u32EntIdx];
  if ((DM_TRUE != stEntCopy.bUsed) || (NULL == stEntCopy.stReg.pfDigest))
    return DM_OK;
  bf_str_copy(pstJ->acEntityType, sizeof(pstJ->acEntityType), stEntCopy.acType);
  memset(&stDig, 0, sizeof(stDig));
  iDigRc = stEntCopy.stReg.pfDigest(pstDb, &stDig, stEntCopy.stReg.pvCtx);
  if (DM_OK == iDigRc)
  {
    pstJ->u32LiveCount = stDig.u32LiveCount;
    if ((DM_TRUE == g_stSync.bInited) && (DM_TRUE == g_stSync.bIsPrimary) &&
        (pstJ->u64Gen == g_stRecPace.u64Gen))
    {
      bf__sync_tx_frame_st *pstNode = sync__reconcile_build_digest_frame(&stDig);
      if (NULL != pstNode)
        sync__tx_queue_append_and_wake(pstNode, pstNode);
    }
  }
  if (NULL != stDig.pcLiveUidsJson)
    dm_free_tag(stDig.pcLiveUidsJson);
  return DM_OK;
}

static void sync__reconcile_step_db_done(dm_in int iRc, dm_io void *pvUser)
{
  sync__rec_step_job_st *pstJ = (sync__rec_step_job_st *)pvUser;
  uint64 u64Now = 0u;
  int64 i64StepMs = 0;

  (void)iRc;
  if (NULL == pstJ)
    return;
  if (DM_TRUE == g_stSync.bInited)
    sync_drain_main_pending();
  if ((DM_TRUE != g_stSync.bInited) || (DM_TRUE != g_stSync.bIsPrimary) ||
      (DM_TRUE != g_stRecPace.bActive) || (pstJ->u64Gen != g_stRecPace.u64Gen))
  {
    if ((DM_TRUE == g_stRecPace.bActive) && (pstJ->u64Gen == g_stRecPace.u64Gen))
      sync__reconcile_pace_reset();
    dm_free_tag(pstJ);
    return;
  }
  u64Now = (uint64)bf_now_mono_ms();
  i64StepMs = (u64Now >= pstJ->u64StepStartMonoMs) ? (int64)(u64Now - pstJ->u64StepStartMonoMs) : 0;
  if (i64StepMs > g_stRecPace.i64MaxStepMs)
    g_stRecPace.i64MaxStepMs = i64StepMs;
  sync__pace_log_slow("reconcile_step", pstJ->acEntityType, pstJ->u32LiveCount, i64StepMs);
  g_stRecPace.u32DoneEnts++;
  g_stRecPace.u32EntIdx = pstJ->u32EntIdx + 1u;
  dm_free_tag(pstJ);
  if (sync__rec_find_next_ent(g_stRecPace.u32EntIdx) < BF_SYNC_ENTITY_MAX)
  {
    uint32 u32Delay = sync__pace_delay_ms(NULL);
    if (u32Delay > 0u)
    {
      g_stRecPace.bDeferred = DM_TRUE;
      sync__pace_arm_timer(u32Delay);
      return;
    }
  }
  (void)sync__reconcile_submit_next();
}

static int sync__reconcile_submit_next(void)
{
  uint32 u32Idx = sync__rec_find_next_ent(g_stRecPace.u32EntIdx);
  sync__rec_step_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (u32Idx >= BF_SYNC_ENTITY_MAX)
  {
    uint64 u64Now = (uint64)bf_now_mono_ms();
    int64 i64TotalMs =
        (u64Now >= g_stRecPace.u64StartMonoMs) ? (int64)(u64Now - g_stRecPace.u64StartMonoMs) : 0;
    bf_dfx_ctx_st stDfx = {.pcOp = "SYNC_RECONCILE_DONE", .i32Rc = DM_OK, .i64Ms = i64TotalMs};
    bool_t bRerun = g_stRecPace.bPendingRerun;
    char acReason[32];

    bf_str_copy(acReason, sizeof(acReason), g_stRecPace.acReason);
    BF_DFX_INFO_RL(&g_stRecDoneRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                   "reason=%s entities=%u max_step_ms=%lld", acReason,
                   (unsigned)g_stRecPace.u32DoneEnts, (long long)g_stRecPace.i64MaxStepMs);
    g_stRecPace.bActive = DM_FALSE;
    g_stRecPace.bDeferred = DM_FALSE;
    g_stRecPace.bPendingRerun = DM_FALSE;
    if ((DM_TRUE == bRerun) && (DM_TRUE == g_stSync.bInited) && (DM_TRUE == g_stSync.bIsPrimary))
      return sync_trigger_reconcile(acReason);
    return DM_OK;
  }
  pstJ = (sync__rec_step_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    g_stRecPace.bActive = DM_FALSE;
    g_stRecPace.bDeferred = DM_FALSE;
    return DM_ALLOC;
  }
  g_stRecPace.u32EntIdx = u32Idx;
  pstJ->u64Gen = g_stRecPace.u64Gen;
  pstJ->u32EntIdx = u32Idx;
  pstJ->u64StepStartMonoMs = (uint64)bf_now_mono_ms();
  iRc = dm_db_submit(sync__reconcile_db_job, sync__reconcile_step_db_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    g_stRecPace.bActive = DM_FALSE;
    g_stRecPace.bDeferred = DM_FALSE;
  }
  return iRc;
}

void sync__reconcile_pace_on_timer(void)
{
  if ((DM_TRUE != g_stSync.bInited) || (DM_TRUE != g_stRecPace.bActive) ||
      (DM_TRUE != g_stRecPace.bDeferred))
    return;
  if (DM_TRUE != g_stSync.bIsPrimary)
  {
    sync__reconcile_pace_reset();
    return;
  }
  g_stRecPace.bDeferred = DM_FALSE;
  (void)sync__reconcile_submit_next();
}

int sync_trigger_reconcile(dm_in const char *pcReason)
{
  const char *pcUseReason = (NULL != pcReason) ? pcReason : "manual";
  int iRc = DM_OK;

  if (DM_TRUE != g_stSync.bInited)
    return DM_LINK_ERR_STATE;
  if (DM_TRUE != g_stSync.bIsPrimary)
  {
    BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "RECONCILE_SKIP_FOLLOWER"}), "reason=%s primary=%s",
                 pcUseReason, g_stSync.acPrimaryDevID);
    return DM_OK;
  }
  if (DM_TRUE == g_stRecPace.bActive)
  {
    g_stRecPace.bPendingRerun = DM_TRUE;
    bf_str_copy(g_stRecPace.acReason, sizeof(g_stRecPace.acReason), pcUseReason);
    return DM_OK;
  }
  g_stRecPace.u64Gen++;
  g_stRecPace.bActive = DM_TRUE;
  g_stRecPace.bDeferred = DM_FALSE;
  g_stRecPace.bPendingRerun = DM_FALSE;
  g_stRecPace.u32EntIdx = 0u;
  g_stRecPace.u32DoneEnts = 0u;
  g_stRecPace.u64StartMonoMs = (uint64)bf_now_mono_ms();
  g_stRecPace.i64MaxStepMs = 0;
  bf_str_copy(g_stRecPace.acReason, sizeof(g_stRecPace.acReason), pcUseReason);
  iRc = sync__reconcile_submit_next();
  return (DM_LINK_ERR_STATE == iRc) ? DM_OK : iRc;
}

#define BF_SYNC_DIGEST_PULL_THROTTLE_MS 3000u
#define BF_SYNC_DIGEST_AWAIT_STALE_MS 30000u

typedef struct sync__digest_pull_slot
{
  bool_t bUsed;
  char acPeerID[BF_SYNC_DEV_CAP];
  uint64 u64LastPullMonoMs;
  uint32 u32NoopStreak;
  uint32 u32PullIntervalMs;
  bool_t bAwaitDelta;
  uint32 u32ConsecMissPulls;
  uint64 u64LastMissPullMonoMs;
  char aacMissingEnt[BF_SYNC_ENTITY_MAX][BF_SYNC_TYPE_CAP];
  uint32 u32MissingEntCnt;
} sync__digest_pull_slot_st;

static sync__digest_pull_slot_st g_astDigestPullThrottle[BF_SYNC_PEER_MAX];
static bf_dfx_rl_bucket_st g_stReconcileBackoffRlBkt;

void sync__tr_catchup_reset(void)
{
  uint32 u32I = 0u;

  memset(g_astDigestPullThrottle, 0, sizeof(g_astDigestPullThrottle));
  sync__page_catchup_reset();
  sync__reconcile_pace_reset();
  sync__rx_pace_reset();
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    g_stSync.astPeers[u32I].bOplogInFlight = DM_FALSE;
  }
}

static sync__digest_pull_slot_st *sync__tr_digest_slot_find(dm_in const char *pcPeerID)
{
  uint32 u32I = 0u;

  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    sync__digest_pull_slot_st *pstS = &g_astDigestPullThrottle[u32I];
    if ((DM_TRUE == pstS->bUsed) && (0 == strcmp(pstS->acPeerID, pcPeerID)))
    {
      return pstS;
    }
  }
  return NULL;
}

static uint32 sync__tr_digest_next_interval_ms(dm_in uint32 u32Streak)
{
  if (0u == u32Streak)
  {
    return BF_SYNC_DIGEST_PULL_THROTTLE_MS;
  }
  if (1u == u32Streak)
  {
    return 60000u;
  }
  if (2u == u32Streak)
  {
    return 180000u;
  }
  return 600000u;
}

bool_t sync__tr_digest_pull_allow_at(dm_in const char *pcPeerID, dm_in uint64 u64Now)
{
  uint32 u32I = 0u;
  uint32 u32Free = BF_SYNC_PEER_MAX;

  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    sync__digest_pull_slot_st *pstS = &g_astDigestPullThrottle[u32I];
    if (DM_FALSE == pstS->bUsed)
    {
      if (BF_SYNC_PEER_MAX == u32Free)
      {
        u32Free = u32I;
      }
      continue;
    }
    if (0 == strcmp(pstS->acPeerID, pcPeerID))
    {
      uint32 u32Interval = (pstS->u32PullIntervalMs > 0u) ? pstS->u32PullIntervalMs
                                                          : BF_SYNC_DIGEST_PULL_THROTTLE_MS;
      uint64 u64MissWin =
          ((uint64)u32Interval > 180000u) ? ((uint64)u32Interval + 120000u) : 240000u;
      if ((u64Now >= pstS->u64LastPullMonoMs) &&
          ((u64Now - pstS->u64LastPullMonoMs) < (uint64)u32Interval))
      {
        return DM_FALSE;
      }
      pstS->u64LastPullMonoMs = u64Now;
      pstS->bAwaitDelta = DM_TRUE;
      if ((u64Now >= pstS->u64LastMissPullMonoMs) &&
          ((u64Now - pstS->u64LastMissPullMonoMs) <= u64MissWin))
      {
        if (pstS->u32ConsecMissPulls < 10u)
        {
          pstS->u32ConsecMissPulls++;
        }
      }
      else
      {
        pstS->u32ConsecMissPulls = 1u;
      }
      pstS->u64LastMissPullMonoMs = u64Now;
      return DM_TRUE;
    }
  }
  if (u32Free < BF_SYNC_PEER_MAX)
  {
    memset(&g_astDigestPullThrottle[u32Free], 0, sizeof(g_astDigestPullThrottle[u32Free]));
    g_astDigestPullThrottle[u32Free].bUsed = DM_TRUE;
    bf_str_copy(g_astDigestPullThrottle[u32Free].acPeerID,
                sizeof(g_astDigestPullThrottle[u32Free].acPeerID), pcPeerID);
    g_astDigestPullThrottle[u32Free].u64LastPullMonoMs = u64Now;
    g_astDigestPullThrottle[u32Free].u32NoopStreak = 0u;
    g_astDigestPullThrottle[u32Free].u32PullIntervalMs = BF_SYNC_DIGEST_PULL_THROTTLE_MS;
    g_astDigestPullThrottle[u32Free].bAwaitDelta = DM_TRUE;
    g_astDigestPullThrottle[u32Free].u32ConsecMissPulls = 1u;
    g_astDigestPullThrottle[u32Free].u64LastMissPullMonoMs = u64Now;
  }
  return DM_TRUE;
}

bool_t sync__tr_digest_pull_allow(dm_in const char *pcPeerID)
{
  return sync__tr_digest_pull_allow_at(pcPeerID, (uint64)bf_now_mono_ms());
}

void sync__tr_digest_pull_on_converged(dm_in const char *pcPeerID)
{
  sync__digest_pull_slot_st *pstS = sync__tr_digest_slot_find(pcPeerID);

  if (NULL == pstS)
  {
    return;
  }
  pstS->u32NoopStreak = 0u;
  pstS->u32ConsecMissPulls = 0u;
  pstS->u32PullIntervalMs = BF_SYNC_DIGEST_PULL_THROTTLE_MS;
  pstS->bAwaitDelta = DM_FALSE;
  pstS->u32MissingEntCnt = 0u;
  memset(pstS->aacMissingEnt, 0, sizeof(pstS->aacMissingEnt));
}

void sync__tr_digest_pull_mark_entity_missing(dm_in const char *pcPeerID,
                                              dm_in const char *pcEntityType)
{
  sync__digest_pull_slot_st *pstS = NULL;
  uint32 u32I = 0u;

  if ((NULL == pcEntityType) || ('\0' == pcEntityType[0]))
  {
    return;
  }
  pstS = sync__tr_digest_slot_find(pcPeerID);
  if (NULL == pstS)
  {
    return;
  }
  for (u32I = 0u; u32I < pstS->u32MissingEntCnt; u32I++)
  {
    if (0 == strcmp(pstS->aacMissingEnt[u32I], pcEntityType))
    {
      return;
    }
  }
  if (pstS->u32MissingEntCnt < BF_SYNC_ENTITY_MAX)
  {
    bf_str_copy(pstS->aacMissingEnt[pstS->u32MissingEntCnt], sizeof(pstS->aacMissingEnt[0]),
                pcEntityType);
    pstS->u32MissingEntCnt++;
  }
}

void sync__tr_digest_pull_on_entity_converged_at(dm_in const char *pcPeerID,
                                                 dm_in const char *pcEntityType,
                                                 dm_in uint64 u64Now)
{
  sync__digest_pull_slot_st *pstS = NULL;
  uint32 u32I = 0u;

  if ((NULL == pcEntityType) || ('\0' == pcEntityType[0]))
  {
    return;
  }
  pstS = sync__tr_digest_slot_find(pcPeerID);
  if (NULL == pstS)
  {
    return;
  }
  for (u32I = 0u; u32I < pstS->u32MissingEntCnt; u32I++)
  {
    if (0 == strcmp(pstS->aacMissingEnt[u32I], pcEntityType))
    {
      pstS->u32MissingEntCnt--;
      if (u32I < pstS->u32MissingEntCnt)
      {
        bf_str_copy(pstS->aacMissingEnt[u32I], sizeof(pstS->aacMissingEnt[0]),
                    pstS->aacMissingEnt[pstS->u32MissingEntCnt]);
      }
      pstS->aacMissingEnt[pstS->u32MissingEntCnt][0] = '\0';
      break;
    }
  }
  if (pstS->u32MissingEntCnt > 0u)
  {
    return;
  }
  if (DM_TRUE == pstS->bAwaitDelta)
  {
    if ((u64Now < pstS->u64LastPullMonoMs) ||
        ((u64Now - pstS->u64LastPullMonoMs) < BF_SYNC_DIGEST_AWAIT_STALE_MS))
    {
      return;
    }
  }
  sync__tr_digest_pull_on_converged(pcPeerID);
}

void sync__tr_digest_pull_on_entity_converged(dm_in const char *pcPeerID,
                                              dm_in const char *pcEntityType)
{
  sync__tr_digest_pull_on_entity_converged_at(pcPeerID, pcEntityType, (uint64)bf_now_mono_ms());
}

void sync__tr_digest_pull_on_delta_done(dm_in const char *pcPeerID, dm_in uint32 u32Changed)
{
  sync__digest_pull_slot_st *pstS = sync__tr_digest_slot_find(pcPeerID);

  if ((NULL == pstS) || (DM_FALSE == pstS->bAwaitDelta))
  {
    return;
  }
  pstS->bAwaitDelta = DM_FALSE;
  if (u32Changed > 0u)
  {
    if (pstS->u32ConsecMissPulls < 3u)
    {
      pstS->u32NoopStreak = 0u;
      pstS->u32PullIntervalMs = BF_SYNC_DIGEST_PULL_THROTTLE_MS;
    }
    else
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "RECONCILE_NOOP_BACKOFF", .i32Rc = DM_OK};
      if (pstS->u32NoopStreak < 2u)
      {
        pstS->u32NoopStreak = 2u;
      }
      else if (pstS->u32NoopStreak < 3u)
      {
        pstS->u32NoopStreak++;
      }
      pstS->u32PullIntervalMs = sync__tr_digest_next_interval_ms(pstS->u32NoopStreak);
      stDfx.i64Ms = (int64)pstS->u32PullIntervalMs;
      BF_DFX_WARN_RL(&g_stReconcileBackoffRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                     "peer=%s streak=%u consec=%u changed=%u interval_ms=%u", pcPeerID,
                     (unsigned)pstS->u32NoopStreak, (unsigned)pstS->u32ConsecMissPulls,
                     (unsigned)u32Changed, (unsigned)pstS->u32PullIntervalMs);
    }
  }
  else
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "RECONCILE_NOOP_BACKOFF", .i32Rc = DM_OK};
    pstS->u32ConsecMissPulls = 0u;
    if (pstS->u32NoopStreak < 3u)
    {
      pstS->u32NoopStreak++;
    }
    pstS->u32PullIntervalMs = sync__tr_digest_next_interval_ms(pstS->u32NoopStreak);
    stDfx.i64Ms = (int64)pstS->u32PullIntervalMs;
    BF_DFX_WARN_RL(&g_stReconcileBackoffRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                   "peer=%s streak=%u interval_ms=%u", pcPeerID, (unsigned)pstS->u32NoopStreak,
                   (unsigned)pstS->u32PullIntervalMs);
  }
}

void sync__tr_digest_job_free(dm_io sync__digest_rx_job_st *pstJ)
{
  if (NULL == pstJ)
    return;
  if (NULL != pstJ->stDigest.pcLiveUidsJson)
    dm_free_tag(pstJ->stDigest.pcLiveUidsJson);
  dm_free_tag(pstJ);
}

int sync__tr_digest_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sync__digest_rx_job_st *pstJ = (sync__digest_rx_job_st *)pvUser;
  if ((DM_TRUE != g_stSync.bInited) || (NULL == pstJ))
    return DM_OK;
  (void)sync__cursor_get_db(pstDb, pstJ->acPeerID, &pstJ->i64PrevReconcileMs, NULL);
  return sync_reconcile_apply_digest_db(pstDb, pstJ->acPeerID, &pstJ->stDigest, &pstJ->u32Missing,
                                        &pstJ->u32Deleted, &pstJ->u32Protected);
}

void sync__tr_digest_db_done(dm_in int iRc, dm_io void *pvUser)
{
  sync__digest_rx_job_st *pstJ = (sync__digest_rx_job_st *)pvUser;
  uint64 u64PaceGen = 0u;
  uint64 u64Now = 0u;
  int64 i64Ms = 0;

  if (NULL == pstJ)
    return;
  u64PaceGen = pstJ->u64PaceGen;
  u64Now = (uint64)bf_now_mono_ms();
  i64Ms = (u64Now >= pstJ->u64StartMonoMs) ? (int64)(u64Now - pstJ->u64StartMonoMs) : 0;
  sync__pace_log_slow("digest_apply", pstJ->stDigest.acEntityType, pstJ->stDigest.u32LiveCount,
                      i64Ms);
  if ((DM_OK == iRc) && (DM_TRUE == g_stSync.bInited))
  {
    if (0u == pstJ->u32Missing)
      sync__tr_digest_pull_on_entity_converged(pstJ->acPeerID, pstJ->stDigest.acEntityType);
    else
    {
      bool_t bSendPull = (DM_TRUE == sync__tr_is_running())
                             ? sync__tr_digest_pull_allow(pstJ->acPeerID)
                             : DM_FALSE;
      sync__tr_digest_pull_mark_entity_missing(pstJ->acPeerID, pstJ->stDigest.acEntityType);
      if (DM_TRUE == bSendPull)
      {
        int64 i64Since = sync__cursor_since_ms(pstJ->i64PrevReconcileMs, sync__now_ms());
        sync__tr_send_oplog_req(pstJ->acPeerID, i64Since);
      }
    }
  }
  sync__tr_digest_job_free(pstJ);
  if (DM_TRUE == g_stSync.bInited)
    sync_drain_main_pending();
  sync__rx_pace_on_digest_done(u64PaceGen);
}

static uint32 sync__count_json_str_array(dm_in const char *pcArr, dm_in size_t uLen)
{
  size_t uP = sync__skip_ws(pcArr, 0u, uLen);
  uint32 u32Cnt = 0u;

  if ((uP >= uLen) || ('[' != pcArr[uP]))
  {
    return 0u;
  }
  uP++;
  while (uP < uLen)
  {
    size_t uEnd = 0u;
    uP = sync__skip_ws(pcArr, uP, uLen);
    if ((uP >= uLen) || (']' == pcArr[uP]) || !sync__scan_json_str(pcArr, uLen, uP, &uEnd))
    {
      break;
    }
    u32Cnt++;
    uP = sync__skip_ws(pcArr, uEnd, uLen);
    if ((uP < uLen) && (',' == pcArr[uP]))
    {
      uP++;
    }
  }
  return u32Cnt;
}

void sync__tr_submit_digest_rx(dm_in const char *pcPeerID, dm_in const char *pcPayload,
                               dm_in uint32 u32Len)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  sync__digest_rx_job_st *pstJ = NULL;
  size_t uArrS = 0u;
  size_t uArrE = 0u;
  uint32 u32ActualCnt = 0u;
  uint64 u64Epoch = 0u;
  bool_t bHasArr = DM_FALSE;
  bool_t bTruncated = DM_FALSE;

  if ((DM_TRUE == g_stSync.bIsPrimary) || (NULL == pcPeerID) || ('\0' == pcPeerID[0]) ||
      ('\0' == g_stSync.acPrimaryDevID[0]) || (0 != strcmp(pcPeerID, g_stSync.acPrimaryDevID)))
  {
    g_stSync.stStats.u64DigestRejected++;
    static bf_dfx_rl_bucket_st s_stDigRxRoleRl;
    BF_DFX_WARN_RL(&s_stDigRxRoleRl, 60000u, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "DIGEST_RX_REJECT_ROLE", .i32Rc = DM_PERM}),
                   "peer=%s is_primary=%d expected_primary=%s", (NULL != pcPeerID) ? pcPeerID : "",
                   (int)g_stSync.bIsPrimary, g_stSync.acPrimaryDevID);
    return;
  }
  pstDoc = dm_json_read(pcPayload, (size_t)u32Len, BF_SYNC_FRAME_MAX, &iErr);
  if (NULL == pstDoc)
  {
    return;
  }
  pstR = dm_json_doc_root(pstDoc);
  u64Epoch = dm_json_u64(pstR, "/epoch", 0u);
  if ((0u == u64Epoch) || (u64Epoch < g_stSync.u64ClusterEpoch))
  {
    g_stSync.stStats.u64StaleEpochRejected++;
    g_stSync.stStats.u64DigestRejected++;
    static bf_dfx_rl_bucket_st s_stDigRxStaleRl;
    BF_DFX_WARN_RL(
        &s_stDigRxStaleRl, 60000u, 3u,
        (&(bf_dfx_ctx_st){.pcOp = "DIGEST_RX_STALE_EPOCH", .i32Rc = BF_CLUSTER_E_STALE_EPOCH}),
        "peer=%s epoch=%llu local=%llu", pcPeerID, (unsigned long long)u64Epoch,
        (unsigned long long)g_stSync.u64ClusterEpoch);
    dm_json_doc_free(pstDoc);
    return;
  }
  pstJ = (sync__digest_rx_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    dm_json_doc_free(pstDoc);
    return;
  }
  bf_str_copy(pstJ->acPeerID, sizeof(pstJ->acPeerID), pcPeerID);
  bf_str_copy(pstJ->stDigest.acEntityType, sizeof(pstJ->stDigest.acEntityType),
              dm_json_str(pstR, "/entity_type", ""));
  bf_str_copy(pstJ->stDigest.acSha256Hex, sizeof(pstJ->stDigest.acSha256Hex),
              dm_json_str(pstR, "/sha256_hex", ""));
  pstJ->stDigest.u32LiveCount = (uint32)dm_json_u64(pstR, "/live_count", 0u);
  pstJ->stDigest.u64Epoch = u64Epoch;
  bTruncated = dm_json_bool(pstR, "/truncated", DM_FALSE);
  dm_json_doc_free(pstDoc);

  bHasArr = sync__extract_field_raw(pcPayload, (size_t)u32Len, "live_uids", &uArrS, &uArrE);
  if (DM_TRUE == bHasArr)
  {
    u32ActualCnt = sync__count_json_str_array(pcPayload + uArrS, uArrE - uArrS);
  }

  /* 严禁再用残缺列表重算假哈希：truncated==true 或实收数!=live_count 一律标记 bTruncated */
  if ((DM_TRUE == bTruncated) || (u32ActualCnt != pstJ->stDigest.u32LiveCount) ||
      ('\0' == pstJ->stDigest.acSha256Hex[0]))
  {
    pstJ->stDigest.bTruncated = DM_TRUE;
  }
  else
  {
    size_t uCopyLen = (DM_TRUE == bHasArr) ? (uArrE - uArrS) : 2u;
    const char *pcSrc = (DM_TRUE == bHasArr) ? (pcPayload + uArrS) : "[]";
    pstJ->stDigest.pcLiveUidsJson = (char *)dm_malloc_tag(uCopyLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pstJ->stDigest.pcLiveUidsJson)
    {
      dm_free_tag(pstJ);
      return;
    }
    memcpy(pstJ->stDigest.pcLiveUidsJson, pcSrc, uCopyLen);
    pstJ->stDigest.pcLiveUidsJson[uCopyLen] = '\0';
  }

  pstJ->u64StartMonoMs = (uint64)bf_now_mono_ms();
  sync__rx_pace_enqueue_digest(pstJ);
}
