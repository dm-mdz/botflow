/**
 ******************************************************************************
 * @file    bf_biz_cluster_cooldown.c
 * @brief   BF-620 L3 易失内存可恢复定时冷却唯一真相源（零永久封禁、零堆分配、
 *          单调钟到期自动驱逐 + 人工/成功自动恢复）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.cooldown"

#include "bf_biz_cluster_priv.h"

#include <string.h>

#define BF_CL_COOLDOWN_MAX 64u
#define BF_CL_CD_DEF_QUOTA_SEC 1800u
#define BF_CL_CD_DEF_RATELIMIT_SEC 300u
#define BF_CL_CD_DEF_AUTH_SEC 1800u
#define BF_CL_CD_DEF_MAX_SEC 86400u
#define BF_CL_CD_DEF_MIN_MS 10000u

typedef struct bf__cl_cooldown_slot
{
  bool_t bUsed;
  bf_cluster_cooldown_info_st stInfo;
} bf__cl_cooldown_slot_st;

static bf__cl_cooldown_slot_st g_astCooldowns[BF_CL_COOLDOWN_MAX];
static bf_cluster_cooldown_cfg_st g_stCooldownCfg = {
    BF_CL_CD_DEF_QUOTA_SEC, BF_CL_CD_DEF_RATELIMIT_SEC, BF_CL_CD_DEF_AUTH_SEC,
    BF_CL_CD_DEF_MAX_SEC,   BF_CL_CD_DEF_MIN_MS,
};
static bf_dfx_rl_bucket_st g_stCooldownClearRlBkt;

static void bf__cd_emit_event(dm_in const char *pcEvent, dm_in const char *pcDev,
                              dm_in const char *pcVendor, dm_in const char *pcErrCode,
                              dm_in uint32 u32RemainingSec, dm_in int64 i64ResetAtMs,
                              dm_in uint32 u32Cleared)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstO = NULL;

  if (NULL == pstDoc)
  {
    return;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  if ((NULL != pcDev) && ('\0' != pcDev[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "device_id", pcDev);
  }
  if ((NULL != pcVendor) && ('\0' != pcVendor[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "vendor", pcVendor);
  }
  if ((NULL != pcErrCode) && ('\0' != pcErrCode[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "error_code", pcErrCode);
  }
  if (u32RemainingSec > 0u)
  {
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "remaining_sec", (int64)u32RemainingSec);
  }
  if (i64ResetAtMs > 0)
  {
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "reset_at_ms", i64ResetAtMs);
  }
  if (u32Cleared > 0u)
  {
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "cleared", (int64)u32Cleared);
  }
  bf__cluster_emit_mut_doc(BF_CLUSTER_TOPIC_DEV, pcEvent, pstDoc);
}

static void bf__cd_evict_expired(dm_in uint64 u64NowMonoMs)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_CL_COOLDOWN_MAX; u32I++)
  {
    bf__cl_cooldown_slot_st *pstS = &g_astCooldowns[u32I];
    if ((DM_TRUE == pstS->bUsed) && (u64NowMonoMs >= pstS->stInfo.u64ExpireMonoMs))
    {
      char acDev[BF_CLUSTER_DEV_ID_CAP];
      char acVendor[32];
      bf_str_copy(acDev, sizeof(acDev), pstS->stInfo.acDeviceID);
      bf_str_copy(acVendor, sizeof(acVendor), pstS->stInfo.acVendor);
      memset(pstS, 0, sizeof(*pstS));
      BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "VENDOR_COOLDOWN_EXPIRED"}), "dev=%s vendor=%s", acDev,
                   acVendor);
      bf__cd_emit_event("cooldown_expired", acDev, acVendor, NULL, 0u, 0, 0u);
    }
  }
}

static uint32 bf__cd_default_ttl_sec(dm_in const char *pcErrCode)
{
  if ((NULL != pcErrCode) && (0 == strcmp(pcErrCode, "RATE_LIMIT_HARD")))
  {
    return (g_stCooldownCfg.u32RateLimitTtlSec > 0u) ? g_stCooldownCfg.u32RateLimitTtlSec
                                                     : BF_CL_CD_DEF_RATELIMIT_SEC;
  }
  if ((NULL != pcErrCode) && (0 == strcmp(pcErrCode, "AUTH_REQUIRED")))
  {
    return (g_stCooldownCfg.u32AuthTtlSec > 0u) ? g_stCooldownCfg.u32AuthTtlSec
                                                : BF_CL_CD_DEF_AUTH_SEC;
  }
  return (g_stCooldownCfg.u32QuotaTtlSec > 0u) ? g_stCooldownCfg.u32QuotaTtlSec
                                               : BF_CL_CD_DEF_QUOTA_SEC;
}

void bf_cluster_cooldown_set_cfg(dm_in const bf_cluster_cooldown_cfg_st *pstCfg)
{
  if (NULL == pstCfg)
  {
    g_stCooldownCfg.u32QuotaTtlSec = BF_CL_CD_DEF_QUOTA_SEC;
    g_stCooldownCfg.u32RateLimitTtlSec = BF_CL_CD_DEF_RATELIMIT_SEC;
    g_stCooldownCfg.u32AuthTtlSec = BF_CL_CD_DEF_AUTH_SEC;
    g_stCooldownCfg.u32MaxTtlSec = BF_CL_CD_DEF_MAX_SEC;
    g_stCooldownCfg.u32MinTtlMs = BF_CL_CD_DEF_MIN_MS;
    return;
  }
  if (pstCfg->u32QuotaTtlSec > 0u)
  {
    g_stCooldownCfg.u32QuotaTtlSec = pstCfg->u32QuotaTtlSec;
  }
  if (pstCfg->u32RateLimitTtlSec > 0u)
  {
    g_stCooldownCfg.u32RateLimitTtlSec = pstCfg->u32RateLimitTtlSec;
  }
  if (pstCfg->u32AuthTtlSec > 0u)
  {
    g_stCooldownCfg.u32AuthTtlSec = pstCfg->u32AuthTtlSec;
  }
  if (pstCfg->u32MaxTtlSec > 0u)
  {
    g_stCooldownCfg.u32MaxTtlSec = pstCfg->u32MaxTtlSec;
  }
  if (pstCfg->u32MinTtlMs > 0u)
  {
    g_stCooldownCfg.u32MinTtlMs = pstCfg->u32MinTtlMs;
  }
}

void bf_cluster_cooldown_get_cfg(dm_out bf_cluster_cooldown_cfg_st *pstOut)
{
  if (NULL == pstOut)
  {
    return;
  }
  *pstOut = g_stCooldownCfg;
}

void bf_cluster_cooldown_mark(dm_in const char *pcDeviceID, dm_in const char *pcVendor,
                              dm_in const char *pcErrCode, dm_in const char *pcDetailOpt,
                              dm_in uint32 u32TtlMs, dm_in int64 i64ResetAtUtcMsOpt,
                              dm_in const char *pcTtlSourceOpt)
{
  uint64 u64NowMono = 0u;
  int64 i64NowUtc = 0;
  uint64 u64MinMs = 0u;
  uint64 u64MaxMs = 0u;
  uint64 u64TtlMs = 0u;
  int64 i64ResetUtc = 0;
  uint32 u32I = 0u;
  bf__cl_cooldown_slot_st *pstSlot = NULL;
  bf__cl_cooldown_slot_st *pstOldest = NULL;

  if ((NULL == pcDeviceID) || ('\0' == pcDeviceID[0]) || (NULL == pcVendor) ||
      ('\0' == pcVendor[0]))
  {
    return;
  }
  u64NowMono = bf__cluster_now_mono_ms();
  i64NowUtc = bf__cluster_now_wall_ms();
  bf__cd_evict_expired(u64NowMono);

  u64MinMs = (g_stCooldownCfg.u32MinTtlMs > 0u) ? (uint64)g_stCooldownCfg.u32MinTtlMs
                                                : (uint64)BF_CL_CD_DEF_MIN_MS;
  u64MaxMs = (uint64)((g_stCooldownCfg.u32MaxTtlSec > 0u) ? g_stCooldownCfg.u32MaxTtlSec
                                                          : BF_CL_CD_DEF_MAX_SEC) *
             1000ull;
  if (u64MaxMs < u64MinMs)
  {
    u64MaxMs = u64MinMs;
  }

  if (u32TtlMs > 0u)
  {
    u64TtlMs = (uint64)u32TtlMs;
  }
  else if ((i64ResetAtUtcMsOpt > 0) && (i64ResetAtUtcMsOpt > i64NowUtc))
  {
    u64TtlMs = (uint64)(i64ResetAtUtcMsOpt - i64NowUtc);
  }
  else
  {
    u64TtlMs = (uint64)bf__cd_default_ttl_sec(pcErrCode) * 1000ull;
  }
  if (u64TtlMs < u64MinMs)
  {
    u64TtlMs = u64MinMs;
  }
  if (u64TtlMs > u64MaxMs)
  {
    u64TtlMs = u64MaxMs;
  }

  if ((i64ResetAtUtcMsOpt > i64NowUtc) && ((uint64)(i64ResetAtUtcMsOpt - i64NowUtc) <= u64MaxMs))
  {
    i64ResetUtc = i64ResetAtUtcMsOpt;
  }
  else
  {
    i64ResetUtc = i64NowUtc + (int64)u64TtlMs;
  }

  for (u32I = 0u; u32I < BF_CL_COOLDOWN_MAX; u32I++)
  {
    bf__cl_cooldown_slot_st *pstS = &g_astCooldowns[u32I];
    if (DM_TRUE == pstS->bUsed)
    {
      if ((0 == strcmp(pstS->stInfo.acDeviceID, pcDeviceID)) &&
          (0 == strcmp(pstS->stInfo.acVendor, pcVendor)))
      {
        pstSlot = pstS;
        break;
      }
      if ((NULL == pstOldest) || (pstS->stInfo.u64ExpireMonoMs < pstOldest->stInfo.u64ExpireMonoMs))
      {
        pstOldest = pstS;
      }
    }
    else if (NULL == pstSlot)
    {
      pstSlot = pstS;
    }
  }
  if (NULL == pstSlot)
  {
    pstSlot = pstOldest;
  }
  if (NULL == pstSlot)
  {
    return;
  }
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  bf_str_copy(pstSlot->stInfo.acDeviceID, sizeof(pstSlot->stInfo.acDeviceID), pcDeviceID);
  bf_str_copy(pstSlot->stInfo.acVendor, sizeof(pstSlot->stInfo.acVendor), pcVendor);
  bf_str_copy(pstSlot->stInfo.acErrCode, sizeof(pstSlot->stInfo.acErrCode),
              ((NULL != pcErrCode) && ('\0' != pcErrCode[0])) ? pcErrCode : "QUOTA_EXHAUSTED");
  bf_str_copy(pstSlot->stInfo.acDetail, sizeof(pstSlot->stInfo.acDetail),
              (NULL != pcDetailOpt) ? pcDetailOpt : "");
  bf_str_copy(pstSlot->stInfo.acTtlSource, sizeof(pstSlot->stInfo.acTtlSource),
              ((NULL != pcTtlSourceOpt) && ('\0' != pcTtlSourceOpt[0])) ? pcTtlSourceOpt
                                                                        : "default_ttl");
  pstSlot->stInfo.u64MarkedMonoMs = u64NowMono;
  pstSlot->stInfo.u64ExpireMonoMs = u64NowMono + u64TtlMs;
  pstSlot->stInfo.i64ResetAtUtcMs = i64ResetUtc;
  pstSlot->stInfo.u32RemainingSec = (uint32)((u64TtlMs + 999ull) / 1000ull);
  BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "VENDOR_COOLDOWN_MARKED", .i64Ms = (int64)u64TtlMs}),
              "dev=%s vendor=%s err=%s src=%s", pcDeviceID, pcVendor, pstSlot->stInfo.acErrCode,
              pstSlot->stInfo.acTtlSource);
  bf__cd_emit_event("cooldown_marked", pcDeviceID, pcVendor, pstSlot->stInfo.acErrCode,
                    pstSlot->stInfo.u32RemainingSec, i64ResetUtc, 0u);
}

bool_t bf_cluster_cooldown_check(dm_in const char *pcDeviceID, dm_in const char *pcVendor,
                                 dm_out bf_cluster_cooldown_info_st *pstOutOpt)
{
  uint64 u64NowMono = 0u;
  uint32 u32I = 0u;

  if (NULL != pstOutOpt)
  {
    memset(pstOutOpt, 0, sizeof(*pstOutOpt));
  }
  if ((NULL == pcDeviceID) || ('\0' == pcDeviceID[0]) || (NULL == pcVendor) ||
      ('\0' == pcVendor[0]))
  {
    return DM_FALSE;
  }
  u64NowMono = bf__cluster_now_mono_ms();
  bf__cd_evict_expired(u64NowMono);
  for (u32I = 0u; u32I < BF_CL_COOLDOWN_MAX; u32I++)
  {
    bf__cl_cooldown_slot_st *pstS = &g_astCooldowns[u32I];
    if ((DM_TRUE == pstS->bUsed) && (0 == strcmp(pstS->stInfo.acDeviceID, pcDeviceID)) &&
        (0 == strcmp(pstS->stInfo.acVendor, pcVendor)))
    {
      uint64 u64RemMs = (pstS->stInfo.u64ExpireMonoMs > u64NowMono)
                            ? (pstS->stInfo.u64ExpireMonoMs - u64NowMono)
                            : 0u;
      pstS->stInfo.u32RemainingSec = (uint32)((u64RemMs + 999ull) / 1000ull);
      if (0u == pstS->stInfo.u32RemainingSec)
      {
        pstS->stInfo.u32RemainingSec = 1u;
      }
      if (NULL != pstOutOpt)
      {
        *pstOutOpt = pstS->stInfo;
      }
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

uint32 bf_cluster_cooldown_clear(dm_in const char *pcDeviceID, dm_in const char *pcVendorOpt)
{
  uint32 u32I = 0u;
  uint32 u32Cleared = 0u;
  bool_t bAllVendors = ((NULL == pcVendorOpt) || ('\0' == pcVendorOpt[0])) ? DM_TRUE : DM_FALSE;

  if ((NULL == pcDeviceID) || ('\0' == pcDeviceID[0]))
  {
    return 0u;
  }
  for (u32I = 0u; u32I < BF_CL_COOLDOWN_MAX; u32I++)
  {
    bf__cl_cooldown_slot_st *pstS = &g_astCooldowns[u32I];
    if ((DM_TRUE == pstS->bUsed) && (0 == strcmp(pstS->stInfo.acDeviceID, pcDeviceID)) &&
        ((DM_TRUE == bAllVendors) || (0 == strcmp(pstS->stInfo.acVendor, pcVendorOpt))))
    {
      memset(pstS, 0, sizeof(*pstS));
      u32Cleared++;
    }
  }
  if (u32Cleared > 0u)
  {
    BF_DFX_INFO_RL(&g_stCooldownClearRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "VENDOR_COOLDOWN_CLEARED"}),
                   "dev=%s vendor=%s count=%u", pcDeviceID,
                   (DM_TRUE == bAllVendors) ? "*" : pcVendorOpt, (unsigned)u32Cleared);
    bf__cd_emit_event("cooldown_cleared", pcDeviceID, (DM_TRUE == bAllVendors) ? "" : pcVendorOpt,
                      NULL, 0u, 0, u32Cleared);
  }
  return u32Cleared;
}

uint32 bf_cluster_cooldown_list(dm_out bf_cluster_cooldown_info_st *pastOut, dm_in uint32 u32Cap)
{
  uint64 u64NowMono = bf__cluster_now_mono_ms();
  uint32 u32I = 0u;
  uint32 u32Out = 0u;

  bf__cd_evict_expired(u64NowMono);
  for (u32I = 0u; u32I < BF_CL_COOLDOWN_MAX; u32I++)
  {
    bf__cl_cooldown_slot_st *pstS = &g_astCooldowns[u32I];
    if (DM_TRUE == pstS->bUsed)
    {
      uint64 u64RemMs = (pstS->stInfo.u64ExpireMonoMs > u64NowMono)
                            ? (pstS->stInfo.u64ExpireMonoMs - u64NowMono)
                            : 0u;
      pstS->stInfo.u32RemainingSec = (uint32)((u64RemMs + 999ull) / 1000ull);
      if (0u == pstS->stInfo.u32RemainingSec)
      {
        pstS->stInfo.u32RemainingSec = 1u;
      }
      if ((NULL != pastOut) && (u32Out < u32Cap))
      {
        pastOut[u32Out] = pstS->stInfo;
        u32Out++;
      }
      else if (NULL == pastOut)
      {
        u32Out++;
      }
    }
  }
  return u32Out;
}

void bf_cluster_cooldown_reset_all(void)
{
  memset(g_astCooldowns, 0, sizeof(g_astCooldowns));
  bf_cluster_cooldown_set_cfg(NULL);
}
