/* T4-ISS-06 / BF-1084: Dual-Utilization & Throughput SSOT, JSON & TOPIC_TASK(7) push. */
#define DM_LOG_MOD "biz.chat.util"
#include "bf_biz_chat_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"
#include "svc/push/bf_svc_push.h"
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BF_UTIL_TOPIC_TASK 7u
#define BF_UTIL_LAST_SLOTS 64u
#define BF_UTIL_HOUR_MS 3600000LL
#define BF_UTIL_DAY_MS 86400000LL
#define BF_UTIL_WEEK_MS 604800000LL
#define BF_UTIL_PCT(b, t)                                                                          \
  ((t) > 0u                                                                                        \
       ? ((((b) * 100u + ((t) / 2u)) / (t)) > 100u ? 100u : (((b) * 100u + ((t) / 2u)) / (t)))     \
       : 0u)

typedef struct bf__tp_acc
{
  uint32 u32Accepted;
  uint32 u32TopLevel;
  uint32 u32Subtask;
  uint32 u32FirstPass;
  uint32 u32LeadCount;
  int64 i64LeadSumMs;
} bf__tp_acc_st;

typedef struct bf__tp_cache_slot
{
  bool_t bValid;
  int64 i64ProjID;
  int64 i64TodayStartMs;
  bf_proj_throughput_st stTp;
} bf__tp_cache_slot_st;

typedef struct bf__util_emit_job
{
  int64 i64ProjID, i64BotID;
  bool_t bForceEmit;
  bf_proj_utilization_st stUtil;
  bf_jbuf_st stJson;
  bf_chat_raw_json_cb pfDone;
  void *pvUser;
} bf__util_emit_job_st;
static dm_once_t s_stUtilCacheOnce = DM_ONCE_INIT;
static dm_mutex_t s_stUtilCacheMu;
static int64 s_ai64UtilPid[BF_UTIL_LAST_SLOTS];
static uint32 s_aau32UtilTup[BF_UTIL_LAST_SLOTS][4];
static bf__tp_cache_slot_st s_astTpCache[BF_UTIL_LAST_SLOTS];
static uint32 s_u32TpCacheEvict = 0u;

static void util__cache_mu_init(void)
{
  (void)dm_mutex_init(&s_stUtilCacheMu);
}

static void util__cache_lock(void)
{
  dm_once(&s_stUtilCacheOnce, util__cache_mu_init);
  dm_mutex_lock(&s_stUtilCacheMu);
}

static void util__cache_unlock(void)
{
  dm_mutex_unlock(&s_stUtilCacheMu);
}

static void util__tp_cache_invalidate(dm_in int64 i64ProjID)
{
  uint32 u32I = 0u;

  util__cache_lock();
  if (i64ProjID <= 0)
  {
    memset(s_astTpCache, 0, sizeof(s_astTpCache));
  }
  else
  {
    for (u32I = 0u; u32I < BF_UTIL_LAST_SLOTS; u32I++)
    {
      if ((DM_TRUE == s_astTpCache[u32I].bValid) && (s_astTpCache[u32I].i64ProjID == i64ProjID))
        s_astTpCache[u32I].bValid = DM_FALSE;
    }
  }
  util__cache_unlock();
}

static bool_t util__tp_cache_get(dm_in int64 i64ProjID, dm_in int64 i64TodayStartMs,
                                 dm_out bf_proj_throughput_st *pstOut)
{
  uint32 u32I = 0u;
  bool_t bHit = DM_FALSE;

  util__cache_lock();
  for (u32I = 0u; u32I < BF_UTIL_LAST_SLOTS; u32I++)
  {
    if ((DM_TRUE == s_astTpCache[u32I].bValid) && (s_astTpCache[u32I].i64ProjID == i64ProjID) &&
        (s_astTpCache[u32I].i64TodayStartMs == i64TodayStartMs))
    {
      *pstOut = s_astTpCache[u32I].stTp;
      bHit = DM_TRUE;
      break;
    }
  }
  util__cache_unlock();
  return bHit;
}

static void util__tp_cache_put(dm_in int64 i64ProjID, dm_in int64 i64TodayStartMs,
                               dm_in const bf_proj_throughput_st *pstTp)
{
  uint32 u32I = 0u;
  int32 i32Slot = -1;

  util__cache_lock();
  for (u32I = 0u; u32I < BF_UTIL_LAST_SLOTS; u32I++)
  {
    if ((DM_TRUE == s_astTpCache[u32I].bValid) && (s_astTpCache[u32I].i64ProjID == i64ProjID))
    {
      i32Slot = (int32)u32I;
      break;
    }
    if ((DM_FALSE == s_astTpCache[u32I].bValid) && (i32Slot < 0))
      i32Slot = (int32)u32I;
  }
  if (i32Slot < 0)
  {
    i32Slot = (int32)(s_u32TpCacheEvict % BF_UTIL_LAST_SLOTS);
    s_u32TpCacheEvict++;
  }
  s_astTpCache[i32Slot].bValid = DM_TRUE;
  s_astTpCache[i32Slot].i64ProjID = i64ProjID;
  s_astTpCache[i32Slot].i64TodayStartMs = i64TodayStartMs;
  s_astTpCache[i32Slot].stTp = *pstTp;
  util__cache_unlock();
}

void bf_chat_util_reset_state(void)
{
  util__cache_lock();
  memset(s_ai64UtilPid, 0, sizeof(s_ai64UtilPid));
  memset(s_aau32UtilTup, 0, sizeof(s_aau32UtilTup));
  memset(s_astTpCache, 0, sizeof(s_astTpCache));
  s_u32TpCacheEvict = 0u;
  util__cache_unlock();
}

static void util__tp_acc_add(dm_io bf__tp_acc_st *pstA, dm_in int64 i64UpdMs, dm_in int64 i64CrtMs,
                             dm_in int64 i64RejectCnt, dm_in int64 i64ParentID)
{
  pstA->u32Accepted++;
  if (i64ParentID > 0)
    pstA->u32Subtask++;
  else
    pstA->u32TopLevel++;
  if (0 == i64RejectCnt)
    pstA->u32FirstPass++;
  if ((i64CrtMs > 0) && (i64UpdMs >= i64CrtMs))
  {
    int64 i64Lead = i64UpdMs - i64CrtMs;
    if (i64Lead > (INT64_MAX - pstA->i64LeadSumMs))
      pstA->i64LeadSumMs = INT64_MAX;
    else
      pstA->i64LeadSumMs += i64Lead;
    pstA->u32LeadCount++;
  }
}

static void util__tp_acc_finish(dm_in const bf__tp_acc_st *pstA, dm_in double dDivHours,
                                dm_out bf_proj_throughput_win_st *pstW)
{
  double dDiv = (dDivHours > 1.0) ? dDivHours : 1.0;

  memset(pstW, 0, sizeof(*pstW));
  pstW->u32Accepted = pstA->u32Accepted;
  pstW->u32TopLevel = pstA->u32TopLevel;
  pstW->u32Subtask = pstA->u32Subtask;
  if (pstA->u32Accepted > 0u)
  {
    pstW->u32FirstPassPct = BF_UTIL_PCT(pstA->u32FirstPass, pstA->u32Accepted);
    pstW->i64AvgLeadMs =
        (pstA->u32LeadCount > 0u) ? (pstA->i64LeadSumMs / (int64)pstA->u32LeadCount) : 0;
    pstW->dRatePerHour = (double)pstA->u32Accepted / dDiv;
  }
}

static void util__compute_throughput_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                        dm_in bool_t bAllowCache,
                                        dm_out bf_proj_throughput_st *pstTp)
{
  dm_stmt_st *pstS = NULL;
  bf__tp_acc_st stAcc1h, stAccToday, stAcc24h, stAcc7d;
  int64 i64NowMs = bf_now_utc_ms();
  int64 i64TodayStartMs = bf_time_local_midnight_ms(i64NowMs);
  int64 i64Cut1h = i64NowMs - BF_UTIL_HOUR_MS;
  int64 i64Cut24h = i64NowMs - BF_UTIL_DAY_MS;
  int64 i64Cut7d = i64NowMs - BF_UTIL_WEEK_MS;
  int64 i64QueryMin = (i64TodayStartMs < i64Cut7d) ? i64TodayStartMs : i64Cut7d;
  double dTodayHours = 1.0;

  if ((DM_TRUE == bAllowCache) &&
      (DM_TRUE == util__tp_cache_get(i64ProjID, i64TodayStartMs, pstTp)))
    return;

  memset(pstTp, 0, sizeof(*pstTp));
  memset(&stAcc1h, 0, sizeof(stAcc1h));
  memset(&stAccToday, 0, sizeof(stAccToday));
  memset(&stAcc24h, 0, sizeof(stAcc24h));
  memset(&stAcc7d, 0, sizeof(stAcc7d));
  pstTp->i64ComputedAtMs = i64NowMs;

  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT updated_ms,created_ms,COALESCE(reject_count,0),"
                          "COALESCE(parent_task_id,0) FROM task_item "
                          "WHERE proj_id=?1 AND status='ACCEPTED' AND updated_ms>=?2;",
                          &pstS))
    return;
  (void)dm_db_bind_int64(pstS, 1, i64ProjID);
  (void)dm_db_bind_int64(pstS, 2, i64QueryMin);
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    int64 i64UpdMs = dm_db_col_int64(pstS, 0);
    int64 i64CrtMs = dm_db_col_int64(pstS, 1);
    int64 i64Rej = dm_db_col_int64(pstS, 2);
    int64 i64Par = dm_db_col_int64(pstS, 3);
    if (i64UpdMs >= i64Cut1h)
      util__tp_acc_add(&stAcc1h, i64UpdMs, i64CrtMs, i64Rej, i64Par);
    if (i64UpdMs >= i64TodayStartMs)
      util__tp_acc_add(&stAccToday, i64UpdMs, i64CrtMs, i64Rej, i64Par);
    if (i64UpdMs >= i64Cut24h)
      util__tp_acc_add(&stAcc24h, i64UpdMs, i64CrtMs, i64Rej, i64Par);
    if (i64UpdMs >= i64Cut7d)
      util__tp_acc_add(&stAcc7d, i64UpdMs, i64CrtMs, i64Rej, i64Par);
  }
  dm_db_finalize(pstS);
  if (i64NowMs > i64TodayStartMs)
  {
    dTodayHours = (double)(i64NowMs - i64TodayStartMs) / 3600000.0;
    if (dTodayHours < 1.0)
      dTodayHours = 1.0;
  }
  util__tp_acc_finish(&stAcc1h, 1.0, &pstTp->stW1h);
  util__tp_acc_finish(&stAccToday, dTodayHours, &pstTp->stToday);
  util__tp_acc_finish(&stAcc24h, 24.0, &pstTp->stW24h);
  util__tp_acc_finish(&stAcc7d, 168.0, &pstTp->stW7d);
  util__tp_cache_put(i64ProjID, i64TodayStartMs, pstTp);
}

static void util__append_tp_win(dm_io bf_jbuf_st *pstOut, dm_in const char *pcName,
                                dm_in const bf_proj_throughput_win_st *pstW, dm_in bool_t bComma)
{
  double dRate =
      (isfinite(pstW->dRatePerHour) && (pstW->dRatePerHour >= 0.0)) ? pstW->dRatePerHour : 0.0;
  char acWin[224];

  (void)snprintf(acWin, sizeof(acWin),
                 "%s\"%s\":{\"accepted\":%u,\"top_level\":%u,\"subtask\":%u,"
                 "\"rate_per_hour\":%.2f,\"first_pass_pct\":%u,\"avg_lead_ms\":%lld}",
                 bComma ? "," : "", pcName, pstW->u32Accepted, pstW->u32TopLevel, pstW->u32Subtask,
                 dRate, pstW->u32FirstPassPct, (long long)pstW->i64AvgLeadMs);
  (void)bf_jbuf_append_s(pstOut, acWin);
}

static bool_t util__ieq_trim(dm_in const char *pcA, dm_in const char *pcB)
{
  const unsigned char *pA = (const unsigned char *)pcA, *pB = (const unsigned char *)pcB;
  size_t uLa = 0u, uLb = 0u;
  if ((NULL == pA) || (NULL == pB))
    return DM_FALSE;
  while (isspace(*pA))
    pA++;
  while (isspace(*pB))
    pB++;
  for (uLa = strlen((const char *)pA); (uLa > 0u) && isspace(pA[uLa - 1u]); uLa--)
    ;
  for (uLb = strlen((const char *)pB); (uLb > 0u) && isspace(pB[uLb - 1u]); uLb--)
    ;
  if ((0u == uLa) || (uLa != uLb))
    return DM_FALSE;
  while (uLa-- > 0u)
    if (tolower(pA[uLa]) != tolower(pB[uLa]))
      return DM_FALSE;
  return DM_TRUE;
}
static bool_t util__is_excluded(dm_in const bf_proj_utilization_st *pstU, dm_in int64 i64Bid,
                                dm_in int64 i64MgrID, dm_in const char *pcOrg,
                                dm_in const char *pcRole, dm_in const char *pcChatRole)
{
  uint32 u32I = 0u;
  const char *pcDir = ((i64MgrID > 0) && (i64Bid == i64MgrID)) ? "director" : "";
  for (u32I = 0u; u32I < pstU->u32ExcludedBotCount; u32I++)
    if (pstU->ai64ExcludedBotIDs[u32I] == i64Bid)
      return DM_TRUE;
  for (u32I = 0u; u32I < pstU->u32ExcludedRoleCount; u32I++)
    if (util__ieq_trim(pstU->aacExcludedRoles[u32I], pcDir) ||
        util__ieq_trim(pstU->aacExcludedRoles[u32I], pcOrg) ||
        util__ieq_trim(pstU->aacExcludedRoles[u32I], pcRole) ||
        util__ieq_trim(pstU->aacExcludedRoles[u32I], pcChatRole))
      return DM_TRUE;
  return DM_FALSE;
}

static int util__compute_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                            dm_in bool_t bAllowTpCache, dm_out bf_proj_utilization_st *pstOut)
{
  bf_ws_util_whitelist_st stWl;
  dm_stmt_st *pstS = NULL;
  int64 i64MgrID = 0;
  int iRc = DM_OK;
  if ((NULL == pstDb) || (i64ProjID <= 0) || (NULL == pstOut))
    return DM_INVALID;
  memset(pstOut, 0, sizeof(*pstOut));
  if (DM_OK == bf_ws_util_whitelist_read_db(pstDb, i64ProjID, &stWl))
  {
    pstOut->i64UpdatedAtMs = stWl.i64UpdatedAtMs;
    pstOut->u32ExcludedRoleCount = stWl.u32ExcludedRoleCount;
    pstOut->u32ExcludedBotCount = stWl.u32ExcludedBotCount;
    memcpy(pstOut->aacExcludedRoles, stWl.aacExcludedRoles, sizeof(pstOut->aacExcludedRoles));
    memcpy(pstOut->ai64ExcludedBotIDs, stWl.ai64ExcludedBotIDs, sizeof(pstOut->ai64ExcludedBotIDs));
  }
  i64MgrID = bf_ws_manager_bot_id(i64ProjID);
  if (DM_OK !=
      (iRc = dm_db_prep(pstDb,
                        "SELECT b.id,COALESCE(b.org_role,''),COALESCE(b.role_name,''),"
                        "COALESCE(r.name,''),EXISTS(SELECT 1 FROM chat_turn t WHERE t.bot_id=b.id "
                        "AND t.status IN ('starting','running','streaming')) FROM chat_bot b "
                        "LEFT JOIN chat_role r ON r.id=b.role_id WHERE b.proj_id=?1 AND b.hidden=0 "
                        "AND NOT (COALESCE(b.ephemeral,0)=1 AND COALESCE(b.retired_ms,0)>0);",
                        &pstS)))
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, i64ProjID);
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    int64 i64Bid = dm_db_col_int64(pstS, 0);
    bf_push_presence_st stP;
    uint32 u32B =
        (((DM_OK == push_presence_get(i64Bid, &stP)) && (stP.u64PresenceSeq > 0u))
             ? ((stP.eState >= BF_BOT_ST_QUEUED) && (stP.eState <= BF_BOT_ST_WAITING_USER))
             : (0 != dm_db_col_int(pstS, 4)))
            ? 1u
            : 0u;
    pstOut->u32TotalBots++;
    pstOut->u32TotalBusy += u32B;
    if (!util__is_excluded(pstOut, i64Bid, i64MgrID, dm_db_col_text(pstS, 1),
                           dm_db_col_text(pstS, 2), dm_db_col_text(pstS, 3)))
    {
      pstOut->u32EffectiveTotal++;
      pstOut->u32EffectiveBusy += u32B;
    }
  }
  dm_db_finalize(pstS);
  pstOut->u32TotalPct = BF_UTIL_PCT(pstOut->u32TotalBusy, pstOut->u32TotalBots);
  pstOut->u32EffectivePct = BF_UTIL_PCT(pstOut->u32EffectiveBusy, pstOut->u32EffectiveTotal);
  if ((DM_DB_DONE == iRc) || (DM_DB_ROW == iRc))
  {
    util__compute_throughput_db(pstDb, i64ProjID, bAllowTpCache, &pstOut->stThroughput);
    return DM_OK;
  }
  return iRc;
}

int bf_chat_proj_utilization_compute_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                        dm_out bf_proj_utilization_st *pstOut)
{
  return util__compute_db(pstDb, i64ProjID, DM_FALSE, pstOut);
}

int bf_chat_append_utilization_json(dm_in const bf_proj_utilization_st *pstU,
                                    dm_io bf_jbuf_st *pstOut)
{
  char acHead[192];
  uint32 u32I = 0u;
  if ((NULL == pstU) || (NULL == pstOut))
    return DM_INVALID;
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"effective_busy\":%u,\"effective_total\":%u,\"effective_pct\":%u,"
                 "\"total_busy\":%u,\"total_bots\":%u,\"total_pct\":%u,\"excluded_roles\":[",
                 pstU->u32EffectiveBusy, pstU->u32EffectiveTotal, pstU->u32EffectivePct,
                 pstU->u32TotalBusy, pstU->u32TotalBots, pstU->u32TotalPct);
  (void)bf_jbuf_append_s(pstOut, acHead);
  for (u32I = 0u; u32I < pstU->u32ExcludedRoleCount; u32I++)
    (void)(u32I ? bf_jbuf_append_c(pstOut, ',') : 0),
        (void)bf_jbuf_append_json_str(pstOut, pstU->aacExcludedRoles[u32I]);
  (void)bf_jbuf_append_s(pstOut, "],\"excluded_bot_ids\":[");
  for (u32I = 0u; u32I < pstU->u32ExcludedBotCount; u32I++)
    (void)(u32I ? bf_jbuf_append_c(pstOut, ',') : 0),
        (void)bf_jbuf_append_i64(pstOut, pstU->ai64ExcludedBotIDs[u32I]);
  (void)snprintf(acHead, sizeof(acHead), "],\"updated_at_ms\":%lld,\"throughput\":{",
                 (long long)pstU->i64UpdatedAtMs);
  (void)bf_jbuf_append_s(pstOut, acHead);
  util__append_tp_win(pstOut, "w1h", &pstU->stThroughput.stW1h, DM_FALSE);
  util__append_tp_win(pstOut, "today", &pstU->stThroughput.stToday, DM_TRUE);
  util__append_tp_win(pstOut, "w24h", &pstU->stThroughput.stW24h, DM_TRUE);
  util__append_tp_win(pstOut, "w7d", &pstU->stThroughput.stW7d, DM_TRUE);
  (void)snprintf(acHead, sizeof(acHead), ",\"computed_at_ms\":%lld}}",
                 (long long)pstU->stThroughput.i64ComputedAtMs);
  return ((DM_OK == bf_jbuf_append_s(pstOut, acHead)) && !pstOut->bOom) ? DM_OK : DM_ALLOC;
}
static bool_t util__tuple_changed(dm_in int64 i64Pid, dm_in const bf_proj_utilization_st *pstU)
{
  uint32 au32Cur[4] = {pstU->u32EffectiveBusy, pstU->u32EffectiveTotal, pstU->u32TotalBusy,
                       pstU->u32TotalBots};
  int32 i32Free = -1;
  uint32 u32I = 0u;
  bool_t bDiff = DM_TRUE;

  util__cache_lock();
  for (u32I = 0u; u32I < BF_UTIL_LAST_SLOTS; u32I++)
    if (s_ai64UtilPid[u32I] == i64Pid)
    {
      bDiff = (0 != memcmp(s_aau32UtilTup[u32I], au32Cur, sizeof(au32Cur))) ? DM_TRUE : DM_FALSE;
      memcpy(s_aau32UtilTup[u32I], au32Cur, sizeof(au32Cur));
      util__cache_unlock();
      return bDiff;
    }
    else if ((0 == s_ai64UtilPid[u32I]) && (i32Free < 0))
      i32Free = (int32)u32I;
  if (i32Free >= 0)
    s_ai64UtilPid[i32Free] = i64Pid, memcpy(s_aau32UtilTup[i32Free], au32Cur, sizeof(au32Cur));
  util__cache_unlock();
  return bDiff;
}
static int util__emit_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__util_emit_job_st *pstJ = (bf__util_emit_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;
  if ((pstJ->i64ProjID <= 0) && (pstJ->i64BotID > 0) &&
      (DM_OK == dm_db_prep(pstDb, "SELECT proj_id FROM chat_bot WHERE id=?1;", &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
      pstJ->i64ProjID = dm_db_col_int64(pstS, 0);
    dm_db_finalize(pstS);
  }
  if (pstJ->i64ProjID <= 0)
    return DM_NOT_FOUND;
  if ((DM_OK == (iRc = util__compute_db(pstDb, pstJ->i64ProjID,
                                        (DM_TRUE == pstJ->bForceEmit) ? DM_FALSE : DM_TRUE,
                                        &pstJ->stUtil))) &&
      (DM_OK == (iRc = bf_jbuf_init(&pstJ->stJson, 1024u, DM_MEM_TAG_SCENARIO))))
    iRc = bf_chat_append_utilization_json(&pstJ->stUtil, &pstJ->stJson);
  return iRc;
}

static void util__emit_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__util_emit_job_st *pstJ = (bf__util_emit_job_st *)pvUser;
  if ((DM_OK == iRc) && (pstJ->i64ProjID > 0) && (NULL != pstJ->stJson.pcBuf) &&
      (util__tuple_changed(pstJ->i64ProjID, &pstJ->stUtil) || pstJ->bForceEmit))
  {
    bf_jbuf_st stEv;
    char acPre[80];
    if (DM_OK == bf_jbuf_init(&stEv, pstJ->stJson.uLen + 96u, DM_MEM_TAG_SCENARIO))
    {
      (void)snprintf(acPre, sizeof(acPre),
                     "{\"event\":\"utilization_updated\",\"proj_id\":%lld,\"utilization\":",
                     (long long)pstJ->i64ProjID);
      if ((DM_OK == bf_jbuf_append_s(&stEv, acPre)) &&
          (DM_OK == bf_jbuf_append_s(&stEv, pstJ->stJson.pcBuf)) &&
          (DM_OK == bf_jbuf_append_c(&stEv, '}')))
        (void)push_emit(BF_UTIL_TOPIC_TASK, "utilization_updated", stEv.pcBuf, (uint32)stEv.uLen);
      bf_jbuf_fini(&stEv);
    }
  }
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, pstJ->stJson.pcBuf, pstJ->stJson.uLen, pstJ->pvUser);
  bf_jbuf_fini(&pstJ->stJson);
  dm_free_tag(pstJ);
}
static int util__submit(dm_in int64 i64Pid, dm_in int64 i64Bid, dm_in bool_t bForce,
                        dm_in bf_chat_raw_json_cb pfDone, dm_io void *pvUser)
{
  bf__util_emit_job_st *pstJ =
      (bf__util_emit_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  int iRc = DM_OK;
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64ProjID = i64Pid;
  pstJ->i64BotID = i64Bid;
  pstJ->bForceEmit = bForce;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  if (DM_OK != (iRc = dm_db_submit(util__emit_db_job, util__emit_done, pstJ)))
    dm_free_tag(pstJ);
  return iRc;
}
int bf_chat_proj_utilization_emit_async(dm_in int64 i64ProjID, dm_in bool_t bForceEmit,
                                        dm_in bf_chat_raw_json_cb pfDoneOpt, dm_io void *pvUserOpt)
{
  if (i64ProjID <= 0)
    return DM_INVALID;
  if (DM_TRUE == bForceEmit)
    util__tp_cache_invalidate(i64ProjID);
  return util__submit(i64ProjID, 0, bForceEmit, pfDoneOpt, pvUserOpt);
}
void bf_chat_proj_utilization_on_bot_state_edge(dm_in int64 i64BotID)
{
  if ((i64BotID > 0) && g_stBfChatMgr.bInited)
    (void)util__submit(0, i64BotID, DM_FALSE, NULL, NULL);
}
