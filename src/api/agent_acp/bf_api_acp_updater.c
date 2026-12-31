/**
 ******************************************************************************
 * @file    bf_api_acp_updater.c
 * @brief   ANOM-12: 底层 Harness（含 agy update）0 活跃轮次空闲期静默自动更新器。
 *          - 严格遵守 5 项空闲锁条件 + Windows 本厂商进程锁预排空；
 *          - M5 周期调度登记（BF-ARCH-17 合规），M1 非阻塞托管子进程执行（180s 硬超时）；
 *          - 状态原子落盘 <data_dir>/harness_updater_state.json，失败静默指数退避 1h->6h->24h；
 *          - 暴露 bf_acp__updater_set_on_settled 回调，先清 bInFlight 再通知唤醒挂起 runner。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.updater"

#include "bf_api_acp_priv.h"
#include "svc/usage/bf_catalog_gen.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BF_ACP_UPDATER_TASK_KEY "acp.harness.auto_update"
#define BF_ACP_UPDATER_INIT_DELAY_MS 600000u
#define BF_ACP_UPDATER_TICK_MS 3600000u
#define BF_ACP_UPDATER_IDLE_GRACE_MS 300000ULL
#define BF_ACP_UPDATER_SUCCESS_SEC 86400u
#define BF_ACP_UPDATER_BACKOFF1_SEC 3600u
#define BF_ACP_UPDATER_BACKOFF2_SEC 21600u
#define BF_ACP_UPDATER_BACKOFF_MAX_SEC 86400u
#define BF_ACP_UPDATER_PROC_MAX_SEC 180u
#define BF_ACP_UPDATER_TAIL_CAP 512u
#define BF_ACP_UPDATER_STATE_MAX_BYTES (256u * 1024u)
#define BF_ACP_UPDATER_VENDORS_MAX 8u
_Static_assert(BF_ACP_UPDATER_VENDORS_MAX >= BF_VENDOR_COUNT,
               "BF_ACP_UPDATER_VENDORS_MAX must cover BF_VENDOR_COUNT");

typedef enum bf_acp_updater_kind
{
  BF_ACP_UPD_NONE = 0u,       /* 显式禁自动更新：tick 跳过 + build_cmd 返 DM_FALSE，0 进程启动 */
  BF_ACP_UPD_NATIVE_CLI = 1u, /* 原生自更新：<resolved_path> update（agy 专用，100% 保持原行为） */
  BF_ACP_UPD_NPM_GLOBAL = 2u  /* npm install -g <pcNpmPkg> */
} bf_acp_updater_kind_et;

typedef struct bf_acp_updater_spec
{
  const char *pcVendor;
  bf_acp_updater_kind_et eKind;
  const char *pcNpmPkg;
} bf_acp_updater_spec_st;

typedef struct bf_acp_updater_vstate
{
  bool_t bHasRecord;
  int64 i64LastAttemptUtcMs;
  int64 i64LastOkUtcMs;
  int64 i64NextDueUtcMs;
  uint32 u32FailStreak;
  int iLastExitCode;
  char acLastErr[128];
} bf_acp_updater_vstate_st;

typedef struct bf_acp_updater_state
{
  bool_t bInited;
  bool_t bStateLoaded;
  uint32 u32SchedJobID;
  uint32 u32Gen;
  bool_t bInFlight;
  char acInFlightVendor[32];
  bf_proc_h hProc;
  uint64 u64StartMonoMs;
  int64 i64StartUtcMs;
  char acTail[BF_ACP_UPDATER_TAIL_CAP];
  size_t uTailLen;
  bf_acp_updater_vstate_st astVendors[BF_ACP_UPDATER_VENDORS_MAX];
  bf_acp_updater_settled_cb pfOnSettled;
  bf_acp_updater_test_opt_st stTestOpt;
  char acStatePathOverride[512];
} bf_acp_updater_state_st;

static const bf_acp_updater_spec_st g_astUpdaterSpecs[BF_ACP_UPDATER_VENDORS_MAX] = {
    {"agy", BF_ACP_UPD_NATIVE_CLI, NULL},
    {"claude", BF_ACP_UPD_NPM_GLOBAL, "@anthropic-ai/claude-code@latest"},
    {"codex", BF_ACP_UPD_NPM_GLOBAL, "@openai/codex@latest"},
    {"opencode", BF_ACP_UPD_NPM_GLOBAL, "opencode-ai@latest"},
    {"gemini", BF_ACP_UPD_NPM_GLOBAL, "@google/gemini-cli@latest"},
    {"deepseek", BF_ACP_UPD_NPM_GLOBAL, "@deepseek-ai/dsh@latest"},
    {"qwen", BF_ACP_UPD_NPM_GLOBAL, "@qwen-code/qwen-code@latest"},
    {"kimi", BF_ACP_UPD_NONE, NULL},
};

static bf_acp_updater_state_st g_stUpdater;

static int bf_acp__updater_vendor_index(dm_in const char *pcVendor)
{
  uint32 u32I = 0u;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
  {
    return -1;
  }
  for (u32I = 0u; u32I < BF_ACP_UPDATER_VENDORS_MAX; u32I++)
  {
    if (0 == strcmp(g_astUpdaterSpecs[u32I].pcVendor, pcVendor))
    {
      return (int)u32I;
    }
  }
  return -1;
}

static bool_t bf_acp__updater_state_path(dm_out char *pcOut, dm_in size_t uCap)
{
  int iN = 0;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  if ((DM_TRUE == g_stUpdater.stTestOpt.bEnabled) && ('\0' != g_stUpdater.acStatePathOverride[0]))
  {
    bf_str_copy(pcOut, uCap, g_stUpdater.acStatePathOverride);
    return DM_TRUE;
  }
  if ('\0' == g_stAcpMgr.acDataDir[0])
  {
    return DM_FALSE;
  }
  iN = snprintf(pcOut, uCap, "%s/harness_updater_state.json", g_stAcpMgr.acDataDir);
  if ((iN <= 0) || ((size_t)iN >= uCap))
  {
    pcOut[0] = '\0';
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void bf_acp__updater_load_state(void)
{
  char acPath[512];
  char *pcData = NULL;
  size_t uLen = 0u;
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  uint32 u32I = 0u;

  g_stUpdater.bStateLoaded = DM_TRUE;
  if (DM_TRUE != bf_acp__updater_state_path(acPath, sizeof(acPath)))
  {
    return;
  }
  if ((DM_OK != dm_fs_read_file(acPath, BF_ACP_UPDATER_STATE_MAX_BYTES, &pcData, &uLen)) ||
      (NULL == pcData))
  {
    return;
  }
  pstDoc = dm_json_read(pcData, uLen, BF_ACP_UPDATER_STATE_MAX_BYTES, &iErr);
  dm_free(pcData);
  if (NULL == pstDoc)
  {
    return;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  for (u32I = 0u; u32I < BF_ACP_UPDATER_VENDORS_MAX; u32I++)
  {
    const char *pcV = g_astUpdaterSpecs[u32I].pcVendor;
    bf_acp_updater_vstate_st *pstVs = &g_stUpdater.astVendors[u32I];
    char acPtr[96];

    (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%s/last_attempt_utc_ms", pcV);
    pstVs->i64LastAttemptUtcMs = dm_json_int(pstRoot, acPtr, 0);
    (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%s/last_ok_utc_ms", pcV);
    pstVs->i64LastOkUtcMs = dm_json_int(pstRoot, acPtr, 0);
    (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%s/next_due_utc_ms", pcV);
    pstVs->i64NextDueUtcMs = dm_json_int(pstRoot, acPtr, 0);
    (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%s/fail_streak", pcV);
    pstVs->u32FailStreak = (uint32)dm_json_u64(pstRoot, acPtr, 0u);
    (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%s/last_exit_code", pcV);
    pstVs->iLastExitCode = (int)dm_json_int(pstRoot, acPtr, 0);
    (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%s/last_err", pcV);
    bf_str_copy(pstVs->acLastErr, sizeof(pstVs->acLastErr), dm_json_str(pstRoot, acPtr, ""));
    if ((pstVs->i64LastAttemptUtcMs > 0) || (pstVs->i64NextDueUtcMs > 0) ||
        (pstVs->u32FailStreak > 0u))
    {
      pstVs->bHasRecord = DM_TRUE;
    }
  }
  dm_json_doc_free(pstDoc);
}

static void bf_acp__updater_save_state(void)
{
  char acPath[512];
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  uint32 u32Emitted = 0u;

  if (DM_TRUE != bf_acp__updater_state_path(acPath, sizeof(acPath)))
  {
    return;
  }
  if (DM_OK != bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"vendors\":{"))
  {
    dm_free_tag(pcBuf);
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_UPDATER_VENDORS_MAX; u32I++)
  {
    const bf_acp_updater_vstate_st *pstVs = &g_stUpdater.astVendors[u32I];
    char acNum[192];

    if (DM_TRUE != pstVs->bHasRecord)
    {
      continue;
    }
    if ((u32Emitted > 0u) && (DM_OK != bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",")))
    {
      dm_free_tag(pcBuf);
      return;
    }
    (void)snprintf(acNum, sizeof(acNum),
                   "\"%s\":{\"last_attempt_utc_ms\":%lld,\"last_ok_utc_ms\":%lld,"
                   "\"next_due_utc_ms\":%lld,\"fail_streak\":%u,\"last_exit_code\":%d,"
                   "\"last_err\":",
                   g_astUpdaterSpecs[u32I].pcVendor, (long long)pstVs->i64LastAttemptUtcMs,
                   (long long)pstVs->i64LastOkUtcMs, (long long)pstVs->i64NextDueUtcMs,
                   (unsigned)pstVs->u32FailStreak, pstVs->iLastExitCode);
    if ((DM_OK != bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum)) ||
        (DM_OK != bf_acp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstVs->acLastErr)) ||
        (DM_OK != bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}")))
    {
      dm_free_tag(pcBuf);
      return;
    }
    u32Emitted++;
  }
  if (DM_OK == bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}}\n"))
  {
    (void)dm_fs_write_atomic(acPath, pcBuf, uLen, 0600);
  }
  dm_free_tag(pcBuf);
}

static void bf_acp__updater_append_tail(dm_in const char *pcData, dm_in size_t uLen)
{
  size_t uMax = BF_ACP_UPDATER_TAIL_CAP - 1u;
  size_t uI = 0u;

  if ((NULL == pcData) || (0u == uLen))
  {
    return;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    char cCh = pcData[uI];
    if (('\r' == cCh) || ('\n' == cCh) || ('\t' == cCh))
    {
      cCh = ' ';
    }
    if (g_stUpdater.uTailLen >= uMax)
    {
      memmove(g_stUpdater.acTail, g_stUpdater.acTail + 1u, uMax - 1u);
      g_stUpdater.acTail[uMax - 1u] = cCh;
      g_stUpdater.acTail[uMax] = '\0';
    }
    else
    {
      g_stUpdater.acTail[g_stUpdater.uTailLen++] = cCh;
      g_stUpdater.acTail[g_stUpdater.uTailLen] = '\0';
    }
  }
}

static bool_t bf_acp__updater_is_device_idle(dm_in uint64 u64NowMonoMs)
{
  uint32 u32I = 0u;
  uint64 u64MaxLastActive = 0u;
  uint64 u64GraceMs = BF_ACP_UPDATER_IDLE_GRACE_MS;

  if ((DM_TRUE == g_stUpdater.stTestOpt.bEnabled) && (g_stUpdater.stTestOpt.u64IdleGraceMs > 0u))
  {
    u64GraceMs = g_stUpdater.stTestOpt.u64IdleGraceMs;
  }
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    const bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    if (DM_TRUE != pstP->bUsed)
    {
      continue;
    }
    if ((pstP->u32ActiveTurns > 0u) || (BF_ACP_ST_STARTING == pstP->eState) ||
        (BF_ACP_ST_HANDSHAKING == pstP->eState) || (BF_ACP_ST_STOPPING == pstP->eState))
    {
      return DM_FALSE;
    }
    if (pstP->u64LastActiveMonoMs > u64MaxLastActive)
    {
      u64MaxLastActive = pstP->u64LastActiveMonoMs;
    }
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if (DM_TRUE == g_astAcpRunners[u32I].bUsed)
    {
      return DM_FALSE;
    }
    if (DM_TRUE != pstS->bUsed)
    {
      continue;
    }
    if ((pstS->u32ActiveTurns > 0u) || (DM_TRUE == pstS->bAsyncSubagentArmed) ||
        (DM_TRUE == pstS->bAsyncStreamActive) || (0u != pstS->u64HeldAsyncPromptReqID) ||
        (BF_ACP_ST_STARTING == pstS->eState) || (BF_ACP_ST_HANDSHAKING == pstS->eState) ||
        (BF_ACP_ST_STOPPING == pstS->eState) || (DM_TRUE == pstS->bCancellingTurn) ||
        (DM_TRUE == pstS->bHandoffInFlight) || (DM_TRUE == pstS->bSilentRetireTurn))
    {
      return DM_FALSE;
    }
    if (pstS->u64LastActiveMonoMs > u64MaxLastActive)
    {
      u64MaxLastActive = pstS->u64LastActiveMonoMs;
    }
  }
  if ((u64MaxLastActive > 0u) &&
      ((u64NowMonoMs < u64MaxLastActive) || ((u64NowMonoMs - u64MaxLastActive) < u64GraceMs)))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void bf_acp__updater_drain_vendor_procs(dm_in const char *pcVendor)
{
  uint32 u32I = 0u;
  uint32 u32S = 0u;

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    if ((DM_TRUE != pstP->bUsed) || (0 != strcmp(pstP->acVendor, pcVendor)))
    {
      continue;
    }
    for (u32S = 0u; u32S < BF_ACP_SLOT_MAX; u32S++)
    {
      bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32S];
      if ((DM_TRUE == pstS->bUsed) && (pstS->u32ProcID == pstP->u32ProcID))
      {
        bf_acp__proc_detach_slot(pstS, DM_TRUE);
        bf_acp__slot_release_resources_ex(pstS, DM_FALSE);
      }
    }
    if ((DM_TRUE == pstP->bUsed) && (BF_ACP_ST_STOPPING != pstP->eState) &&
        (BF_ACP_ST_FREE != pstP->eState))
    {
      (void)bf_acp__proc_stop(pstP);
    }
  }
}

static uint32 bf_acp__updater_backoff_sec(dm_in uint32 u32Streak)
{
  uint32 u32B1 = BF_ACP_UPDATER_BACKOFF1_SEC;
  uint32 u32B2 = BF_ACP_UPDATER_BACKOFF2_SEC;
  uint32 u32BMax = BF_ACP_UPDATER_BACKOFF_MAX_SEC;

  if (DM_TRUE == g_stUpdater.stTestOpt.bEnabled)
  {
    if (g_stUpdater.stTestOpt.u32Backoff1Sec > 0u)
      u32B1 = g_stUpdater.stTestOpt.u32Backoff1Sec;
    if (g_stUpdater.stTestOpt.u32Backoff2Sec > 0u)
      u32B2 = g_stUpdater.stTestOpt.u32Backoff2Sec;
    if (g_stUpdater.stTestOpt.u32BackoffMaxSec > 0u)
      u32BMax = g_stUpdater.stTestOpt.u32BackoffMaxSec;
  }
  if (1u >= u32Streak)
  {
    return u32B1;
  }
  if (2u == u32Streak)
  {
    return u32B2;
  }
  return u32BMax;
}

static void bf_acp__updater_finish_inflight(dm_in int iExitCode, dm_in uint64 u64NowMonoMs,
                                            dm_in int64 i64NowUtcMs)
{
  char acDoneVendor[32];
  int iIdx = -1;
  bool_t bHadSpawnHook = DM_FALSE;
  bf_acp_updater_settled_cb pfCb = g_stUpdater.pfOnSettled;
  uint64 u64ElapsedMs = 0u;

  bf_str_copy(acDoneVendor, sizeof(acDoneVendor), g_stUpdater.acInFlightVendor);
  if (u64NowMonoMs >= g_stUpdater.u64StartMonoMs)
  {
    u64ElapsedMs = u64NowMonoMs - g_stUpdater.u64StartMonoMs;
  }
  bHadSpawnHook =
      ((DM_TRUE == g_stUpdater.stTestOpt.bEnabled) && (NULL != g_stUpdater.stTestOpt.pfSpawnHook))
          ? DM_TRUE
          : DM_FALSE;

  iIdx = bf_acp__updater_vendor_index(acDoneVendor);
  if (iIdx >= 0)
  {
    bf_acp_updater_vstate_st *pstVs = &g_stUpdater.astVendors[iIdx];
    pstVs->bHasRecord = DM_TRUE;
    pstVs->i64LastAttemptUtcMs = i64NowUtcMs;
    pstVs->iLastExitCode = iExitCode;
    if (0 == iExitCode)
    {
      uint32 u32OkSec = ((DM_TRUE == g_stUpdater.stTestOpt.bEnabled) &&
                         (g_stUpdater.stTestOpt.u32SuccessIntervalSec > 0u))
                            ? g_stUpdater.stTestOpt.u32SuccessIntervalSec
                            : BF_ACP_UPDATER_SUCCESS_SEC;
      pstVs->i64LastOkUtcMs = i64NowUtcMs;
      pstVs->i64NextDueUtcMs = i64NowUtcMs + (int64)u32OkSec * 1000LL;
      pstVs->u32FailStreak = 0u;
      pstVs->acLastErr[0] = '\0';
      BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "HARNESS_AUTO_UPDATE", .i64Ms = (int64)u64ElapsedMs}),
                  "vendor=%s status=ok", acDoneVendor);
    }
    else
    {
      uint32 u32BackSec = 0u;
      pstVs->u32FailStreak++;
      u32BackSec = bf_acp__updater_backoff_sec(pstVs->u32FailStreak);
      pstVs->i64NextDueUtcMs = i64NowUtcMs + (int64)u32BackSec * 1000LL;
      bf_str_copy(pstVs->acLastErr, sizeof(pstVs->acLastErr), g_stUpdater.acTail);
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "HARNESS_AUTO_UPDATE", .i32Rc = iExitCode}),
                  "vendor=%s status=fail streak=%u backoff_sec=%u tail=%.96s", acDoneVendor,
                  (unsigned)pstVs->u32FailStreak, (unsigned)u32BackSec, g_stUpdater.acTail);
    }
    bf_acp__updater_save_state();
  }

  g_stUpdater.hProc = BF_PROC_H_INVALID;
  g_stUpdater.bInFlight = DM_FALSE;
  g_stUpdater.acInFlightVendor[0] = '\0';

  if ((0 == iExitCode) && (DM_FALSE == bHadSpawnHook))
  {
    (void)catalog_probe_local_clis_ex(DM_TRUE, NULL, NULL);
  }
  if ((NULL != pfCb) && ('\0' != acDoneVendor[0]))
  {
    pfCb(acDoneVendor);
  }
}

static void bf_acp__updater_on_proc_out(dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                                        dm_io void *pvUser)
{
  uint32 u32Gen = (uint32)(uintptr_t)pvUser;

  if ((u32Gen != g_stUpdater.u32Gen) || (DM_TRUE != g_stUpdater.bInFlight))
  {
    return;
  }
  bf_acp__updater_append_tail((const char *)pu8Data, (size_t)u32Len);
}

static void bf_acp__updater_on_proc_exit(dm_in int iExitCode, dm_in int iSig, dm_io void *pvUser)
{
  uint32 u32Gen = (uint32)(uintptr_t)pvUser;
  int iEffCode = (0 != iSig) ? (128 + iSig) : iExitCode;

  if ((u32Gen != g_stUpdater.u32Gen) || (DM_TRUE != g_stUpdater.bInFlight))
  {
    return;
  }
  bf_acp__updater_finish_inflight(iEffCode, (uint64)bf_now_mono_ms(), bf_now_utc_ms());
}

static bool_t bf_acp__updater_build_cmd(dm_in const bf_acp_updater_spec_st *pstSpec,
                                        dm_in const bf_cat_probe_item_st *pstProbe,
                                        dm_out char *pcExeOut, dm_in size_t uExeCap,
                                        dm_out const char *apcArgsOut[4],
                                        dm_out uint32 *pu32ArgCntOut)
{
  if ((NULL == pstSpec) || (NULL == pstProbe) || (NULL == pcExeOut) || (0u == uExeCap) ||
      (NULL == apcArgsOut) || (NULL == pu32ArgCntOut))
  {
    return DM_FALSE;
  }
  if (BF_ACP_UPD_NONE == pstSpec->eKind)
  {
    return DM_FALSE;
  }
  if (BF_ACP_UPD_NATIVE_CLI == pstSpec->eKind)
  {
    if ('\0' == pstProbe->acResolvedPath[0])
    {
      return DM_FALSE;
    }
    bf_str_copy(pcExeOut, uExeCap, pstProbe->acResolvedPath);
    apcArgsOut[0] = "update";
    apcArgsOut[1] = NULL;
    *pu32ArgCntOut = 1u;
    return DM_TRUE;
  }
  if ((BF_ACP_UPD_NPM_GLOBAL != pstSpec->eKind) || (NULL == pstSpec->pcNpmPkg) ||
      ('\0' == pstSpec->pcNpmPkg[0]))
  {
    return DM_FALSE;
  }
  if (DM_TRUE != catalog_find_bin_in_path("npm", pcExeOut, uExeCap))
  {
    return DM_FALSE;
  }
  apcArgsOut[0] = "install";
  apcArgsOut[1] = "-g";
  apcArgsOut[2] = pstSpec->pcNpmPkg;
  apcArgsOut[3] = NULL;
  *pu32ArgCntOut = 3u;
  return DM_TRUE;
}

bool_t bf_acp__updater_resolve_cmd(dm_in const char *pcVendor,
                                   dm_in const bf_cat_probe_item_st *pstProbe,
                                   dm_out char *pcExeOut, dm_in size_t uExeCap,
                                   dm_out const char *apcArgsOut[4], dm_out uint32 *pu32ArgCntOut)
{
  int iIdx = bf_acp__updater_vendor_index(pcVendor);

  if (iIdx < 0)
  {
    return DM_FALSE;
  }
  return bf_acp__updater_build_cmd(&g_astUpdaterSpecs[iIdx], pstProbe, pcExeOut, uExeCap,
                                   apcArgsOut, pu32ArgCntOut);
}

static bool_t bf_acp__updater_spawn_real(dm_in const char *pcExe, dm_in const char *const *ppcArgs,
                                         dm_in uint32 u32ArgCnt)
{
  bf_acp_spawn_cmd_st stSpawn;
  bf_proc_spawn_opt_st stOpt;
  char acProxyUrl[256];
  char acNoProxy[256];
  char aacProxyEnv[8][320];
  const char *apcEnv[10];
  uint32 u32EnvCnt = 0u;
  bool_t bHasProxy = DM_FALSE;
  int iRc = DM_OK;

  bf_acp__prepare_spawn_cmd(pcExe, ppcArgs, u32ArgCnt, &stSpawn);
  memset(&stOpt, 0, sizeof(stOpt));
  memset(acProxyUrl, 0, sizeof(acProxyUrl));
  memset(acNoProxy, 0, sizeof(acNoProxy));
  memset(aacProxyEnv, 0, sizeof(aacProxyEnv));
  memset((void *)apcEnv, 0, sizeof(apcEnv));

  if ((NULL != g_stAcpMgr.stHooks.pfGetOutboundProxy) &&
      (DM_TRUE == g_stAcpMgr.stHooks.pfGetOutboundProxy(acProxyUrl, sizeof(acProxyUrl), acNoProxy,
                                                        sizeof(acNoProxy),
                                                        g_stAcpMgr.stHooks.pvUser)) &&
      ('\0' != acProxyUrl[0]))
  {
    bHasProxy = DM_TRUE;
    (void)snprintf(aacProxyEnv[0], sizeof(aacProxyEnv[0]), "HTTP_PROXY=%s", acProxyUrl);
    (void)snprintf(aacProxyEnv[1], sizeof(aacProxyEnv[1]), "HTTPS_PROXY=%s", acProxyUrl);
    (void)snprintf(aacProxyEnv[2], sizeof(aacProxyEnv[2]), "ALL_PROXY=%s", acProxyUrl);
    (void)snprintf(aacProxyEnv[3], sizeof(aacProxyEnv[3]), "http_proxy=%s", acProxyUrl);
    (void)snprintf(aacProxyEnv[4], sizeof(aacProxyEnv[4]), "https_proxy=%s", acProxyUrl);
    (void)snprintf(aacProxyEnv[5], sizeof(aacProxyEnv[5]), "all_proxy=%s", acProxyUrl);
    apcEnv[u32EnvCnt++] = aacProxyEnv[0];
    apcEnv[u32EnvCnt++] = aacProxyEnv[1];
    apcEnv[u32EnvCnt++] = aacProxyEnv[2];
    apcEnv[u32EnvCnt++] = aacProxyEnv[3];
    apcEnv[u32EnvCnt++] = aacProxyEnv[4];
    apcEnv[u32EnvCnt++] = aacProxyEnv[5];
    if ('\0' != acNoProxy[0])
    {
      (void)snprintf(aacProxyEnv[6], sizeof(aacProxyEnv[6]), "NO_PROXY=%s", acNoProxy);
      (void)snprintf(aacProxyEnv[7], sizeof(aacProxyEnv[7]), "no_proxy=%s", acNoProxy);
      apcEnv[u32EnvCnt++] = aacProxyEnv[6];
      apcEnv[u32EnvCnt++] = aacProxyEnv[7];
    }
    apcEnv[u32EnvCnt] = NULL;
  }

  stOpt.pcLabel = "acp.harness.updater";
  stOpt.pcProgram = stSpawn.pcProgram;
  stOpt.ppcArgs = stSpawn.apcArgs;
  stOpt.ppcEnvAdd = (DM_TRUE == bHasProxy) ? apcEnv : NULL;
  stOpt.u8Kind = BF_PROC_ONESHOT;
  stOpt.bPty = DM_FALSE;
  stOpt.u32MaxSec = BF_ACP_UPDATER_PROC_MAX_SEC;
  stOpt.pfOut = bf_acp__updater_on_proc_out;
  stOpt.pfExit = bf_acp__updater_on_proc_exit;
  stOpt.pvUser = (void *)(uintptr_t)g_stUpdater.u32Gen;

  iRc = proc_spawn_managed(&stOpt, &g_stUpdater.hProc);
  if (DM_TRUE == bHasProxy)
  {
    dm_crypto_zero(acProxyUrl, sizeof(acProxyUrl));
    dm_crypto_zero(aacProxyEnv, sizeof(aacProxyEnv));
  }
  return (DM_OK == iRc) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_acp__updater_launch_vendor(dm_in const bf_acp_updater_spec_st *pstSpec,
                                            dm_in const bf_cat_probe_item_st *pstProbe,
                                            dm_in uint64 u64NowMonoMs, dm_in int64 i64NowUtcMs)
{
  char acExe[512];
  const char *apcArgs[4];
  uint32 u32ArgCnt = 0u;

  memset(acExe, 0, sizeof(acExe));
  memset((void *)apcArgs, 0, sizeof(apcArgs));
  if (DM_TRUE != bf_acp__updater_resolve_cmd(pstSpec->pcVendor, pstProbe, acExe, sizeof(acExe),
                                             apcArgs, &u32ArgCnt))
  {
    return DM_FALSE;
  }

  bf_acp__updater_drain_vendor_procs(pstSpec->pcVendor);

  g_stUpdater.u32Gen++;
  g_stUpdater.bInFlight = DM_TRUE;
  bf_str_copy(g_stUpdater.acInFlightVendor, sizeof(g_stUpdater.acInFlightVendor),
              pstSpec->pcVendor);
  g_stUpdater.hProc = BF_PROC_H_INVALID;
  g_stUpdater.u64StartMonoMs = u64NowMonoMs;
  g_stUpdater.i64StartUtcMs = i64NowUtcMs;
  g_stUpdater.uTailLen = 0u;
  g_stUpdater.acTail[0] = '\0';

  if ((DM_TRUE == g_stUpdater.stTestOpt.bEnabled) && (NULL != g_stUpdater.stTestOpt.pfSpawnHook))
  {
    int iExitCode = 0;
    char acTail[BF_ACP_UPDATER_TAIL_CAP];
    int iHookRc = DM_OK;

    memset(acTail, 0, sizeof(acTail));
    iHookRc =
        g_stUpdater.stTestOpt.pfSpawnHook(pstSpec->pcVendor, acExe, apcArgs, u32ArgCnt, &iExitCode,
                                          acTail, sizeof(acTail), g_stUpdater.stTestOpt.pvUser);
    if ('\0' != acTail[0])
    {
      bf_acp__updater_append_tail(acTail, strlen(acTail));
    }
    if (DM_OK != iHookRc)
    {
      bf_acp__updater_finish_inflight(-1, u64NowMonoMs, i64NowUtcMs);
      return DM_FALSE;
    }
    bf_acp__updater_finish_inflight(iExitCode, u64NowMonoMs, i64NowUtcMs);
    return DM_TRUE;
  }

  if (DM_TRUE != bf_acp__updater_spawn_real(acExe, apcArgs, u32ArgCnt))
  {
    bf_acp__updater_append_tail("spawn_failed", 12u);
    bf_acp__updater_finish_inflight(-1, u64NowMonoMs, i64NowUtcMs);
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void bf_acp__updater_on_sched_fire(dm_in const bf_sched_fire_ctx_st *pstCtx,
                                          dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
  if ((DM_TRUE == g_stAcpMgr.bInited) && (DM_TRUE == g_stUpdater.bInited))
  {
    (void)bf_acp__updater_tick_now((uint64)bf_now_mono_ms(), bf_now_utc_ms());
  }
}

void bf_acp__updater_init(void)
{
  bf_sched_job_req_st stReq;

  if (DM_TRUE == g_stUpdater.bInited)
  {
    return;
  }
  g_stUpdater.bInited = DM_TRUE;
  g_stUpdater.bStateLoaded = DM_FALSE;
  g_stUpdater.bInFlight = DM_FALSE;
  g_stUpdater.acInFlightVendor[0] = '\0';
  g_stUpdater.hProc = BF_PROC_H_INVALID;
  g_stUpdater.uTailLen = 0u;
  g_stUpdater.acTail[0] = '\0';
  memset(g_stUpdater.astVendors, 0, sizeof(g_stUpdater.astVendors));

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = BF_ACP_UPDATER_TASK_KEY;
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = BF_ACP_UPDATER_INIT_DELAY_MS;
  stReq.u32RepeatMs = 3600000u;
  stReq.pfCb = bf_acp__updater_on_sched_fire;
  (void)sched_schedule(&stReq, &g_stUpdater.u32SchedJobID);
}

void bf_acp__updater_fini(void)
{
  g_stUpdater.u32Gen++;
  if (0u != g_stUpdater.u32SchedJobID)
  {
    (void)sched_cancel(g_stUpdater.u32SchedJobID);
    g_stUpdater.u32SchedJobID = 0u;
  }
  if (BF_PROC_H_INVALID != g_stUpdater.hProc)
  {
    (void)proc_kill(g_stUpdater.hProc);
    g_stUpdater.hProc = BF_PROC_H_INVALID;
  }
  g_stUpdater.bInFlight = DM_FALSE;
  g_stUpdater.acInFlightVendor[0] = '\0';
  g_stUpdater.uTailLen = 0u;
  g_stUpdater.acTail[0] = '\0';
  g_stUpdater.bStateLoaded = DM_FALSE;
  g_stUpdater.bInited = DM_FALSE;
  g_stUpdater.pfOnSettled = NULL;
  memset(g_stUpdater.astVendors, 0, sizeof(g_stUpdater.astVendors));
  memset(&g_stUpdater.stTestOpt, 0, sizeof(g_stUpdater.stTestOpt));
  g_stUpdater.acStatePathOverride[0] = '\0';
}

bool_t bf_acp__updater_is_vendor_busy(dm_in const char *pcVendor)
{
  if ((DM_TRUE != g_stUpdater.bInFlight) || (NULL == pcVendor) || ('\0' == pcVendor[0]))
  {
    return DM_FALSE;
  }
  return (0 == strcmp(g_stUpdater.acInFlightVendor, pcVendor)) ? DM_TRUE : DM_FALSE;
}

void bf_acp__updater_set_on_settled(dm_in bf_acp_updater_settled_cb pfCb)
{
  g_stUpdater.pfOnSettled = pfCb;
}

void bf_acp__updater_set_test_hooks(dm_in const bf_acp_updater_test_opt_st *pstOpt)
{
  memset(&g_stUpdater.stTestOpt, 0, sizeof(g_stUpdater.stTestOpt));
  g_stUpdater.acStatePathOverride[0] = '\0';
  g_stUpdater.bStateLoaded = DM_FALSE;
  if ((NULL == pstOpt) || (DM_TRUE != pstOpt->bEnabled))
  {
    return;
  }
  g_stUpdater.stTestOpt = *pstOpt;
  if ((NULL != pstOpt->pcStatePathOpt) && ('\0' != pstOpt->pcStatePathOpt[0]))
  {
    bf_str_copy(g_stUpdater.acStatePathOverride, sizeof(g_stUpdater.acStatePathOverride),
                pstOpt->pcStatePathOpt);
    g_stUpdater.stTestOpt.pcStatePathOpt = g_stUpdater.acStatePathOverride;
  }
}

uint32 bf_acp__updater_tick_now(dm_in uint64 u64NowMonoMs, dm_in int64 i64NowUtcMs)
{
  bf_cat_probe_item_st astProbes[BF_ACP_UPDATER_VENDORS_MAX];
  uint32 u32ProbeCnt = 0u;
  uint32 u32I = 0u;
  uint32 u32P = 0u;

  if (DM_TRUE == catalog_cli_override_only_mode())
  {
    return 0u;
  }
  if (DM_TRUE == g_stUpdater.bInFlight)
  {
    return 0u;
  }
  if (DM_TRUE != bf_acp__updater_is_device_idle(u64NowMonoMs))
  {
    return 0u;
  }
  if (DM_TRUE != g_stUpdater.bStateLoaded)
  {
    bf_acp__updater_load_state();
  }
  memset(astProbes, 0, sizeof(astProbes));
  u32ProbeCnt = catalog_probe_results_get(astProbes, (uint32)ARRAY_SIZE(astProbes));
  if (0u == u32ProbeCnt)
  {
    return 0u;
  }

  for (u32I = 0u; u32I < BF_ACP_UPDATER_VENDORS_MAX; u32I++)
  {
    const bf_acp_updater_spec_st *pstSpec = &g_astUpdaterSpecs[u32I];
    const bf_acp_updater_vstate_st *pstVs = &g_stUpdater.astVendors[u32I];
    const bf_cat_probe_item_st *pstMatch = NULL;
    char acCustom[512];

    if (BF_ACP_UPD_NONE == pstSpec->eKind)
    {
      continue;
    }

    if ((DM_TRUE == pstVs->bHasRecord) && (pstVs->i64NextDueUtcMs > i64NowUtcMs))
    {
      continue;
    }
    for (u32P = 0u; u32P < u32ProbeCnt; u32P++)
    {
      if (0 == strcmp(astProbes[u32P].acVendorID, pstSpec->pcVendor))
      {
        pstMatch = &astProbes[u32P];
        break;
      }
    }
    if ((NULL == pstMatch) || (DM_TRUE != pstMatch->bAvailable) ||
        ('\0' != pstMatch->acCustomPath[0]))
    {
      continue;
    }
    memset(acCustom, 0, sizeof(acCustom));
    if ((DM_TRUE == catalog_cli_override_get(pstSpec->pcVendor, acCustom, sizeof(acCustom))) &&
        ('\0' != acCustom[0]))
    {
      continue;
    }
    if (DM_TRUE == bf_acp__updater_launch_vendor(pstSpec, pstMatch, u64NowMonoMs, i64NowUtcMs))
    {
      return 1u;
    }
  }
  return 0u;
}
