/**
 ******************************************************************************
 * @file    test_bf695_usage_sync_page.c
 * @brief   P1 BF-695 (#39615 / #39659) acct_usage 游标分页全量集群同步回归单测：
 *          - TC-BF695-01: 120 / 500 / 501 行边界精确性（<=500 全 UID + truncated=false，
 *                         >=501 置 "[]" + truncated=true 且紧凑 digest 帧 < 512B）；
 *          - TC-BF695-02: 3,500 行多日 + 相同 created_ms tie-breaker keyset 分页 7 页 0 漏 0 重；
 *          - TC-BF695-03: Primary(3500行) -> Follower 端到端收敛（场景 A 全新 0 行从库 +
 *                         场景 B 预填最新 500 行缺旧 3,000 行 desktop-win-01/linux-host-01 场景），校验
 *                         COUNT / SUM / SHA-256 100% 一致且下轮 reconcile u32Missing==0；
 *          - TC-BF695-04: 中途断连 / reset / fini 0 UAF / 0B 泄漏。
 ******************************************************************************
 */

#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_common_util.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/usage/bf_svc_usage.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define BF695_TOTAL_ROWS 3500
#define BF695_CAP_MAX 64u

typedef struct bf695_tx_cap
{
  uint32 u32Count;
  char *apcFrames[BF695_CAP_MAX];
  uint32 au32Lens[BF695_CAP_MAX];
} bf695_tx_cap_st;

typedef struct bf695_db_seed_arg
{
  int iPending;
  int iRc;
  int iStartIdx;
  int iEndIdx;
  const char *pcPrefix;
} bf695_db_seed_arg_st;

typedef struct bf695_db_stats
{
  int iPending;
  int iRc;
  int64 i64Count;
  int64 i64In;
  int64 i64Out;
  int64 i64CacheRead;
  double dCost;
  char acSha[65];
  uint32 u32LiveCnt;
  bool_t bTruncated;
  char *pcLiveUids;
} bf695_db_stats_st;

typedef struct bf695_apply_arg
{
  int iPending;
  int iRc;
  const bf695_tx_cap_st *pstCap;
} bf695_apply_arg_st;

typedef struct bf695_rec_arg
{
  int iPending;
  int iRc;
  bf_sync_digest_st stDig;
  uint32 u32Missing;
  uint32 u32Deleted;
  uint32 u32Protected;
} bf695_rec_arg_st;

typedef struct bf695_walk_arg
{
  int iPending;
  int iRc;
  uint32 u32Pages;
  uint32 u32TotalUids;
  uint32 u32Dups;
  uint8 au8Seen[BF695_TOTAL_ROWS];
} bf695_walk_arg_st;

static void pump_until(dm_in const int *piPending, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while ((0 != *piPending) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void tx_cap_free(dm_io bf695_tx_cap_st *pstCap)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstCap->u32Count; u32I++)
  {
    if (NULL != pstCap->apcFrames[u32I])
    {
      dm_free_tag(pstCap->apcFrames[u32I]);
      pstCap->apcFrames[u32I] = NULL;
    }
  }
  pstCap->u32Count = 0u;
}

static int on_peer_tx_cap(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                          dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf695_tx_cap_st *pstCap = (bf695_tx_cap_st *)pvUser;
  dm_frame_head_st stH;
  const uint8 *pu8Body = NULL;
  uint32 u32BodyLen = 0u;

  (void)pcPeerID;
  if ((BF_CHAN_ID_SYNC != u8ChanID) || (NULL == pstCap) || (NULL == pu8Frame) ||
      (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  if (DM_OK != dm_frame_get(pu8Frame, &stH))
  {
    return DM_OK;
  }
  pu8Body = pu8Frame + DM_FRAME_HEAD;
  u32BodyLen = stH.u32Len;
  if ((BF_SYNC_OP_DELTA == stH.u.stNotify.u16TopicID) && (pstCap->u32Count < BF695_CAP_MAX) &&
      (u32BodyLen > 0u) && ((DM_FRAME_HEAD + u32BodyLen) <= u32Len))
  {
    char *pcCopy = (char *)dm_malloc_tag((size_t)u32BodyLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pcCopy)
    {
      memcpy(pcCopy, pu8Body, u32BodyLen);
      pcCopy[u32BodyLen] = '\0';
      pstCap->apcFrames[pstCap->u32Count] = pcCopy;
      pstCap->au32Lens[pstCap->u32Count] = u32BodyLen;
      pstCap->u32Count++;
    }
  }
  return DM_OK;
}

static int seed_rows_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  static const char *const s_apcVendors[3] = {"agy", "codex", "claude"};
  bf695_db_seed_arg_st *pstA = (bf695_db_seed_arg_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;
  int i = 0;

  iRc = dm_db_exec(pstDb, "BEGIN IMMEDIATE;");
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT OR IGNORE INTO acct_usage(turn_id, turn_uid, proj_id, conv_id, bot_id, task_id, "
      "device_id, vendor, model, provider_id, input_tokens, output_tokens, cache_read_tokens, "
      "cache_creation_tokens, reasoning_tokens, cost_usd, ttft_ms, gen_ms, tps, data_source, "
      "created_ms) VALUES(?1, ?2, 1, 1, 1, 0, 'dev-pri', ?3, 'm-695', 0, ?4, 30, 15, 5, 2, "
      "?5, 50, 200, 15.0, 'acp', ?6);",
      &pstS);
  if (DM_OK != iRc)
  {
    (void)dm_db_exec(pstDb, "ROLLBACK;");
    return iRc;
  }
  for (i = pstA->iStartIdx; i < pstA->iEndIdx; i++)
  {
    char acUid[48];
    int iV = i % 3;
    /* Intentionally share created_ms across 5-row clusters (i / 5) spanning 12 days */
    int64 i64Day = (int64)(i * 12) / BF695_TOTAL_ROWS;
    int64 i64Ts = 1796800000000LL + (i64Day * 86400000LL) + ((int64)(i / 5) * 1000LL);
    (void)snprintf(acUid, sizeof(acUid), "%s-%04d", pstA->pcPrefix, i);
    dm_db_reset(pstS);
    (void)dm_db_bind_int64(pstS, 1, (int64)(i + 1));
    (void)dm_db_bind_text(pstS, 2, acUid, -1);
    (void)dm_db_bind_text(pstS, 3, s_apcVendors[iV], -1);
    (void)dm_db_bind_int64(pstS, 4, (int64)(100 + (iV * 50)));
    (void)dm_db_bind_double(pstS, 5, 0.01 * (double)(iV + 1));
    (void)dm_db_bind_int64(pstS, 6, i64Ts);
    iRc = dm_db_step(pstS);
    if (DM_OK != iRc)
    {
      dm_db_finalize(pstS);
      (void)dm_db_exec(pstDb, "ROLLBACK;");
      return iRc;
    }
  }
  dm_db_finalize(pstS);
  return dm_db_exec(pstDb, "COMMIT;");
}

static void seed_rows_done(dm_in int iRc, dm_io void *pvUser)
{
  bf695_db_seed_arg_st *pstA = (bf695_db_seed_arg_st *)pvUser;
  pstA->iRc = iRc;
  pstA->iPending--;
}

static int seed_rows_sync(dm_in const char *pcPrefix, dm_in int iStart, dm_in int iEnd)
{
  bf695_db_seed_arg_st stA;
  memset(&stA, 0, sizeof(stA));
  stA.iPending = 1;
  stA.iStartIdx = iStart;
  stA.iEndIdx = iEnd;
  stA.pcPrefix = pcPrefix;
  if (DM_OK != dm_db_submit(seed_rows_job, seed_rows_done, &stA))
  {
    return DM_FAILD;
  }
  pump_until(&stA.iPending, 10000u);
  return (0 == stA.iPending) ? stA.iRc : DM_TIMEOUT;
}

static int stats_and_digest_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf695_db_stats_st *pstS = (bf695_db_stats_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "SELECT COUNT(*), COALESCE(SUM(input_tokens), 0), "
                   "COALESCE(SUM(output_tokens), 0), COALESCE(SUM(cache_read_tokens), 0), "
                   "COALESCE(SUM(cost_usd), 0.0) FROM acct_usage;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    pstS->i64Count = dm_db_col_int64(pstStmt, 0);
    pstS->i64In = dm_db_col_int64(pstStmt, 1);
    pstS->i64Out = dm_db_col_int64(pstStmt, 2);
    pstS->i64CacheRead = dm_db_col_int64(pstStmt, 3);
    pstS->dCost = dm_db_col_double(pstStmt, 4);
  }
  dm_db_finalize(pstStmt);
  iRc = usage_sync_usage_digest_db(pstDb, pstS->acSha, &pstS->u32LiveCnt, &pstS->pcLiveUids);
  if (DM_OK == iRc)
  {
    pstS->bTruncated = (pstS->u32LiveCnt > BF_USAGE_SYNC_DIGEST_UID_CAP) ? DM_TRUE : DM_FALSE;
  }
  return iRc;
}

static void stats_and_digest_done(dm_in int iRc, dm_io void *pvUser)
{
  bf695_db_stats_st *pstS = (bf695_db_stats_st *)pvUser;
  pstS->iRc = iRc;
  pstS->iPending--;
}

static int query_stats_sync(dm_out bf695_db_stats_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->iPending = 1;
  if (DM_OK != dm_db_submit(stats_and_digest_job, stats_and_digest_done, pstOut))
  {
    return DM_FAILD;
  }
  pump_until(&pstOut->iPending, 10000u);
  return (0 == pstOut->iPending) ? pstOut->iRc : DM_TIMEOUT;
}

static int walk_pages_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf695_walk_arg_st *pstW = (bf695_walk_arg_st *)pvUser;
  bf_usage_sync_page_cursor_st stCur;
  bool_t bHasMore = DM_TRUE;

  memset(&stCur, 0, sizeof(stCur));
  while ((DM_TRUE == bHasMore) && (pstW->u32Pages < 32u))
  {
    char *pcJson = NULL;
    uint32 u32Cnt = 0u;
    bf_usage_sync_page_cursor_st stNext;
    size_t uLen = 0u;
    size_t uP = 0u;
    int iRc = usage_sync_usage_list_page_db(pstDb, &stCur, BF_USAGE_SYNC_PAGE_LIMIT, &pcJson,
                                            &u32Cnt, &stNext, &bHasMore);
    if ((DM_OK != iRc) || (NULL == pcJson))
    {
      if (NULL != pcJson)
      {
        dm_free_tag(pcJson);
      }
      return (DM_OK != iRc) ? iRc : DM_FAILD;
    }
    uLen = strlen(pcJson);
    uP = sync__skip_ws(pcJson, 0u, uLen);
    if ((uP < uLen) && ('[' == pcJson[uP]))
    {
      uP++;
      while (uP < uLen)
      {
        size_t uEnd = 0u;
        size_t uDec = 0u;
        char acUid[BF_SYNC_UID_CAP];
        int iIdx = -1;
        uP = sync__skip_ws(pcJson, uP, uLen);
        if ((uP >= uLen) || (']' == pcJson[uP]) || !sync__scan_json_str(pcJson, uLen, uP, &uEnd))
        {
          break;
        }
        if (sync__json_unescape_str(pcJson + uP + 1u, (uEnd - uP) - 2u, acUid, sizeof(acUid),
                                    &uDec))
        {
          if (0 == strncmp(acUid, "bf695-u-", 8u))
          {
            iIdx = atoi(acUid + 8);
          }
          if ((iIdx >= 0) && (iIdx < BF695_TOTAL_ROWS))
          {
            if (0u != pstW->au8Seen[iIdx])
            {
              pstW->u32Dups++;
            }
            pstW->au8Seen[iIdx] = 1u;
            pstW->u32TotalUids++;
          }
        }
        uP = sync__skip_ws(pcJson, uEnd, uLen);
        if ((uP < uLen) && (',' == pcJson[uP]))
        {
          uP++;
        }
      }
    }
    dm_free_tag(pcJson);
    pstW->u32Pages++;
    stCur = stNext;
  }
  return DM_OK;
}

static void walk_pages_done(dm_in int iRc, dm_io void *pvUser)
{
  bf695_walk_arg_st *pstW = (bf695_walk_arg_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static int apply_frames_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf695_apply_arg_st *pstA = (bf695_apply_arg_st *)pvUser;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < pstA->pstCap->u32Count; u32I++)
  {
    int iRc = sync_apply_delta_frame(pstDb, "dev-pri", pstA->pstCap->apcFrames[u32I],
                                     (size_t)pstA->pstCap->au32Lens[u32I]);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  return DM_OK;
}

static void apply_frames_done(dm_in int iRc, dm_io void *pvUser)
{
  bf695_apply_arg_st *pstA = (bf695_apply_arg_st *)pvUser;
  pstA->iRc = iRc;
  pstA->iPending--;
}

static int reconcile_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf695_rec_arg_st *pstR = (bf695_rec_arg_st *)pvUser;
  return sync_reconcile_apply_digest_db(pstDb, "dev-pri", &pstR->stDig, &pstR->u32Missing,
                                        &pstR->u32Deleted, &pstR->u32Protected);
}

static void reconcile_done(dm_in int iRc, dm_io void *pvUser)
{
  bf695_rec_arg_st *pstR = (bf695_rec_arg_st *)pvUser;
  pstR->iRc = iRc;
  pstR->iPending--;
}

static int reconcile_sync(dm_in const bf_sync_digest_st *pstDig, dm_out uint32 *pu32Missing,
                          dm_out uint32 *pu32Deleted)
{
  bf695_rec_arg_st stR;
  memset(&stR, 0, sizeof(stR));
  stR.iPending = 1;
  stR.stDig = *pstDig;
  if (DM_OK != dm_db_submit(reconcile_job, reconcile_done, &stR))
  {
    return DM_FAILD;
  }
  pump_until(&stR.iPending, 10000u);
  if ((0 != stR.iPending) || (DM_OK != stR.iRc))
  {
    return (0 == stR.iPending) ? stR.iRc : DM_TIMEOUT;
  }
  *pu32Missing = stR.u32Missing;
  *pu32Deleted = stR.u32Deleted;
  return DM_OK;
}

static void compute_expected_sha(dm_in const char *pcPrefix, dm_in int iCount,
                                 dm_out char acHexOut[65])
{
  dm_sha256_ctx_t stSha;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  int i = 0;

  dm_sha256_init(&stSha);
  for (i = 0; i < iCount; i++)
  {
    char acUid[48];
    int iN = snprintf(acUid, sizeof(acUid), "%s-%04d", pcPrefix, i);
    (void)dm_sha256_update(&stSha, acUid, (size_t)iN);
    (void)dm_sha256_update(&stSha, "\n", 1u);
  }
  dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, acHexOut, 65u);
}

static int test_tc01_boundary_500_vs_501(dm_in const char *pcDir)
{
  char acDb[320];
  bf695_db_stats_st stS;
  char acCompact[352];
  int iCL = 0;

  (void)snprintf(acDb, sizeof(acDb), "%s/tc01.db", pcDir);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_usage_init(NULL));
  dm_set_init_phase(DM_FALSE);

  /* 120 rows <= 500 -> full UIDs, bTruncated=DM_FALSE */
  CHECK(DM_OK == seed_rows_sync("bf695-b", 0, 120));
  CHECK(DM_OK == query_stats_sync(&stS));
  CHECK(120u == stS.u32LiveCnt);
  CHECK(DM_FALSE == stS.bTruncated);
  CHECK((NULL != stS.pcLiveUids) && (NULL != strstr(stS.pcLiveUids, "\"bf695-b-0000\"")) &&
        (NULL != strstr(stS.pcLiveUids, "\"bf695-b-0119\"")));
  dm_free_tag(stS.pcLiveUids);

  /* Exact 500 rows -> STILL full UIDs, bTruncated=DM_FALSE (S3 P2-1 off-by-one guard!) */
  CHECK(DM_OK == seed_rows_sync("bf695-b", 120, 500));
  CHECK(DM_OK == query_stats_sync(&stS));
  CHECK(500u == stS.u32LiveCnt);
  CHECK(DM_FALSE == stS.bTruncated);
  CHECK((NULL != stS.pcLiveUids) && (0 != strcmp(stS.pcLiveUids, "[]")) &&
        (NULL != strstr(stS.pcLiveUids, "\"bf695-b-0000\"")) &&
        (NULL != strstr(stS.pcLiveUids, "\"bf695-b-0499\"")));
  dm_free_tag(stS.pcLiveUids);

  /* 501 rows -> truncated=DM_TRUE, live_uids="[]", compact digest frame < 512 bytes */
  CHECK(DM_OK == seed_rows_sync("bf695-b", 500, 501));
  CHECK(DM_OK == query_stats_sync(&stS));
  CHECK(501u == stS.u32LiveCnt);
  CHECK(DM_TRUE == stS.bTruncated);
  CHECK((NULL != stS.pcLiveUids) && (0 == strcmp(stS.pcLiveUids, "[]")));
  iCL = snprintf(acCompact, sizeof(acCompact),
                 "{\"type\":\"digest\",\"epoch\":1,\"entity_type\":\"acct_usage\","
                 "\"sha256_hex\":\"%s\",\"live_count\":%u,\"truncated\":true,\"live_uids\":[]}",
                 stS.acSha, (unsigned)stS.u32LiveCnt);
  CHECK((iCL > 0) && (iCL < 512));
  dm_free_tag(stS.pcLiveUids);

  bf_svc_usage_fini();
  dm_db_close();
  printf("  [PASS] TC-BF695-01 exact 120/500/501 boundary + compact digest %dB < 512B\n", iCL);
  return 0;
}

static int verify_follower_convergence(dm_in const char *pcDbPath, dm_in bool_t bPreseedNewest500,
                                       dm_in const bf695_db_stats_st *pstPriStats,
                                       dm_in const bf695_tx_cap_st *pstCap)
{
  bf_svc_sync_opt_st stSyncOpt;
  bf_sync_digest_st stPriDig;
  bf695_apply_arg_st stApp;
  bf695_db_stats_st stFolStats;
  uint32 u32Missing = 0u;
  uint32 u32Deleted = 0u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev-follower";
  stSyncOpt.u32DebounceMs = 50u;
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  bf_svc_sync_set_epoch(1u, DM_FALSE);
  bf_svc_sync_set_primary("dev-pri");
  CHECK(DM_OK == bf_svc_usage_init(NULL));
  bf_cluster_wire_usage_sync();
  dm_set_init_phase(DM_FALSE);

  if (DM_TRUE == bPreseedNewest500)
  {
    /* Real desktop-win-01/linux-host-01 pre-truncated state: holds newest 500 rows (3000..3499), missing 3000 */
    CHECK(DM_OK == seed_rows_sync("bf695-u", BF695_TOTAL_ROWS - 500, BF695_TOTAL_ROWS));
  }

  memset(&stPriDig, 0, sizeof(stPriDig));
  bf_str_copy(stPriDig.acEntityType, sizeof(stPriDig.acEntityType), "acct_usage");
  bf_str_copy(stPriDig.acSha256Hex, sizeof(stPriDig.acSha256Hex), pstPriStats->acSha);
  stPriDig.u32LiveCount = pstPriStats->u32LiveCnt;
  stPriDig.bTruncated = DM_TRUE;
  stPriDig.u64Epoch = 1u;
  stPriDig.pcLiveUidsJson = "[]";

  /* 1. Pre-catchup reconcile detects mismatch with u32Missing=1 & 0 deletions */
  CHECK(DM_OK == reconcile_sync(&stPriDig, &u32Missing, &u32Deleted));
  CHECK((1u == u32Missing) && (0u == u32Deleted));

  /* 2. Apply all paginated delta frames from Primary */
  memset(&stApp, 0, sizeof(stApp));
  stApp.iPending = 1;
  stApp.pstCap = pstCap;
  CHECK(DM_OK == dm_db_submit(apply_frames_job, apply_frames_done, &stApp));
  pump_until(&stApp.iPending, 20000u);
  CHECK((0 == stApp.iPending) && (DM_OK == stApp.iRc));

  /* 3. Verify exact 3,500 rows, exact SUM parity, exact SHA-256 parity */
  CHECK(DM_OK == query_stats_sync(&stFolStats));
  CHECK(BF695_TOTAL_ROWS == stFolStats.i64Count);
  CHECK(pstPriStats->i64In == stFolStats.i64In);
  CHECK(pstPriStats->i64Out == stFolStats.i64Out);
  CHECK(pstPriStats->i64CacheRead == stFolStats.i64CacheRead);
  CHECK(fabs(pstPriStats->dCost - stFolStats.dCost) < 1e-4);
  CHECK(0 == strcmp(pstPriStats->acSha, stFolStats.acSha));
  dm_free_tag(stFolStats.pcLiveUids);

  /* 4. Next reconcile -> u32Missing==0, u32Deleted==0 (converged!) */
  CHECK(DM_OK == reconcile_sync(&stPriDig, &u32Missing, &u32Deleted));
  CHECK((0u == u32Missing) && (0u == u32Deleted));

  pump_ms(30u);
  bf_svc_usage_fini();
  bf_svc_sync_fini();
  dm_db_close();
  return 0;
}

static int test_tc02_03_04_full_3500_and_cancel_safety(dm_in const char *pcDir)
{
  char acPriDb[320];
  char acFolADb[320];
  char acFolBDb[320];
  bf_svc_sync_opt_st stSyncOpt;
  bf695_db_stats_st stPriStats;
  bf695_walk_arg_st stWalk;
  bf695_tx_cap_st stCap;
  char acExpSha[65];
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  uint32 u32PrevCnt = 0u;
  uint32 u32Stable = 0u;
  int i = 0;

  (void)snprintf(acPriDb, sizeof(acPriDb), "%s/pri.db", pcDir);
  (void)snprintf(acFolADb, sizeof(acFolADb), "%s/fol_a.db", pcDir);
  (void)snprintf(acFolBDb, sizeof(acFolBDb), "%s/fol_b.db", pcDir);
  memset(&stCap, 0, sizeof(stCap));
  memset(au8Pub, 0x33, sizeof(au8Pub));

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acPriDb));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev-pri";
  stSyncOpt.u32DebounceMs = 50u;
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  CHECK(DM_OK == bf_svc_usage_init(NULL));
  bf_cluster_wire_usage_sync();
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_OK == seed_rows_sync("bf695-u", 0, BF695_TOTAL_ROWS));
  CHECK(DM_OK == query_stats_sync(&stPriStats));
  compute_expected_sha("bf695-u", BF695_TOTAL_ROWS, acExpSha);
  CHECK(BF695_TOTAL_ROWS == stPriStats.i64Count);
  CHECK(BF695_TOTAL_ROWS == stPriStats.u32LiveCnt);
  CHECK(DM_TRUE == stPriStats.bTruncated);
  CHECK((NULL != stPriStats.pcLiveUids) && (0 == strcmp(stPriStats.pcLiveUids, "[]")));
  CHECK(0 == strcmp(stPriStats.acSha, acExpSha));
  dm_free_tag(stPriStats.pcLiveUids);
  stPriStats.pcLiveUids = NULL;

  /* TC-BF695-02: Walk keyset pagination across 3,500 rows -> exact 7 pages, 0 dups, 0 skips */
  memset(&stWalk, 0, sizeof(stWalk));
  stWalk.iPending = 1;
  CHECK(DM_OK == dm_db_submit(walk_pages_job, walk_pages_done, &stWalk));
  pump_until(&stWalk.iPending, 10000u);
  CHECK((0 == stWalk.iPending) && (DM_OK == stWalk.iRc));
  CHECK((7u == stWalk.u32Pages) && (BF695_TOTAL_ROWS == stWalk.u32TotalUids) &&
        (0u == stWalk.u32Dups));
  for (i = 0; i < BF695_TOTAL_ROWS; i++)
  {
    CHECK(1u == stWalk.au8Seen[i]);
  }
  printf("  [PASS] TC-BF695-02 3,500 rows + created_ms ties keyset walk: 7 pages, 0 dup, 0 skip\n");

  /* TC-BF695-03: Primary serves paginated catchup via oplog_req -> capture all delta frames */
  CHECK(DM_OK == sync_peer_register("dev-follower", au8Pub, DM_TRUE, on_peer_tx_cap, &stCap));
  sync_peer_set_authed("dev-follower", DM_TRUE);
  {
    static const char s_acReq[] = "{\"since_ms\":0,\"need_snapshot\":true}";
    sync__tr_submit_oplog_req("dev-follower", s_acReq, (uint32)strlen(s_acReq));
  }
  while (u32Stable < 10u)
  {
    pump_ms(20u);
    if ((stCap.u32Count > 0u) && (stCap.u32Count == u32PrevCnt))
    {
      u32Stable++;
    }
    else
    {
      u32PrevCnt = stCap.u32Count;
      u32Stable = 0u;
    }
  }
  CHECK(stCap.u32Count >= 5u);

  /* TC-BF695-04: Mid-pagination cancel & reset safety (0 UAF / 0B leak) */
  sync__page_catchup_start("dev-follower");
  sync__page_catchup_cancel_peer("dev-follower");
  sync_peer_disconnect("dev-follower");
  pump_ms(80u);

  CHECK(DM_OK == sync_peer_register("dev-follower2", au8Pub, DM_TRUE, on_peer_tx_cap, &stCap));
  sync_peer_set_authed("dev-follower2", DM_TRUE);
  sync__page_catchup_start("dev-follower2");
  sync__page_catchup_reset();
  pump_ms(80u);
  bf_svc_usage_fini();
  bf_svc_sync_fini();
  dm_db_close();
  printf("  [PASS] TC-BF695-04 mid-pagination cancel_peer + reset + fini safety\n");

  /* Scenario A: Fresh 0-row Follower */
  CHECK(0 == verify_follower_convergence(acFolADb, DM_FALSE, &stPriStats, &stCap));
  /* Scenario B: Pre-truncated desktop-win-01/linux-host-01 Follower (holds newest 500, missing older 3,000) */
  CHECK(0 == verify_follower_convergence(acFolBDb, DM_TRUE, &stPriStats, &stCap));
  printf("  [PASS] TC-BF695-03 Scenario A (0->3500) & Scenario B (newest 500->3500) converged "
         "(frames=%u)\n",
         (unsigned)stCap.u32Count);

  tx_cap_free(&stCap);
  return 0;
}

int main(void)
{
  char acDir[256];
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_console(0);
  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf695_test_%lld", (long long)bf_now_mono_ms());
  (void)dm_fs_rm_rf(acDir);
  CHECK(DM_OK == dm_fs_mkdir_p(acDir, 0755u));

  CHECK(0 == test_tc01_boundary_500_vs_501(acDir));
  CHECK(0 == test_tc02_03_04_full_3500_and_cancel_safety(acDir));

  pump_ms(30u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    (void)fprintf(stderr, "[FAIL] leaked=%llu bytes\n", (unsigned long long)uLeaked);
    return 1;
  }
  printf("ALL BF-695 CURSOR-PAGINATED USAGE SYNC TESTS PASSED (4/4 TCs, leaked=0B)\n");
  return 0;
}
