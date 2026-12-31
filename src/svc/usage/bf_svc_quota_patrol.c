/**
 ******************************************************************************
 * @file    bf_svc_quota_patrol.c
 * @brief   BF-866 10 分钟单一 M5 额度定时巡查（usage.quota.patrol）、
 *          <acct_data_dir>/quota_cache.json 0600 原子持久化与 BF_TOPIC_ACCT 推送。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.quota.patrol"

#include "../push/bf_svc_push.h"
#include "../sched/bf_svc_sched.h"
#include "bf_svc_usage_priv.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

#define BF_QUOTA_PATROL_KEY "usage.quota.patrol"
#define BF_QUOTA_PATROL_BOOT_DELAY_MS 15000u
#define BF_QUOTA_CACHE_FILE "quota_cache.json"
#define BF_QUOTA_CACHE_MAX_BYTES (64u * 1024u)
#define BF_QUOTA_PATROL_VENDOR_COUNT 3u
#define BF_QUOTA_TOPIC_ACCT 9u

typedef struct qp_buf
{
  char *pcBuf;
  size_t uLen;
  size_t uCap;
  bool_t bOom;
} qp_buf_st;

typedef struct qp_save_work
{
  dm_work_st stWork;
  uint32 u32Epoch;
  char acPath[768];
  char *pcJson;
  size_t uLen;
  int iRc;
} qp_save_work_st;

typedef struct qp_state
{
  uint32 u32Epoch;
  uint32 u32JobID;
  bool_t bSchedHeld;
  bool_t bSaveInFlight;
  bool_t bSaveDirty;
  int64 i64NextPatrolMs;
  char acDataDir[512];
  char acDeviceID[64];
} qp_state_st;

static qp_state_st g_stPatrol = {.u32Epoch = 1u};
static bf_dfx_rl_bucket_st g_stCorruptRl;
static const char *const g_apcPatrolVendors[BF_QUOTA_PATROL_VENDOR_COUNT] = {"agy", "codex",
                                                                             "claude"};

static void qp__buf_init(dm_out qp_buf_st *pstB, dm_in size_t uInitCap)
{
  memset(pstB, 0, sizeof(*pstB));
  pstB->pcBuf = (char *)dm_malloc_tag(uInitCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pstB->pcBuf)
  {
    pstB->bOom = DM_TRUE;
    return;
  }
  pstB->uCap = uInitCap;
  pstB->pcBuf[0] = '\0';
}

static void qp__buf_fini(dm_io qp_buf_st *pstB)
{
  if (NULL != pstB->pcBuf)
  {
    dm_free_tag(pstB->pcBuf);
    pstB->pcBuf = NULL;
  }
  pstB->uLen = 0u;
  pstB->uCap = 0u;
}

static void qp__buf_append_n(dm_io qp_buf_st *pstB, dm_in const char *pcStr, dm_in size_t uN)
{
  if ((DM_TRUE == pstB->bOom) || (NULL == pcStr) || (0u == uN))
    return;
  if ((pstB->uLen + uN + 1u) > pstB->uCap)
  {
    size_t uNew = (pstB->uCap > 0u) ? (pstB->uCap * 2u) : 512u;
    char *pcNew = NULL;
    while (uNew < (pstB->uLen + uN + 1u))
      uNew *= 2u;
    pcNew = (char *)dm_malloc_tag(uNew, DM_MEM_TAG_SCENARIO);
    if (NULL == pcNew)
    {
      pstB->bOom = DM_TRUE;
      return;
    }
    if (pstB->uLen > 0u)
      memcpy(pcNew, pstB->pcBuf, pstB->uLen);
    dm_free_tag(pstB->pcBuf);
    pstB->pcBuf = pcNew;
    pstB->uCap = uNew;
  }
  memcpy(pstB->pcBuf + pstB->uLen, pcStr, uN);
  pstB->uLen += uN;
  pstB->pcBuf[pstB->uLen] = '\0';
}

static void qp__buf_append(dm_io qp_buf_st *pstB, dm_in const char *pcStr)
{
  if (NULL != pcStr)
    qp__buf_append_n(pstB, pcStr, strlen(pcStr));
}

static void qp__buf_append_str(dm_io qp_buf_st *pstB, dm_in const char *pcStr)
{
  const unsigned char *pu = (const unsigned char *)((NULL != pcStr) ? pcStr : "");
  qp__buf_append_n(pstB, "\"", 1u);
  while ('\0' != *pu)
  {
    unsigned char u8C = *pu++;
    if ('"' == u8C)
      qp__buf_append_n(pstB, "\\\"", 2u);
    else if ('\\' == u8C)
      qp__buf_append_n(pstB, "\\\\", 2u);
    else if (u8C < 0x20u)
    {
      char acEsc[8];
      (void)snprintf(acEsc, sizeof(acEsc), "\\u%04x", (unsigned)u8C);
      qp__buf_append(pstB, acEsc);
    }
    else
      qp__buf_append_n(pstB, (const char *)&u8C, 1u);
  }
  qp__buf_append_n(pstB, "\"", 1u);
}

static void qp__buf_append_f64(dm_io qp_buf_st *pstB, dm_in double dVal)
{
  char acNum[48];
  double dSafe = isfinite(dVal) ? dVal : 0.0;
  (void)snprintf(acNum, sizeof(acNum), "%.6f", dSafe);
  qp__buf_append(pstB, acNum);
}

static void qp__buf_append_i64(dm_io qp_buf_st *pstB, dm_in int64 i64Val)
{
  char acNum[32];
  (void)snprintf(acNum, sizeof(acNum), "%lld", (long long)i64Val);
  qp__buf_append(pstB, acNum);
}

static void qp__append_quota_fields(dm_io qp_buf_st *pstB, dm_in const bf_quota_info_st *pstQ,
                                    dm_in bool_t bWithPushMeta)
{
  uint32 u32I = 0u;
  uint32 u32Cnt =
      (pstQ->u32BucketCount <= BF_QUOTA_BUCKET_MAX) ? pstQ->u32BucketCount : BF_QUOTA_BUCKET_MAX;

  qp__buf_append(pstB, "{");
  if (DM_TRUE == bWithPushMeta)
  {
    qp__buf_append(pstB, "\"event\":\"acct.quota.updated\",\"device_id\":");
    qp__buf_append_str(pstB, g_stPatrol.acDeviceID);
    qp__buf_append(pstB, ",\"vendor\":");
  }
  else
  {
    qp__buf_append(pstB, "\"vendor\":");
  }
  qp__buf_append_str(pstB, pstQ->acVendor);
  qp__buf_append(pstB, ",\"supported\":");
  qp__buf_append(pstB, (BF_ACCT_E_QUOTA_UNSUPPORTED != pstQ->iLastErr) ? "true" : "false");
  qp__buf_append(pstB, ",\"valid\":");
  qp__buf_append(pstB, (DM_TRUE == pstQ->bValid) ? "true" : "false");
  qp__buf_append(pstB, ",\"stale\":");
  qp__buf_append(pstB, (DM_TRUE == pstQ->bStale) ? "true" : "false");
  if (DM_TRUE == bWithPushMeta)
  {
    qp__buf_append(pstB, ",\"in_flight\":");
    qp__buf_append(pstB, (DM_TRUE == pstQ->bInFlight) ? "true" : "false");
  }
  if ((DM_TRUE == pstQ->bValid) && isfinite(pstQ->dRemainingRatio) &&
      (pstQ->dRemainingRatio >= 0.0))
  {
    qp__buf_append(pstB, ",\"remaining_ratio\":");
    qp__buf_append_f64(pstB, pstQ->dRemainingRatio);
  }
  qp__buf_append(pstB, ",\"remaining_usd\":");
  qp__buf_append_f64(pstB, pstQ->dRemainingUsd);
  qp__buf_append(pstB, ",\"used_usd\":");
  qp__buf_append_f64(pstB, pstQ->dUsedUsd);
  qp__buf_append(pstB, ",\"limit_usd\":");
  qp__buf_append_f64(pstB, pstQ->dLimitUsd);
  qp__buf_append(pstB, ",\"reset_ms\":");
  qp__buf_append_i64(pstB, pstQ->i64ResetMs);
  qp__buf_append(pstB, ",\"plan\":");
  qp__buf_append_str(pstB, pstQ->acPlan);
  qp__buf_append(pstB, ",\"data_source\":");
  qp__buf_append_str(pstB, pstQ->acDataSource);
  qp__buf_append(pstB, ",\"updated_ms\":");
  qp__buf_append_i64(pstB, pstQ->i64UpdatedMs);
  if (DM_TRUE == bWithPushMeta)
  {
    qp__buf_append(pstB, ",\"patrol_interval_ms\":");
    qp__buf_append_i64(pstB, (int64)BF_QUOTA_PATROL_PERIOD_MS);
    qp__buf_append(pstB, ",\"next_patrol_ms\":");
    qp__buf_append_i64(pstB, g_stPatrol.i64NextPatrolMs);
  }
  qp__buf_append(pstB, ",\"buckets\":[");
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    const bf_quota_bucket_st *pstBk = &pstQ->astBuckets[u32I];
    if (u32I > 0u)
      qp__buf_append_n(pstB, ",", 1u);
    qp__buf_append(pstB, "{\"group\":");
    qp__buf_append_str(pstB, pstBk->acGroup);
    qp__buf_append(pstB, ",\"window\":");
    qp__buf_append_str(pstB, pstBk->acWindow);
    qp__buf_append(pstB, ",\"remaining_ratio\":");
    qp__buf_append_f64(pstB, pstBk->dRemainingRatio);
    qp__buf_append(pstB, ",\"reset_ms\":");
    qp__buf_append_i64(pstB, pstBk->i64ResetMs);
    qp__buf_append(pstB, "}");
  }
  qp__buf_append(pstB, "]}");
}

static void qp__save_work_cb(dm_io dm_work_st *pstWork)
{
  qp_save_work_st *pstW = container_of(pstWork, qp_save_work_st, stWork);
  pstW->iRc = dm_fs_write_atomic(pstW->acPath, pstW->pcJson, pstW->uLen, 0600);
}

static void qp__schedule_save_async(void);

static void qp__save_after_cb(dm_io dm_work_st *pstWork, dm_in int iStatus)
{
  qp_save_work_st *pstW = container_of(pstWork, qp_save_work_st, stWork);
  bool_t bResched = DM_FALSE;

  (void)iStatus;
  if (pstW->u32Epoch == g_stPatrol.u32Epoch)
  {
    g_stPatrol.bSaveInFlight = DM_FALSE;
    if ((DM_TRUE == g_stPatrol.bSaveDirty) && ('\0' != g_stPatrol.acDataDir[0]))
    {
      g_stPatrol.bSaveDirty = DM_FALSE;
      bResched = DM_TRUE;
    }
  }
  else
  {
    g_stPatrol.bSaveInFlight = DM_FALSE;
  }
  if (NULL != pstW->pcJson)
    dm_free_tag(pstW->pcJson);
  dm_free_tag(pstW);
  if (DM_TRUE == bResched)
    qp__schedule_save_async();
}

static void qp__schedule_save_async(void)
{
  bf_quota_info_st astItems[8];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  qp_buf_st stB;
  qp_save_work_st *pstW = NULL;

  if ('\0' == g_stPatrol.acDataDir[0])
    return;
  if (DM_TRUE == g_stPatrol.bSaveInFlight)
  {
    g_stPatrol.bSaveDirty = DM_TRUE;
    return;
  }
  u32Cnt = quota__slot_snapshot_valid(astItems, (uint32)ARRAY_SIZE(astItems));
  qp__buf_init(&stB, 1024u);
  qp__buf_append(&stB, "{\"schema_version\":1,\"saved_ms\":");
  qp__buf_append_i64(&stB, bf_now_utc_ms());
  qp__buf_append(&stB, ",\"items\":[");
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (u32I > 0u)
      qp__buf_append_n(&stB, ",", 1u);
    qp__append_quota_fields(&stB, &astItems[u32I], DM_FALSE);
  }
  qp__buf_append(&stB, "]}");
  if ((DM_TRUE == stB.bOom) || (NULL == stB.pcBuf) || (stB.uLen > BF_QUOTA_CACHE_MAX_BYTES))
  {
    qp__buf_fini(&stB);
    return;
  }
  pstW = (qp_save_work_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);
  if (NULL == pstW)
  {
    qp__buf_fini(&stB);
    return;
  }
  pstW->u32Epoch = g_stPatrol.u32Epoch;
  (void)snprintf(pstW->acPath, sizeof(pstW->acPath), "%s/%s", g_stPatrol.acDataDir,
                 BF_QUOTA_CACHE_FILE);
  pstW->pcJson = stB.pcBuf;
  pstW->uLen = stB.uLen;
  g_stPatrol.bSaveInFlight = DM_TRUE;
  if (0 != dm_queue_work(dm_default_loop(), &pstW->stWork, qp__save_work_cb, qp__save_after_cb))
  {
    g_stPatrol.bSaveInFlight = DM_FALSE;
    dm_free_tag(pstW->pcJson);
    dm_free_tag(pstW);
  }
}

static void qp__load_cache_init(void)
{
  char acPath[768];
  char *pcRaw = NULL;
  size_t uLen = 0u;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;

  if ('\0' == g_stPatrol.acDataDir[0])
    return;
  (void)snprintf(acPath, sizeof(acPath), "%s/%s", g_stPatrol.acDataDir, BF_QUOTA_CACHE_FILE);
  if ((DM_OK != dm_fs_read_file(acPath, BF_QUOTA_CACHE_MAX_BYTES, &pcRaw, &uLen)) ||
      (NULL == pcRaw))
    return;
  pstDoc = dm_json_read(pcRaw, uLen, BF_QUOTA_CACHE_MAX_BYTES, &iErr);
  dm_free(pcRaw);
  if (NULL == pstDoc)
  {
    BF_DFX_WARN_RL(&g_stCorruptRl, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "QUOTA_CACHE_LOAD_CORRUPT", .i32Rc = iErr}), "path=%s",
                   BF_QUOTA_CACHE_FILE);
    return;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  if (1 != dm_json_int(pstRoot, "/schema_version", 0))
  {
    dm_json_doc_free(pstDoc);
    return;
  }
  for (u32I = 0u; u32I < 8u; u32I++)
  {
    char acPtr[96];
    const char *pcVen = NULL;
    bf_quota_info_st stQ;
    uint32 u32B = 0u;

    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/vendor", (unsigned)u32I);
    pcVen = dm_json_str(pstRoot, acPtr, "");
    if ('\0' == pcVen[0])
      break;
    if (DM_FALSE == quota__vendor_supported(pcVen))
      continue;
    memset(&stQ, 0, sizeof(stQ));
    bf_str_copy(stQ.acVendor, sizeof(stQ.acVendor), pcVen);
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/valid", (unsigned)u32I);
    stQ.bValid = dm_json_bool(pstRoot, acPtr, DM_FALSE);
    if (DM_TRUE != stQ.bValid)
      continue;
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/remaining_ratio", (unsigned)u32I);
    stQ.dRemainingRatio = quota__clamp_ratio(dm_json_double(pstRoot, acPtr, -1.0));
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/remaining_usd", (unsigned)u32I);
    stQ.dRemainingUsd = usage__clamp_usd(dm_json_double(pstRoot, acPtr, 0.0));
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/used_usd", (unsigned)u32I);
    stQ.dUsedUsd = usage__clamp_usd(dm_json_double(pstRoot, acPtr, 0.0));
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/limit_usd", (unsigned)u32I);
    stQ.dLimitUsd = usage__clamp_usd(dm_json_double(pstRoot, acPtr, 0.0));
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/reset_ms", (unsigned)u32I);
    stQ.i64ResetMs = dm_json_int(pstRoot, acPtr, 0);
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/plan", (unsigned)u32I);
    bf_str_copy(stQ.acPlan, sizeof(stQ.acPlan), dm_json_str(pstRoot, acPtr, ""));
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/data_source", (unsigned)u32I);
    bf_str_copy(stQ.acDataSource, sizeof(stQ.acDataSource), dm_json_str(pstRoot, acPtr, ""));
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/updated_ms", (unsigned)u32I);
    stQ.i64UpdatedMs = dm_json_int(pstRoot, acPtr, 0);
    (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/stale", (unsigned)u32I);
    stQ.bStale = dm_json_bool(pstRoot, acPtr, DM_FALSE);
    if ((stQ.i64UpdatedMs <= 0) || ((i64Now - stQ.i64UpdatedMs) >= BF_QUOTA_TTL_MS))
      stQ.bStale = DM_TRUE;
    for (u32B = 0u; u32B < BF_QUOTA_BUCKET_MAX; u32B++)
    {
      const char *pcGrp = NULL;
      (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/buckets/%u/group", (unsigned)u32I,
                     (unsigned)u32B);
      pcGrp = dm_json_str(pstRoot, acPtr, "");
      if ('\0' == pcGrp[0])
        break;
      bf_str_copy(stQ.astBuckets[stQ.u32BucketCount].acGroup,
                  sizeof(stQ.astBuckets[stQ.u32BucketCount].acGroup), pcGrp);
      (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/buckets/%u/window", (unsigned)u32I,
                     (unsigned)u32B);
      bf_str_copy(stQ.astBuckets[stQ.u32BucketCount].acWindow,
                  sizeof(stQ.astBuckets[stQ.u32BucketCount].acWindow),
                  dm_json_str(pstRoot, acPtr, ""));
      (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/buckets/%u/remaining_ratio", (unsigned)u32I,
                     (unsigned)u32B);
      stQ.astBuckets[stQ.u32BucketCount].dRemainingRatio =
          quota__clamp_ratio(dm_json_double(pstRoot, acPtr, 0.0));
      (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/buckets/%u/reset_ms", (unsigned)u32I,
                     (unsigned)u32B);
      stQ.astBuckets[stQ.u32BucketCount].i64ResetMs = dm_json_int(pstRoot, acPtr, 0);
      stQ.u32BucketCount++;
    }
    quota__slot_hydrate(&stQ);
  }
  dm_json_doc_free(pstDoc);
}

static void usage_quota_patrol_on_tick(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;
  uint32 u32Ready = 0u;
  uint32 u32Launched = 0u;
  uint32 u32Skipped = 0u;

  (void)pvUser;
  if ((DM_TRUE != usage__is_inited()) || (NULL == pstCtx) ||
      (pstCtx->u64Tag != (uint64)g_stPatrol.u32Epoch))
    return;
  g_stPatrol.i64NextPatrolMs = i64Now + (int64)BF_QUOTA_PATROL_PERIOD_MS;
  for (u32I = 0u; u32I < BF_QUOTA_PATROL_VENDOR_COUNT; u32I++)
  {
    bool_t bReady = DM_FALSE;
    bool_t bSkipped = DM_FALSE;
    int iRc = quota__patrol_trigger_vendor(g_apcPatrolVendors[u32I], i64Now, &bReady, &bSkipped);
    if (DM_TRUE == bReady)
      u32Ready++;
    if (DM_TRUE == bSkipped)
      u32Skipped++;
    else if ((DM_TRUE == bReady) && (DM_OK == iRc))
      u32Launched++;
  }
  BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "QUOTA_PATROL_TICK"}),
              "ready=%u launched=%u skipped=%u next_ms=%lld", (unsigned)u32Ready,
              (unsigned)u32Launched, (unsigned)u32Skipped, (long long)g_stPatrol.i64NextPatrolMs);
}

void usage_quota_patrol_start(dm_in const char *pcDataDir, dm_in const char *pcDeviceID)
{
  bf_sched_job_req_st stReq;

  g_stPatrol.u32Epoch++;
  bf_str_copy(g_stPatrol.acDataDir, sizeof(g_stPatrol.acDataDir), pcDataDir);
  bf_str_copy(g_stPatrol.acDeviceID, sizeof(g_stPatrol.acDeviceID), pcDeviceID);
  qp__load_cache_init();

  if (DM_FALSE == g_stPatrol.bSchedHeld)
  {
    if (DM_OK == bf_svc_sched_ensure_local())
      g_stPatrol.bSchedHeld = DM_TRUE;
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = BF_QUOTA_PATROL_KEY;
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = BF_QUOTA_PATROL_BOOT_DELAY_MS;
  stReq.u32RepeatMs = BF_QUOTA_PATROL_PERIOD_MS;
  stReq.bUnrefAllowed = DM_TRUE;
  stReq.u64Tag = (uint64)g_stPatrol.u32Epoch;
  stReq.pfCb = usage_quota_patrol_on_tick;
  if (DM_OK == sched_schedule(&stReq, &g_stPatrol.u32JobID))
    g_stPatrol.i64NextPatrolMs = bf_now_utc_ms() + (int64)BF_QUOTA_PATROL_BOOT_DELAY_MS;
  else
    g_stPatrol.i64NextPatrolMs = 0;
}

int64 usage_quota_patrol_next_ms(void)
{
  return g_stPatrol.i64NextPatrolMs;
}

void quota_patrol__on_slot_updated(dm_in const bf_quota_info_st *pstInfo, dm_in bool_t bPersist)
{
  qp_buf_st stB;

  if ((NULL == pstInfo) || ('\0' == pstInfo->acVendor[0]))
    return;
  if (DM_TRUE == bPersist)
    qp__schedule_save_async();
  qp__buf_init(&stB, 512u);
  qp__append_quota_fields(&stB, pstInfo, DM_TRUE);
  if ((DM_FALSE == stB.bOom) && (NULL != stB.pcBuf) && (stB.uLen > 0u))
    (void)push_emit(BF_QUOTA_TOPIC_ACCT, "acct.quota.updated", stB.pcBuf, (uint32)stB.uLen);
  qp__buf_fini(&stB);
}

void quota_patrol__stop_and_drain(void)
{
  g_stPatrol.u32Epoch++;
  g_stPatrol.bSaveDirty = DM_FALSE;
  g_stPatrol.i64NextPatrolMs = 0;
  g_stPatrol.acDataDir[0] = '\0';
  g_stPatrol.acDeviceID[0] = '\0';
  (void)sched_cancel_key(BF_QUOTA_PATROL_KEY);
  g_stPatrol.u32JobID = 0u;
  while ((DM_TRUE == g_stPatrol.bSaveInFlight) && (0 != dm_run(dm_default_loop(), DM_RUN_ONCE)))
  {
  }
  if (DM_TRUE == g_stPatrol.bSchedHeld)
  {
    g_stPatrol.bSchedHeld = DM_FALSE;
    bf_svc_sched_release_local();
  }
}
