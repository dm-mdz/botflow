/**
 ******************************************************************************
 * @file    bf_svc_quota.c
 * @brief   M6 账号订阅额度实时查询服务（事件驱动 + 60s TTL 缓存 + 失败保旧置 stale=true）：
 *          - Antigravity (agy): 线程池隔离优先跑 `agy usage --json`（解析失败时回退
 *            `agy -p /usage --output-format json`）；
 *          - Codex (codex): 原生 `codex app-server` JSON-RPC v2 stdio 实时探测
 *            （initialize -> initialized -> account/rateLimits/read，动态窗口格式化）；
 *          - Claude Code (claude): 安全读取本地 OAuth 凭据并查 Anthropic OAuth usage 接口
 *            （全程内存擦零，未登录时优雅降级返回 BF_ACCT_E_QUOTA_UNSUPPORTED）；
 *          - 其余厂商/失败场景：保留上次成功快照置 stale=true + data_source="estimated"，绝不归零。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.quota"

#include "../proc/bf_svc_proc.h"
#include "../push/bf_svc_push.h"
#include "../sched/bf_svc_sched.h"
#include "bf_svc_usage_priv.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_QUOTA_AGY_TIMEOUT_MS 20000u
#define BF_QUOTA_CODEX_TIMEOUT_MS 10000u
#define BF_QUOTA_AGY_OUT_CAP (128u * 1024u)
#define BF_QUOTA_CODEX_RX_MAX (128u * 1024u)
#define BF_QUOTA_SLOT_MAX 16u
#define BF_QUOTA_WAITERS_MAX 8u

typedef struct bf_quota_waiter
{
  bf_usage_quota_cb pfDone;
  void *pvUser;
} bf_quota_waiter_st;

typedef struct bf_quota_cache_slot
{
  bool_t bUsed;
  bool_t bInFlight;
  bool_t bNeedRefreshAfterInFlight;
  uint64 u64Gen;
  int64 i64LastManualMs;
  uint32 u32WaiterCount;
  bf_quota_waiter_st astWaiters[BF_QUOTA_WAITERS_MAX];
  bf_quota_info_st stInfo;
} bf_quota_cache_slot_st;

typedef struct bf_quota_probe_work
{
  dm_work_st stWork;
  uint32 u32Epoch;
  uint64 u64Gen;
  char acVendor[32];
  char acExeHint[512];
  bf_usage_proxy_cfg_st stProxy;
  bf_quota_info_st stResult;
  int iRc;
} bf_quota_probe_work_st;

typedef struct bf_quota_proc_async
{
  dm_proc_st *pstProc;
  uint32 u32Epoch;
  uint64 u64Gen;
  bool_t bDone;
  bool_t bIsAgy;
  bool_t bSentRead;
  uint8 u8Stage;
  char acExe[512];
  char **ppcEnv;
  char *pcRxBuf;
  size_t uRxLen;
  size_t uRxCap;
  bf_quota_info_st stResult;
} bf_quota_proc_async_st;

static bf_quota_cache_slot_st g_astQuotaCache[BF_QUOTA_SLOT_MAX];
static uint32 g_u32QuotaEpoch = 1u;
static uint32 g_u32QuotaWorkInFlight = 0u;
static bf_usage_proxy_get_fn g_pfQuotaProxyGet = NULL;
static void *g_pvQuotaProxyUser = NULL;
static bf_quota_proc_async_st *g_pstCodexAsync = NULL;
static bf_quota_proc_async_st *g_pstAgyAsync = NULL;
static bool_t g_bQuotaSchedHeld = DM_FALSE;

static void quota__proc_async_finish(dm_io bf_quota_proc_async_st *pstC, dm_in int iErr);
static bool_t quota__vendor_is_ready(dm_in const char *pcVen, dm_out char *pcExeOut,
                                     dm_in size_t uExeCap);
static int quota__schedule_refresh(dm_io bf_quota_cache_slot_st *pstSlot, dm_in const char *pcVen,
                                   dm_in const char *pcExeHint, dm_in bf_usage_quota_cb pfWaiter,
                                   dm_io void *pvWaiterUser);

static bf_quota_cache_slot_st *quota__slot_find(dm_in const char *pcVendor, dm_in bool_t bAlloc)
{
  uint32 u32I = 0u;
  bf_quota_cache_slot_st *pstFree = NULL;
  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_QUOTA_SLOT_MAX; u32I++)
  {
    if (DM_TRUE == g_astQuotaCache[u32I].bUsed)
    {
      if (0 == strcmp(g_astQuotaCache[u32I].stInfo.acVendor, pcVendor))
      {
        return &g_astQuotaCache[u32I];
      }
    }
    else if (NULL == pstFree)
    {
      pstFree = &g_astQuotaCache[u32I];
    }
  }
  if ((DM_TRUE == bAlloc) && (NULL != pstFree))
  {
    memset(pstFree, 0, sizeof(*pstFree));
    pstFree->bUsed = DM_TRUE;
    pstFree->u64Gen = 1u;
    bf_str_copy(pstFree->stInfo.acVendor, sizeof(pstFree->stInfo.acVendor), pcVendor);
    pstFree->stInfo.dRemainingRatio = -1.0;
    pstFree->stInfo.acDataSource[0] = '\0';
    return pstFree;
  }
  return NULL;
}

typedef struct bf_quota_abort_entry
{
  char acVendor[32];
  bf_usage_quota_cb pfDone;
  void *pvUser;
} bf_quota_abort_entry_st;

void usage_quota_reset(void)
{
  bf_quota_abort_entry_st *pastAbort = NULL;
  uint32 u32AbortCnt = 0u;
  uint32 u32AbortCap = BF_QUOTA_SLOT_MAX * BF_QUOTA_WAITERS_MAX;
  uint32 u32S = 0u;
  uint32 u32W = 0u;

  quota_patrol__stop_and_drain();

  /* BF-836 GAP-USAGE-3: snapshot all queued waiters BEFORE bumping epoch & zeroing cache */
  for (u32S = 0u; u32S < BF_QUOTA_SLOT_MAX; u32S++)
  {
    if ((DM_TRUE == g_astQuotaCache[u32S].bUsed) && (g_astQuotaCache[u32S].u32WaiterCount > 0u))
    {
      if (NULL == pastAbort)
      {
        pastAbort = (bf_quota_abort_entry_st *)dm_calloc_tag(
            u32AbortCap, sizeof(bf_quota_abort_entry_st), DM_MEM_TAG_SCENARIO);
      }
      if (NULL == pastAbort)
      {
        break;
      }
      for (u32W = 0u; (u32W < g_astQuotaCache[u32S].u32WaiterCount) &&
                      (u32W < BF_QUOTA_WAITERS_MAX) && (u32AbortCnt < u32AbortCap);
           u32W++)
      {
        if (NULL != g_astQuotaCache[u32S].astWaiters[u32W].pfDone)
        {
          bf_str_copy(pastAbort[u32AbortCnt].acVendor, sizeof(pastAbort[u32AbortCnt].acVendor),
                      g_astQuotaCache[u32S].stInfo.acVendor);
          pastAbort[u32AbortCnt].pfDone = g_astQuotaCache[u32S].astWaiters[u32W].pfDone;
          pastAbort[u32AbortCnt].pvUser = g_astQuotaCache[u32S].astWaiters[u32W].pvUser;
          u32AbortCnt++;
        }
      }
    }
  }

  g_u32QuotaEpoch++;
  memset(g_astQuotaCache, 0, sizeof(g_astQuotaCache));
  if (NULL != g_pstCodexAsync)
  {
    quota__proc_async_finish(g_pstCodexAsync, BF_ACCT_E_SWITCHING);
  }
  if (NULL != g_pstAgyAsync)
  {
    quota__proc_async_finish(g_pstAgyAsync, BF_ACCT_E_SWITCHING);
  }
  while ((g_u32QuotaWorkInFlight > 0u) && (0 != dm_run(dm_default_loop(), DM_RUN_ONCE)))
  {
  }
  if (DM_TRUE == g_bQuotaSchedHeld)
  {
    g_bQuotaSchedHeld = DM_FALSE;
    bf_svc_sched_release_local();
  }
  for (u32W = 0u; u32W < u32AbortCnt; u32W++)
  {
    bf_quota_info_st stAbortInfo;
    memset(&stAbortInfo, 0, sizeof(stAbortInfo));
    bf_str_copy(stAbortInfo.acVendor, sizeof(stAbortInfo.acVendor), pastAbort[u32W].acVendor);
    stAbortInfo.dRemainingRatio = -1.0;
    stAbortInfo.iLastErr = BF_ACCT_E_SWITCHING;
    pastAbort[u32W].pfDone(BF_ACCT_E_SWITCHING, &stAbortInfo, pastAbort[u32W].pvUser);
  }
  if (NULL != pastAbort)
  {
    dm_free_tag(pastAbort);
  }
}

void usage_quota_set_proxy_provider(dm_in bf_usage_proxy_get_fn pfGetProxy, dm_io void *pvUser)
{
  g_pfQuotaProxyGet = pfGetProxy;
  g_pvQuotaProxyUser = pvUser;
}

static char **quota__build_probe_env_for_exe(dm_in const bf_usage_proxy_cfg_st *pstProxy,
                                             dm_in bool_t bAgyExtras, dm_in bool_t bCodexExtras,
                                             dm_in const char *pcExeOpt)
{
  char acHttpProxy[320];
  char acHttpsProxy[320];
  char acAllProxy[320];
  char acNoProxy[320];
  char acAgyAppData[560];
  char acCodexHomeVal[512];
  char acCodexHomeEnv[544];
  size_t uCodexHomeLen = sizeof(acCodexHomeVal);
  const char *apcEnvAdd[16];
  uint32 u32EnvN = 0u;
  char *pcPathEnv = NULL;
  char **ppcEnv = NULL;

  memset(acHttpProxy, 0, sizeof(acHttpProxy));
  memset(acHttpsProxy, 0, sizeof(acHttpsProxy));
  memset(acAllProxy, 0, sizeof(acAllProxy));
  memset(acNoProxy, 0, sizeof(acNoProxy));
  memset(acAgyAppData, 0, sizeof(acAgyAppData));
  memset(acCodexHomeVal, 0, sizeof(acCodexHomeVal));
  memset(acCodexHomeEnv, 0, sizeof(acCodexHomeEnv));
  if (DM_TRUE == bAgyExtras)
  {
    char acAgyDirVal[512];
    size_t uAgyDirLen = sizeof(acAgyDirVal);
    memset(acAgyDirVal, 0, sizeof(acAgyDirVal));
    apcEnvAdd[u32EnvN++] = "AGY_CLI_DISABLE_AUTO_UPDATE=true";
    if ((DM_OK == dm_os_getenv("ANTIGRAVITY_APP_DATA_DIR", acAgyDirVal, &uAgyDirLen)) &&
        (uAgyDirLen > 0u) && (uAgyDirLen < sizeof(acAgyDirVal)) && ('\0' != acAgyDirVal[0]) &&
        (NULL == strchr(acAgyDirVal, '\r')) && (NULL == strchr(acAgyDirVal, '\n')))
    {
      (void)snprintf(acAgyAppData, sizeof(acAgyAppData), "ANTIGRAVITY_APP_DATA_DIR=%s",
                     acAgyDirVal);
      apcEnvAdd[u32EnvN++] = acAgyAppData;
    }
  }
  if ((DM_TRUE == bCodexExtras) &&
      (DM_OK == dm_os_getenv("CODEX_HOME", acCodexHomeVal, &uCodexHomeLen)) &&
      (uCodexHomeLen > 0u) && (uCodexHomeLen < sizeof(acCodexHomeVal)) &&
      ('\0' != acCodexHomeVal[0]) && (NULL == strchr(acCodexHomeVal, '\r')) &&
      (NULL == strchr(acCodexHomeVal, '\n')))
  {
    (void)snprintf(acCodexHomeEnv, sizeof(acCodexHomeEnv), "CODEX_HOME=%s", acCodexHomeVal);
    apcEnvAdd[u32EnvN++] = acCodexHomeEnv;
  }
  apcEnvAdd[u32EnvN++] = "BROWSER=/usr/bin/true";
  apcEnvAdd[u32EnvN++] = "NO_BROWSER=1";
  apcEnvAdd[u32EnvN++] = "CI=1";
  apcEnvAdd[u32EnvN++] = "CLICOLOR=0";
  if ((NULL != pcExeOpt) && ('\0' != pcExeOpt[0]))
  {
    pcPathEnv = (char *)dm_calloc_tag(1u, 32768u, DM_MEM_TAG_SCENARIO);
    if ((NULL != pcPathEnv) &&
        (DM_TRUE == cat__build_probe_path_for_exe(pcExeOpt, pcPathEnv, 32768u)))
    {
      apcEnvAdd[u32EnvN++] = pcPathEnv;
    }
  }
  if ((NULL != pstProxy) && (DM_TRUE == pstProxy->bEnabled) && ('\0' != pstProxy->acUrl[0]))
  {
    (void)snprintf(acHttpProxy, sizeof(acHttpProxy), "HTTP_PROXY=%s", pstProxy->acUrl);
    (void)snprintf(acHttpsProxy, sizeof(acHttpsProxy), "HTTPS_PROXY=%s", pstProxy->acUrl);
    (void)snprintf(acAllProxy, sizeof(acAllProxy), "ALL_PROXY=%s", pstProxy->acUrl);
    apcEnvAdd[u32EnvN++] = acHttpProxy;
    apcEnvAdd[u32EnvN++] = acHttpsProxy;
    apcEnvAdd[u32EnvN++] = acAllProxy;
    if ('\0' != pstProxy->acNoProxy[0])
    {
      (void)snprintf(acNoProxy, sizeof(acNoProxy), "NO_PROXY=%s", pstProxy->acNoProxy);
      apcEnvAdd[u32EnvN++] = acNoProxy;
    }
  }
  apcEnvAdd[u32EnvN] = NULL;
  if (DM_OK != proc_env_build(apcEnvAdd, DM_FALSE, &ppcEnv))
  {
    ppcEnv = NULL;
  }
  if (NULL != pcPathEnv)
  {
    dm_free_tag(pcPathEnv);
  }
  dm_crypto_zero(acHttpProxy, sizeof(acHttpProxy));
  dm_crypto_zero(acHttpsProxy, sizeof(acHttpsProxy));
  dm_crypto_zero(acAllProxy, sizeof(acAllProxy));
  dm_crypto_zero(acNoProxy, sizeof(acNoProxy));
  dm_crypto_zero(acAgyAppData, sizeof(acAgyAppData));
  dm_crypto_zero(acCodexHomeVal, sizeof(acCodexHomeVal));
  dm_crypto_zero(acCodexHomeEnv, sizeof(acCodexHomeEnv));
  return ppcEnv;
}

char **quota__build_probe_env(dm_in const bf_usage_proxy_cfg_st *pstProxy, dm_in bool_t bAgyExtras)
{
  return quota__build_probe_env_for_exe(pstProxy, bAgyExtras, DM_FALSE, NULL);
}

static void quota__finish_slot(dm_in uint32 u32Epoch, dm_in uint64 u64Gen,
                               dm_in const char *pcVendor, dm_in int iErr,
                               dm_in const bf_quota_info_st *pstResult)
{
  bf_quota_cache_slot_st *pstSlot = NULL;
  bf_quota_waiter_st astWaiters[BF_QUOTA_WAITERS_MAX];
  uint32 u32Waiters = 0u;
  uint32 u32I = 0u;
  bool_t bKickRefresh = DM_FALSE;
  bf_quota_info_st stOut;

  memset(&stOut, 0, sizeof(stOut));
  memset(astWaiters, 0, sizeof(astWaiters));
  bf_str_copy(stOut.acVendor, sizeof(stOut.acVendor), pcVendor);
  stOut.dRemainingRatio = -1.0;
  stOut.acDataSource[0] = '\0';
  stOut.iLastErr = iErr;

  if (u32Epoch == g_u32QuotaEpoch)
  {
    pstSlot = quota__slot_find(pcVendor, DM_TRUE);
  }
  if (NULL != pstSlot)
  {
    pstSlot->bInFlight = DM_FALSE;
    u32Waiters = pstSlot->u32WaiterCount;
    if (u32Waiters > BF_QUOTA_WAITERS_MAX)
    {
      u32Waiters = BF_QUOTA_WAITERS_MAX;
    }
    if (u32Waiters > 0u)
    {
      memcpy(astWaiters, pstSlot->astWaiters, u32Waiters * sizeof(bf_quota_waiter_st));
      pstSlot->u32WaiterCount = 0u;
      memset(pstSlot->astWaiters, 0, sizeof(pstSlot->astWaiters));
    }
    if (u64Gen != pstSlot->u64Gen)
    {
      /* BF-766: 丢弃耗尽前启动的陈旧在途回包，严禁把已耗尽 0.0 覆写回满额 */
      stOut = pstSlot->stInfo;
    }
    else if ((DM_OK == iErr) && (NULL != pstResult))
    {
      pstSlot->stInfo = *pstResult;
      pstSlot->stInfo.bInFlight = DM_FALSE;
      pstSlot->stInfo.i64NextPatrolMs = usage_quota_patrol_next_ms();
      stOut = pstSlot->stInfo;
      quota_patrol__on_slot_updated(&pstSlot->stInfo, pstSlot->stInfo.bValid);
    }
    else
    {
      pstSlot->stInfo.iLastErr = iErr;
      pstSlot->stInfo.bInFlight = DM_FALSE;
      pstSlot->stInfo.i64NextPatrolMs = usage_quota_patrol_next_ms();
      if (DM_TRUE == pstSlot->stInfo.bValid)
      {
        /* 失败/超时保留上次成功快照并置 stale=true，绝不归零；若已标 exhausted 则保留 exhausted */
        pstSlot->stInfo.bStale = DM_TRUE;
        if (0 != strcmp(pstSlot->stInfo.acDataSource, "exhausted"))
        {
          bf_str_copy(pstSlot->stInfo.acDataSource, sizeof(pstSlot->stInfo.acDataSource),
                      "estimated");
        }
        quota_patrol__on_slot_updated(&pstSlot->stInfo, DM_FALSE);
      }
      stOut = pstSlot->stInfo;
    }
    if (DM_TRUE == pstSlot->bNeedRefreshAfterInFlight)
    {
      pstSlot->bNeedRefreshAfterInFlight = DM_FALSE;
      bKickRefresh = DM_TRUE;
    }
  }
  else if ((DM_OK == iErr) && (NULL != pstResult))
  {
    stOut = *pstResult;
  }

  for (u32I = 0u; u32I < u32Waiters; u32I++)
  {
    if (NULL != astWaiters[u32I].pfDone)
    {
      astWaiters[u32I].pfDone(DM_OK, &stOut, astWaiters[u32I].pvUser);
    }
  }
  if ((DM_TRUE == bKickRefresh) && (NULL != pstSlot) && (DM_TRUE == usage__is_inited()) &&
      (DM_TRUE == quota__vendor_supported(pcVendor)))
  {
    char acExeHint[512];
    memset(acExeHint, 0, sizeof(acExeHint));
    if (DM_TRUE == quota__vendor_is_ready(pcVendor, acExeHint, sizeof(acExeHint)))
    {
      (void)quota__schedule_refresh(pstSlot, pcVendor, acExeHint, NULL, NULL);
    }
  }
}

/* ======================== 无状态 JSON 解析已拆至 bf_svc_quota_parse.c ======================== */

static void quota__proc_on_timeout(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  bf_quota_proc_async_st *pstC = NULL;

  (void)pvUser;
  if (NULL == pstCtx)
  {
    return;
  }
  pstC = (0 == strcmp(pstCtx->acKey, "quota.probe.agy")) ? g_pstAgyAsync : g_pstCodexAsync;
  if ((NULL == pstC) || ((uint64)pstC->u32Epoch != pstCtx->u64Tag))
  {
    return;
  }
  quota__proc_async_finish(pstC, DM_TIMEOUT);
}

static void quota__schedule_timeout(dm_in bool_t bIsAgy, dm_in uint32 u32Epoch,
                                    dm_in uint32 u32TimeoutMs)
{
  bf_sched_job_req_st stReq;

  if (DM_FALSE == g_bQuotaSchedHeld)
  {
    if (DM_OK == bf_svc_sched_ensure_local())
    {
      g_bQuotaSchedHeld = DM_TRUE;
    }
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = (DM_TRUE == bIsAgy) ? "quota.probe.agy" : "quota.probe.codex";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = u32TimeoutMs;
  stReq.u32RepeatMs = 0u;
  stReq.u64Tag = (uint64)u32Epoch;
  stReq.pfCb = quota__proc_on_timeout;
  (void)sched_schedule(&stReq, NULL);
}

static void quota__proc_async_finish(dm_io bf_quota_proc_async_st *pstC, dm_in int iErr)
{
  dm_proc_st *pstProc = NULL;

  if ((NULL == pstC) || (DM_TRUE == pstC->bDone))
  {
    return;
  }
  pstC->bDone = DM_TRUE;
  (void)sched_cancel_key((DM_TRUE == pstC->bIsAgy) ? "quota.probe.agy" : "quota.probe.codex");
  if (g_pstCodexAsync == pstC)
  {
    g_pstCodexAsync = NULL;
  }
  if (g_pstAgyAsync == pstC)
  {
    g_pstAgyAsync = NULL;
  }
  pstProc = pstC->pstProc;
  pstC->pstProc = NULL;
  if (NULL != pstProc)
  {
    dm_proc_free(pstProc);
  }
  if (NULL != pstC->ppcEnv)
  {
    proc_env_free(pstC->ppcEnv);
    pstC->ppcEnv = NULL;
  }
  if (NULL != pstC->pcRxBuf)
  {
    dm_free_tag(pstC->pcRxBuf);
    pstC->pcRxBuf = NULL;
    pstC->uRxLen = 0u;
    pstC->uRxCap = 0u;
  }

  quota__finish_slot(pstC->u32Epoch, pstC->u64Gen, (DM_TRUE == pstC->bIsAgy) ? "agy" : "codex",
                     iErr, &pstC->stResult);
  dm_free_tag(pstC);
}

static bool_t quota__proc_append_rx(dm_io bf_quota_proc_async_st *pstC, dm_in const uint8 *pu8Data,
                                    dm_in uint32 u32Len, dm_in size_t uMaxBytes)
{
  if ((pstC->uRxLen + (size_t)u32Len) > uMaxBytes)
  {
    if (DM_TRUE == pstC->bIsAgy)
    {
      return DM_TRUE;
    }
    pstC->uRxLen = 0u;
    return DM_FALSE;
  }
  if ((pstC->uRxLen + (size_t)u32Len + 1u) > pstC->uRxCap)
  {
    size_t uNewCap = (0u == pstC->uRxCap) ? 4096u : (pstC->uRxCap * 2u);
    char *pcNew = NULL;
    while (uNewCap < (pstC->uRxLen + (size_t)u32Len + 1u))
    {
      uNewCap *= 2u;
    }
    pcNew = (NULL == pstC->pcRxBuf) ? (char *)dm_malloc_tag(uNewCap, DM_MEM_TAG_SCENARIO)
                                    : (char *)dm_realloc_tag(pstC->pcRxBuf, uNewCap);
    if (NULL == pcNew)
    {
      quota__proc_async_finish(pstC, DM_ALLOC);
      return DM_FALSE;
    }
    pstC->pcRxBuf = pcNew;
    pstC->uRxCap = uNewCap;
  }
  memcpy(pstC->pcRxBuf + pstC->uRxLen, pu8Data, u32Len);
  pstC->uRxLen += (size_t)u32Len;
  pstC->pcRxBuf[pstC->uRxLen] = '\0';
  return DM_TRUE;
}

static bool_t quota__codex_handle_line(dm_io bf_quota_proc_async_st *pstC, dm_in const char *pcLine,
                                       dm_in size_t uLen)
{
  dm_json_doc_t *pstDoc = dm_json_read(pcLine, uLen, BF_QUOTA_CODEX_RX_MAX, NULL);
  const dm_json_val_t *pstRoot = NULL;
  uint64 u64ID = 0u;

  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  u64ID = dm_json_u64(pstRoot, "/id", 0u);
  if ((1u == u64ID) && (DM_FALSE == pstC->bSentRead) && (NULL != pstC->pstProc))
  {
    static const char s_acRead[] =
        "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"account/rateLimits/read\",\"params\":{}}\n";
    pstC->bSentRead = DM_TRUE;
    if (DM_OK != dm_proc_write(pstC->pstProc, s_acRead, (uint32)(sizeof(s_acRead) - 1u)))
    {
      dm_json_doc_free(pstDoc);
      quota__proc_async_finish(pstC, DM_IO);
      return DM_TRUE;
    }
  }
  else if (2u == u64ID)
  {
    int iRc = usage_quota_parse_codex_app_server_json(pcLine, uLen, &pstC->stResult);
    dm_json_doc_free(pstDoc);
    quota__proc_async_finish(pstC, iRc);
    return DM_TRUE;
  }
  dm_json_doc_free(pstDoc);
  return DM_FALSE;
}

static void quota__codex_on_out(dm_in const uint8 *pu8Data, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf_quota_proc_async_st *pstC = (bf_quota_proc_async_st *)pvUser;

  if ((NULL == pstC) || (g_pstCodexAsync != pstC) || (DM_TRUE == pstC->bDone) ||
      (NULL == pu8Data) || (0u == u32Len))
  {
    return;
  }
  if (DM_FALSE == quota__proc_append_rx(pstC, pu8Data, u32Len, BF_QUOTA_CODEX_RX_MAX))
  {
    return;
  }

  while ((DM_FALSE == pstC->bDone) && (NULL != pstC->pcRxBuf) && (pstC->uRxLen > 0u))
  {
    const char *pcNl = (const char *)memchr(pstC->pcRxBuf, '\n', pstC->uRxLen);
    size_t uRawLen = 0u;
    size_t uConsume = 0u;
    size_t uLineLen = 0u;
    char *pcCopy = NULL;

    if (NULL == pcNl)
    {
      break;
    }
    uRawLen = (size_t)(pcNl - pstC->pcRxBuf);
    uConsume = uRawLen + 1u;
    uLineLen = uRawLen;
    while ((uLineLen > 0u) && ('\r' == pstC->pcRxBuf[uLineLen - 1u]))
    {
      uLineLen--;
    }
    if (uLineLen > 0u)
    {
      pcCopy = (char *)dm_malloc_tag(uLineLen + 1u, DM_MEM_TAG_SCENARIO);
      if (NULL != pcCopy)
      {
        memcpy(pcCopy, pstC->pcRxBuf, uLineLen);
        pcCopy[uLineLen] = '\0';
      }
    }
    if (uConsume >= pstC->uRxLen)
    {
      pstC->uRxLen = 0u;
      pstC->pcRxBuf[0] = '\0';
    }
    else
    {
      size_t uRem = pstC->uRxLen - uConsume;
      memmove(pstC->pcRxBuf, pstC->pcRxBuf + uConsume, uRem);
      pstC->uRxLen = uRem;
      pstC->pcRxBuf[uRem] = '\0';
    }
    if (NULL != pcCopy)
    {
      bool_t bFinished = quota__codex_handle_line(pstC, pcCopy, uLineLen);
      dm_free_tag(pcCopy);
      if ((DM_TRUE == bFinished) || (g_pstCodexAsync != pstC))
      {
        return;
      }
    }
  }
}

static void quota__codex_on_exit(dm_in int iExitCode, dm_in int iSig, dm_io void *pvUser)
{
  bf_quota_proc_async_st *pstC = (bf_quota_proc_async_st *)pvUser;
  (void)iExitCode;
  (void)iSig;
  if ((NULL == pstC) || (g_pstCodexAsync != pstC) || (DM_TRUE == pstC->bDone))
  {
    return;
  }
  quota__proc_async_finish(pstC, DM_IO);
}

static int quota__start_codex_async(dm_io bf_quota_cache_slot_st *pstSlot,
                                    dm_in const char *pcExeHint)
{
  static const char *const s_apcArgs[] = {"app-server", NULL};
  static const char s_acInit[] =
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
      "\"clientInfo\":{\"name\":\"botflow\",\"version\":\"3.1.0\"},"
      "\"capabilities\":{\"experimentalApi\":true}}}\n";
  char acExe[512];
  bf_usage_proxy_cfg_st stProxy;
  char **ppcEnv = NULL;
  dm_proc_opt_st stOpt;
  bf_quota_proc_async_st *pstC = NULL;
  int iRc = DM_OK;

  memset(acExe, 0, sizeof(acExe));
  memset(&stProxy, 0, sizeof(stProxy));
  if ((NULL != pcExeHint) && ('\0' != pcExeHint[0]))
  {
    bf_str_copy(acExe, sizeof(acExe), pcExeHint);
  }
  else if (DM_FALSE == catalog_find_bin_in_path("codex", acExe, sizeof(acExe)))
  {
    return DM_NOT_FOUND;
  }
  if (NULL != g_pfQuotaProxyGet)
  {
    (void)g_pfQuotaProxyGet(&stProxy, g_pvQuotaProxyUser);
  }
  ppcEnv = quota__build_probe_env_for_exe(&stProxy, DM_FALSE, DM_TRUE, acExe);
  dm_crypto_zero(&stProxy, sizeof(stProxy));

  pstC = (bf_quota_proc_async_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    proc_env_free(ppcEnv);
    return DM_ALLOC;
  }
  pstC->u32Epoch = g_u32QuotaEpoch;
  pstC->u64Gen = pstSlot->u64Gen;

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcExe = acExe;
  stOpt.ppcArgs = s_apcArgs;
  stOpt.ppcEnv = (const char *const *)ppcEnv;
  stOpt.bHideWindow = DM_TRUE;
  iRc = dm_proc_spawn(&stOpt, quota__codex_on_out, quota__codex_on_exit, pstC, &pstC->pstProc);
  proc_env_free(ppcEnv);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
    return iRc;
  }

  pstSlot->bInFlight = DM_TRUE;
  g_pstCodexAsync = pstC;
  quota__schedule_timeout(DM_FALSE, pstC->u32Epoch, BF_QUOTA_CODEX_TIMEOUT_MS);
  if (DM_OK != dm_proc_write(pstC->pstProc, s_acInit, (uint32)(sizeof(s_acInit) - 1u)))
  {
    quota__proc_async_finish(pstC, DM_IO);
  }
  return DM_OK;
}

/* ======================== Antigravity 异步进程探针（停机零阻塞） ======================== */

static void quota__agy_on_out(dm_in const uint8 *pu8Data, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf_quota_proc_async_st *pstC = (bf_quota_proc_async_st *)pvUser;
  if ((NULL == pstC) || (g_pstAgyAsync != pstC) || (DM_TRUE == pstC->bDone) || (NULL == pu8Data) ||
      (0u == u32Len))
  {
    return;
  }
  (void)quota__proc_append_rx(pstC, pu8Data, u32Len, BF_QUOTA_AGY_OUT_CAP - 1u);
}

static int quota__agy_spawn_stage(dm_io bf_quota_proc_async_st *pstC, dm_in uint8 u8Stage);

static void quota__agy_on_exit(dm_in int iExitCode, dm_in int iSig, dm_io void *pvUser)
{
  bf_quota_proc_async_st *pstC = (bf_quota_proc_async_st *)pvUser;
  int iParseRc = DM_IO;

  (void)iExitCode;
  (void)iSig;
  if ((NULL == pstC) || (g_pstAgyAsync != pstC) || (DM_TRUE == pstC->bDone))
  {
    return;
  }
  if ((NULL != pstC->pcRxBuf) && (pstC->uRxLen > 0u))
  {
    iParseRc = usage_quota_parse_agy_json(pstC->pcRxBuf, pstC->uRxLen, &pstC->stResult);
  }
  if (DM_OK == iParseRc)
  {
    quota__proc_async_finish(pstC, DM_OK);
    return;
  }
  if ((0u == pstC->u8Stage) && (pstC->u32Epoch == g_u32QuotaEpoch))
  {
    dm_proc_st *pstOld = pstC->pstProc;
    pstC->pstProc = NULL;
    if (NULL != pstOld)
    {
      dm_proc_free(pstOld);
    }
    pstC->uRxLen = 0u;
    if (NULL != pstC->pcRxBuf)
    {
      pstC->pcRxBuf[0] = '\0';
    }
    if (DM_OK == quota__agy_spawn_stage(pstC, 1u))
    {
      return;
    }
  }
  quota__proc_async_finish(pstC, DM_IO);
}

static int quota__agy_spawn_stage(dm_io bf_quota_proc_async_st *pstC, dm_in uint8 u8Stage)
{
  static const char *const s_apcArgs1[] = {"usage", "--json", NULL};
  static const char *const s_apcArgs2[] = {"-p", "/usage", "--output-format", "json", NULL};
  dm_proc_opt_st stOpt;
  int iRc = DM_OK;

  pstC->u8Stage = u8Stage;
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcExe = pstC->acExe;
  stOpt.ppcArgs = (0u == u8Stage) ? s_apcArgs1 : s_apcArgs2;
  stOpt.ppcEnv = (const char *const *)pstC->ppcEnv;
  stOpt.u32MaxOutBytes = BF_QUOTA_AGY_OUT_CAP - 1u;
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_FALSE;
  iRc = dm_proc_spawn(&stOpt, quota__agy_on_out, quota__agy_on_exit, pstC, &pstC->pstProc);
  if (DM_OK == iRc)
  {
    quota__schedule_timeout(DM_TRUE, pstC->u32Epoch, BF_QUOTA_AGY_TIMEOUT_MS);
  }
  return iRc;
}

static int quota__start_agy_async(dm_io bf_quota_cache_slot_st *pstSlot,
                                  dm_in const char *pcExeHint)
{
  char acExe[512];
  bf_usage_proxy_cfg_st stProxy;
  bf_quota_proc_async_st *pstC = NULL;
  int iRc = DM_OK;

  memset(acExe, 0, sizeof(acExe));
  memset(&stProxy, 0, sizeof(stProxy));
  if ((NULL != pcExeHint) && ('\0' != pcExeHint[0]))
  {
    bf_str_copy(acExe, sizeof(acExe), pcExeHint);
  }
  else if (DM_FALSE == catalog_find_bin_in_path("agy", acExe, sizeof(acExe)))
  {
    return DM_NOT_FOUND;
  }
  if (NULL != g_pfQuotaProxyGet)
  {
    (void)g_pfQuotaProxyGet(&stProxy, g_pvQuotaProxyUser);
  }
  pstC = (bf_quota_proc_async_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    dm_crypto_zero(&stProxy, sizeof(stProxy));
    return DM_ALLOC;
  }
  pstC->u32Epoch = g_u32QuotaEpoch;
  pstC->u64Gen = pstSlot->u64Gen;
  pstC->bIsAgy = DM_TRUE;
  bf_str_copy(pstC->acExe, sizeof(pstC->acExe), acExe);
  pstC->ppcEnv = quota__build_probe_env_for_exe(&stProxy, DM_TRUE, DM_FALSE, acExe);
  dm_crypto_zero(&stProxy, sizeof(stProxy));

  iRc = quota__agy_spawn_stage(pstC, 0u);
  if (DM_OK != iRc)
  {
    proc_env_free(pstC->ppcEnv);
    pstC->ppcEnv = NULL;
    dm_free_tag(pstC);
    return iRc;
  }

  pstSlot->bInFlight = DM_TRUE;
  g_pstAgyAsync = pstC;
  return DM_OK;
}

static void quota__probe_work(dm_io dm_work_st *pstWork)
{
  bf_quota_probe_work_st *pstW = container_of(pstWork, bf_quota_probe_work_st, stWork);
  memset(&pstW->stResult, 0, sizeof(pstW->stResult));
  bf_str_copy(pstW->stResult.acVendor, sizeof(pstW->stResult.acVendor), pstW->acVendor);
  pstW->stResult.dRemainingRatio = -1.0;
  pstW->stResult.acDataSource[0] = '\0';

  if (0 == strcmp(pstW->acVendor, "claude"))
  {
    pstW->iRc = quota__probe_claude_work(&pstW->stProxy, &pstW->stResult);
  }
  else
  {
    pstW->iRc = BF_ACCT_E_QUOTA_UNSUPPORTED;
  }
}

static void quota__probe_after(dm_io dm_work_st *pstWork, dm_in int iStatus)
{
  bf_quota_probe_work_st *pstW = container_of(pstWork, bf_quota_probe_work_st, stWork);
  int iErr = (0 != iStatus) ? DM_IO : pstW->iRc;

  if (g_u32QuotaWorkInFlight > 0u)
  {
    g_u32QuotaWorkInFlight--;
  }
  quota__finish_slot(pstW->u32Epoch, pstW->u64Gen, pstW->acVendor, iErr, &pstW->stResult);
  dm_crypto_zero(&pstW->stProxy, sizeof(pstW->stProxy));
  dm_free_tag(pstW);
}

bool_t quota__vendor_supported(dm_in const char *pcVendor)
{
  return ((NULL != pcVendor) &&
          ((0 == strcmp(pcVendor, "agy")) || (0 == strcmp(pcVendor, "codex")) ||
           (0 == strcmp(pcVendor, "claude"))))
             ? DM_TRUE
             : DM_FALSE;
}

uint32 quota__slot_snapshot_valid(dm_out bf_quota_info_st *pastOut, dm_in uint32 u32Cap)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  for (u32I = 0u; (u32I < BF_QUOTA_SLOT_MAX) && (u32Cnt < u32Cap); u32I++)
  {
    if ((DM_TRUE == g_astQuotaCache[u32I].bUsed) &&
        (DM_TRUE == g_astQuotaCache[u32I].stInfo.bValid))
    {
      pastOut[u32Cnt++] = g_astQuotaCache[u32I].stInfo;
    }
  }
  return u32Cnt;
}

void quota__slot_hydrate(dm_in const bf_quota_info_st *pstInfo)
{
  bf_quota_cache_slot_st *pstSlot = NULL;
  if ((NULL == pstInfo) || (DM_FALSE == quota__vendor_supported(pstInfo->acVendor)))
    return;
  pstSlot = quota__slot_find(pstInfo->acVendor, DM_TRUE);
  if (NULL == pstSlot)
    return;
  pstSlot->stInfo = *pstInfo;
  pstSlot->stInfo.bInFlight = DM_FALSE;
  pstSlot->stInfo.bThrottled = DM_FALSE;
  pstSlot->stInfo.u32RetryAfterMs = 0u;
}

int quota__patrol_trigger_vendor(dm_in const char *pcVendor, dm_in int64 i64NowMs,
                                 dm_out bool_t *pbReadyOut, dm_out bool_t *pbSkippedOut)
{
  char acExeHint[512];
  bf_quota_cache_slot_st *pstSlot = NULL;

  *pbReadyOut = DM_FALSE;
  *pbSkippedOut = DM_FALSE;
  memset(acExeHint, 0, sizeof(acExeHint));
  if (DM_FALSE == quota__vendor_is_ready(pcVendor, acExeHint, sizeof(acExeHint)))
    return DM_NOT_FOUND;
  *pbReadyOut = DM_TRUE;
  pstSlot = quota__slot_find(pcVendor, DM_TRUE);
  if (NULL == pstSlot)
    return DM_ALLOC;
  if (DM_TRUE == pstSlot->bInFlight)
  {
    *pbSkippedOut = DM_TRUE;
    return DM_OK;
  }
  if ((DM_TRUE == pstSlot->stInfo.bValid) && (pstSlot->stInfo.i64UpdatedMs > 0) &&
      ((i64NowMs - pstSlot->stInfo.i64UpdatedMs) < BF_QUOTA_PATROL_FRESH_SKIP_MS) &&
      (0 != strcmp(pstSlot->stInfo.acDataSource, "exhausted")))
  {
    *pbSkippedOut = DM_TRUE;
    return DM_OK;
  }
  return quota__schedule_refresh(pstSlot, pcVendor, acExeHint, NULL, NULL);
}

static bool_t quota__vendor_is_ready(dm_in const char *pcVen, dm_out char *pcExeOut,
                                     dm_in size_t uExeCap)
{
  bf_cat_probe_item_st astProbes[BF_VENDOR_COUNT];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bHasOverride = DM_FALSE;
  bool_t bFoundProbe = DM_FALSE;

  if ((NULL != pcExeOut) && (uExeCap > 0u))
  {
    pcExeOut[0] = '\0';
  }
  if (DM_TRUE == catalog_cli_override_only_mode())
  {
    return DM_FALSE;
  }
  if (DM_FALSE == quota__vendor_supported(pcVen))
  {
    return DM_FALSE;
  }
  bHasOverride = catalog_cli_override_get(pcVen, pcExeOut, uExeCap);
  u32Cnt = catalog_probe_results_get(astProbes, BF_VENDOR_COUNT);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 != strcmp(astProbes[u32I].acVendorID, pcVen))
    {
      continue;
    }
    bFoundProbe = DM_TRUE;
    /* 未登录通道直接跳过，绝不启动无效子进程探测 */
    if (DM_TRUE == astProbes[u32I].bAuthRequired)
    {
      return DM_FALSE;
    }
    if ((DM_FALSE == astProbes[u32I].bAvailable) && (DM_FALSE == bHasOverride))
    {
      return DM_FALSE;
    }
    if ((DM_FALSE == bHasOverride) && (NULL != pcExeOut) && (uExeCap > 0u) &&
        ('\0' != astProbes[u32I].acResolvedPath[0]))
    {
      bf_str_copy(pcExeOut, uExeCap, astProbes[u32I].acResolvedPath);
    }
    return DM_TRUE;
  }

  /* 尚未跑过全局探针时：仅允许已发现二进制的通道 */
  if (DM_FALSE == bFoundProbe)
  {
    if (DM_TRUE == bHasOverride)
    {
      return DM_TRUE;
    }
    if ((0 == strcmp(pcVen, "agy")) || (0 == strcmp(pcVen, "codex")))
    {
      return catalog_find_bin_in_path(pcVen, pcExeOut, uExeCap);
    }
    if (0 == strcmp(pcVen, "claude"))
    {
      return (DM_TRUE == catalog_find_bin_in_path("claude", pcExeOut, uExeCap))
                 ? DM_TRUE
                 : catalog_find_bin_in_path("claude-agent-acp", pcExeOut, uExeCap);
    }
  }
  return bHasOverride;
}

static int quota__schedule_refresh(dm_io bf_quota_cache_slot_st *pstSlot, dm_in const char *pcVen,
                                   dm_in const char *pcExeHint, dm_in bf_usage_quota_cb pfWaiter,
                                   dm_io void *pvWaiterUser)
{
  bf_quota_probe_work_st *pstW = NULL;
  int iRc = DM_OK;

  if (NULL == pstSlot)
  {
    return DM_INVALID;
  }
  if (DM_TRUE == pstSlot->bInFlight)
  {
    if (NULL != pfWaiter)
    {
      if (pstSlot->u32WaiterCount < BF_QUOTA_WAITERS_MAX)
      {
        pstSlot->astWaiters[pstSlot->u32WaiterCount].pfDone = pfWaiter;
        pstSlot->astWaiters[pstSlot->u32WaiterCount].pvUser = pvWaiterUser;
        pstSlot->u32WaiterCount++;
      }
      else
      {
        pfWaiter(DM_OK, &pstSlot->stInfo, pvWaiterUser);
      }
    }
    return DM_OK;
  }

  if (NULL != pfWaiter)
  {
    pstSlot->astWaiters[0].pfDone = pfWaiter;
    pstSlot->astWaiters[0].pvUser = pvWaiterUser;
    pstSlot->u32WaiterCount = 1u;
  }
  else
  {
    pstSlot->u32WaiterCount = 0u;
  }

  /* BF-400: Codex 与 Agy 直接走非阻塞 dm_proc_spawn 异步探测，停机可立即强杀零等待 */
  if (0 == strcmp(pcVen, "codex"))
  {
    iRc = quota__start_codex_async(pstSlot, pcExeHint);
    if (DM_OK != iRc)
    {
      pstSlot->bInFlight = DM_FALSE;
      pstSlot->u32WaiterCount = 0u;
    }
    return iRc;
  }
  if (0 == strcmp(pcVen, "agy"))
  {
    iRc = quota__start_agy_async(pstSlot, pcExeHint);
    if (DM_OK != iRc)
    {
      pstSlot->bInFlight = DM_FALSE;
      pstSlot->u32WaiterCount = 0u;
    }
    return iRc;
  }

  pstW = (bf_quota_probe_work_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);
  if (NULL == pstW)
  {
    pstSlot->u32WaiterCount = 0u;
    return DM_ALLOC;
  }
  pstW->u32Epoch = g_u32QuotaEpoch;
  pstW->u64Gen = pstSlot->u64Gen;
  bf_str_copy(pstW->acVendor, sizeof(pstW->acVendor), pcVen);
  if ((NULL != pcExeHint) && ('\0' != pcExeHint[0]))
  {
    bf_str_copy(pstW->acExeHint, sizeof(pstW->acExeHint), pcExeHint);
  }
  if (NULL != g_pfQuotaProxyGet)
  {
    (void)g_pfQuotaProxyGet(&pstW->stProxy, g_pvQuotaProxyUser);
  }
  pstSlot->bInFlight = DM_TRUE;

  iRc = dm_queue_work(dm_default_loop(), &pstW->stWork, quota__probe_work, quota__probe_after);
  if (0 != iRc)
  {
    pstSlot->bInFlight = DM_FALSE;
    pstSlot->u32WaiterCount = 0u;
    dm_crypto_zero(&pstW->stProxy, sizeof(pstW->stProxy));
    dm_free_tag(pstW);
    return DM_IO;
  }
  g_u32QuotaWorkInFlight++;
  return DM_OK;
}

int usage_quota_prewarm_available(void)
{
  bf_cat_probe_item_st astProbes[BF_VENDOR_COUNT];
  uint32 u32Cnt = catalog_probe_results_get(astProbes, BF_VENDOR_COUNT);
  uint32 u32I = 0u;
  int64 i64Now = bf_now_utc_ms();
  int iScheduled = 0;

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    const bf_cat_probe_item_st *pstP = &astProbes[u32I];
    bf_quota_cache_slot_st *pstSlot = NULL;
    char acExeHint[512];

    if (DM_FALSE == quota__vendor_supported(pstP->acVendorID))
    {
      continue;
    }
    /* 严格跳过未登录或未安装通道，绝不启动无效子进程 */
    if ((DM_TRUE != pstP->bAvailable) || (DM_TRUE == pstP->bAuthRequired))
    {
      continue;
    }
    memset(acExeHint, 0, sizeof(acExeHint));
    if (DM_FALSE == catalog_cli_override_get(pstP->acVendorID, acExeHint, sizeof(acExeHint)))
    {
      bf_str_copy(acExeHint, sizeof(acExeHint), pstP->acResolvedPath);
    }
    pstSlot = quota__slot_find(pstP->acVendorID, DM_TRUE);
    if (NULL == pstSlot)
    {
      continue;
    }
    if ((DM_TRUE == pstSlot->bInFlight) ||
        ((DM_TRUE == pstSlot->stInfo.bValid) && (pstSlot->stInfo.i64UpdatedMs > 0) &&
         ((i64Now - pstSlot->stInfo.i64UpdatedMs) < BF_QUOTA_PATROL_FRESH_SKIP_MS) &&
         (0 != strcmp(pstSlot->stInfo.acDataSource, "exhausted"))))
    {
      continue;
    }
    if (DM_OK == quota__schedule_refresh(pstSlot, pstP->acVendorID, acExeHint, NULL, NULL))
    {
      iScheduled++;
    }
  }
  return iScheduled;
}

int usage_quota_peek_cache(dm_in const char *pcVendor, dm_out bf_quota_info_st *pstOut)
{
  const char *pcVen = ((NULL != pcVendor) && ('\0' != pcVendor[0])) ? pcVendor : "agy";
  bf_quota_cache_slot_st *pstSlot = NULL;
  int64 i64Now = bf_now_utc_ms();
  int64 i64Next = usage_quota_patrol_next_ms();
  char acExeHint[512];

  if (NULL == pstOut)
    return DM_INVALID;
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64NextPatrolMs = i64Next;

  if (DM_FALSE == quota__vendor_supported(pcVen))
  {
    bf_str_copy(pstOut->acVendor, sizeof(pstOut->acVendor), pcVen);
    pstOut->dRemainingRatio = -1.0;
    pstOut->iLastErr = BF_ACCT_E_QUOTA_UNSUPPORTED;
    return DM_OK;
  }

  pstSlot = quota__slot_find(pcVen, DM_FALSE);
  if ((NULL != pstSlot) && (DM_TRUE == pstSlot->stInfo.bValid))
  {
    *pstOut = pstSlot->stInfo;
    pstOut->bInFlight = pstSlot->bInFlight;
    pstOut->bThrottled = DM_FALSE;
    pstOut->u32RetryAfterMs = 0u;
    pstOut->i64NextPatrolMs = i64Next;
    if ((0 == strcmp(pstOut->acDataSource, "exhausted")) || (pstOut->i64UpdatedMs <= 0) ||
        ((i64Now - pstOut->i64UpdatedMs) >= BF_QUOTA_TTL_MS))
      pstOut->bStale = DM_TRUE;
    return DM_OK;
  }

  bf_str_copy(pstOut->acVendor, sizeof(pstOut->acVendor), pcVen);
  pstOut->bValid = DM_FALSE;
  pstOut->bStale = DM_TRUE;
  pstOut->bInFlight = (NULL != pstSlot) ? pstSlot->bInFlight : DM_FALSE;
  pstOut->dRemainingRatio = -1.0;
  memset(acExeHint, 0, sizeof(acExeHint));
  if (DM_FALSE == quota__vendor_is_ready(pcVen, acExeHint, sizeof(acExeHint)))
  {
    pstOut->acDataSource[0] = '\0';
    pstOut->iLastErr = (0 == strcmp(pcVen, "claude")) ? BF_ACCT_E_QUOTA_UNSUPPORTED : DM_NOT_FOUND;
    return DM_OK;
  }
  bf_str_copy(pstOut->acDataSource, sizeof(pstOut->acDataSource), "pending");
  pstOut->iLastErr = DM_OK;
  return DM_OK;
}

int usage_quota_get(dm_in const char *pcVendor, dm_in bool_t bForce, dm_in bf_usage_quota_cb pfDone,
                    dm_io void *pvUser)
{
  const char *pcVen = ((NULL != pcVendor) && ('\0' != pcVendor[0])) ? pcVendor : "agy";
  bf_quota_cache_slot_st *pstSlot = NULL;
  int64 i64Now = bf_now_utc_ms();
  char acExeHint[512];

  if (NULL == pfDone)
    return DM_INVALID;

  /* BF-866: 非强制查询严格走 0ms 纯缓存只读，绝不自动发起外部探测 */
  if (DM_FALSE == bForce)
  {
    bf_quota_info_st stPeek;
    (void)usage_quota_peek_cache(pcVen, &stPeek);
    pfDone(DM_OK, &stPeek, pvUser);
    return DM_OK;
  }

  if (DM_FALSE == quota__vendor_supported(pcVen))
  {
    bf_quota_info_st stEmpty;
    (void)usage_quota_peek_cache(pcVen, &stEmpty);
    pfDone(DM_OK, &stEmpty, pvUser);
    return DM_OK;
  }

  pstSlot = quota__slot_find(pcVen, DM_TRUE);
  memset(acExeHint, 0, sizeof(acExeHint));
  if ((NULL == pstSlot) ||
      (DM_FALSE == quota__vendor_is_ready(pcVen, acExeHint, sizeof(acExeHint))))
  {
    bf_quota_info_st stSkip;
    (void)usage_quota_peek_cache(pcVen, &stSkip);
    pfDone(DM_OK, &stSkip, pvUser);
    return DM_OK;
  }

  /* 单飞合并：已有在途探针时直接挂入等待队列 */
  if (DM_TRUE == pstSlot->bInFlight)
    return quota__schedule_refresh(pstSlot, pcVen, acExeHint, pfDone, pvUser);

  /* BF-866: 单厂商 10s 手动刷新冷却防连点风暴 */
  if ((pstSlot->i64LastManualMs > 0) &&
      ((i64Now - pstSlot->i64LastManualMs) < BF_QUOTA_MANUAL_COOLDOWN_MS))
  {
    bf_quota_info_st stThrot;
    (void)usage_quota_peek_cache(pcVen, &stThrot);
    stThrot.bThrottled = DM_TRUE;
    stThrot.u32RetryAfterMs =
        (uint32)(BF_QUOTA_MANUAL_COOLDOWN_MS - (i64Now - pstSlot->i64LastManualMs));
    pfDone(DM_OK, &stThrot, pvUser);
    return DM_OK;
  }

  pstSlot->i64LastManualMs = i64Now;
  {
    int iSchedRc = quota__schedule_refresh(pstSlot, pcVen, acExeHint, pfDone, pvUser);
    if ((DM_OK != iSchedRc) && (DM_TRUE == pstSlot->stInfo.bValid))
    {
      bf_quota_info_st stFallback;
      (void)usage_quota_peek_cache(pcVen, &stFallback);
      stFallback.bStale = DM_TRUE;
      if (0 != strcmp(stFallback.acDataSource, "exhausted"))
        bf_str_copy(stFallback.acDataSource, sizeof(stFallback.acDataSource), "estimated");
      pfDone(DM_OK, &stFallback, pvUser);
      return DM_OK;
    }
    return iSchedRc;
  }
}

void usage_quota_on_exhausted(dm_in const char *pcVendor)
{
  bf_quota_cache_slot_st *pstSlot = NULL;
  char acExeHint[512];
  uint32 u32I = 0u;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
  {
    return;
  }
  pstSlot = quota__slot_find(pcVendor, DM_TRUE);
  if (NULL == pstSlot)
  {
    return;
  }
  pstSlot->u64Gen++;
  pstSlot->stInfo.bValid = DM_TRUE;
  pstSlot->stInfo.bStale = DM_TRUE;
  pstSlot->stInfo.dRemainingRatio = 0.0;
  pstSlot->stInfo.i64UpdatedMs = 0;
  pstSlot->stInfo.i64NextPatrolMs = usage_quota_patrol_next_ms();
  pstSlot->stInfo.iLastErr = DM_OK;
  bf_str_copy(pstSlot->stInfo.acDataSource, sizeof(pstSlot->stInfo.acDataSource), "exhausted");
  for (u32I = 0u; (u32I < pstSlot->stInfo.u32BucketCount) && (u32I < BF_QUOTA_BUCKET_MAX); u32I++)
  {
    pstSlot->stInfo.astBuckets[u32I].dRemainingRatio = 0.0;
  }
  quota_patrol__on_slot_updated(&pstSlot->stInfo, DM_TRUE);

  if ((DM_TRUE != usage__is_inited()) || (DM_FALSE == quota__vendor_supported(pcVendor)))
  {
    return;
  }
  if (DM_TRUE == pstSlot->bInFlight)
  {
    pstSlot->bNeedRefreshAfterInFlight = DM_TRUE;
    return;
  }
  pstSlot->bNeedRefreshAfterInFlight = DM_FALSE;
  memset(acExeHint, 0, sizeof(acExeHint));
  if (DM_TRUE == quota__vendor_is_ready(pcVendor, acExeHint, sizeof(acExeHint)))
  {
    (void)quota__schedule_refresh(pstSlot, pcVendor, acExeHint, NULL, NULL);
  }
}
