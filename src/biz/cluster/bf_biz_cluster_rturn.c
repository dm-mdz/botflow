/**
 ******************************************************************************
 * @file    bf_biz_cluster_rturn.c
 * @brief   BF-337/BF-448/BF-638 跨设备 Bot 轮次派发、实时流式回传、双内存表
 *          （发起端在途追踪 + 执行端幂等去重）与回写退避重试协调器（数据面）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.cluster.rturn"

#include "bf_biz_cluster_rturn_priv.h"

#include <stdio.h>
#include <string.h>

typedef struct bf__cl_rturn_ctx
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64ProjID;
  int64 i64BindEpoch;
  int64 i64LocalConvID;
  int64 i64LocalBotID;
  uint8 u8RetryCount;
  char acOriginDev[BF_CLUSTER_DEV_ID_CAP];
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
  char acVendor[32];
  char acTurnUid[128];
  char acBotUid[64];
  char acConvUid[64];
  char *pcPrompt;
  char *pcAttach;
  bf_cluster_rturn_local_exec_fn pfExec;
  void *pvExecUser;
} bf__cl_rturn_ctx_st;

typedef struct bf__cl_rfinish_ctx
{
  char acOriginDev[BF_CLUSTER_DEV_ID_CAP];
  char *pcRawJson;
  size_t uRawLen;
  uint8 u8RetryCount;
} bf__cl_rfinish_ctx_st;

#define BF_CL_RTURN_RETRY_MAX 32u
#define BF_CL_RTURN_RETRY_KIND_RFINISH 1u
#define BF_CL_RTURN_RETRY_KIND_DB 2u

typedef struct bf__cl_rturn_retry_ent
{
  bool_t bUsed;
  uint8 u8Kind;
  uint64 u64DeadlineMonoMs;
  void *pvCtx;
} bf__cl_rturn_retry_ent_st;

bf__cl_out_rturn_st g_astOutRTurns[BF_CL_RTURN_TABLE_MAX];
bf__cl_in_rturn_st g_astInRTurns[BF_CL_RTURN_TABLE_MAX];
static bf__cl_rturn_retry_ent_st g_astRTurnRetries[BF_CL_RTURN_RETRY_MAX];
static bf_sched_deadline_st g_stRTurnRetryDl;
static bool_t g_bRTurnKeepaliveArmed = DM_FALSE;
static bool_t g_bRTurnSchedHeld = DM_FALSE;
static uint32 g_u32RTurnArmedTickMs = 0u;
static uint32 g_u32RTurnSilenceTimeoutMs = BF_CL_RTURN_SILENCE_DEFAULT_MS;
static uint32 g_u32RTurnWatchdogTickMs = BF_CL_RTURN_KEEPALIVE_MS;
static bf_dfx_rl_bucket_st g_stRTurnSilenceRlBkt;
static bf_dfx_rl_bucket_st g_stRTurnMissingUidRlBkt;

static void bf__cl_rturn_launch_local(dm_in int iDbRc, dm_io void *pvUser);
static int bf__cl_rturn_resolve_local_db(dm_in dm_db_st *pstDb, dm_io void *pvUser);
static void bf__cl_rfinish_send(dm_io bf__cl_rfinish_ctx_st *pstFin);
static void bf__cl_rturn_free(dm_io bf__cl_rturn_ctx_st *pstC);
static void bf__cl_rfinish_free(dm_io bf__cl_rfinish_ctx_st *pstFin);

static bool_t bf__cl_rturn_any_active(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
  {
    if ((DM_TRUE == g_astOutRTurns[u32I].bUsed) || (DM_TRUE == g_astInRTurns[u32I].bUsed))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf__cl_rturn_keepalive_disarm(void)
{
  if (DM_TRUE == g_bRTurnKeepaliveArmed)
  {
    g_bRTurnKeepaliveArmed = DM_FALSE;
    g_u32RTurnArmedTickMs = 0u;
    (void)sched_cancel_key("cluster.rturn.keepalive");
  }
  if (DM_TRUE == g_bRTurnSchedHeld)
  {
    g_bRTurnSchedHeld = DM_FALSE;
    bf_svc_sched_release_local();
  }
}

void bf__cl_rturn_fini(void)
{
  uint32 u32I = 0u;

  memset(g_astOutRTurns, 0, sizeof(g_astOutRTurns));
  memset(g_astInRTurns, 0, sizeof(g_astInRTurns));
  bf__cl_rturn_keepalive_disarm();
  if (DM_TRUE == g_bRTurnSchedHeld)
  {
    g_bRTurnSchedHeld = DM_FALSE;
    bf_svc_sched_release_local();
  }
  bf_sched_deadline_fini(&g_stRTurnRetryDl);
  for (u32I = 0u; u32I < BF_CL_RTURN_RETRY_MAX; u32I++)
  {
    if (DM_TRUE == g_astRTurnRetries[u32I].bUsed)
    {
      uint8 u8Kind = g_astRTurnRetries[u32I].u8Kind;
      void *pvCtx = g_astRTurnRetries[u32I].pvCtx;
      memset(&g_astRTurnRetries[u32I], 0, sizeof(g_astRTurnRetries[u32I]));
      if (BF_CL_RTURN_RETRY_KIND_RFINISH == u8Kind)
      {
        bf__cl_rfinish_free((bf__cl_rfinish_ctx_st *)pvCtx);
      }
      else if (BF_CL_RTURN_RETRY_KIND_DB == u8Kind)
      {
        bf__cl_rturn_free((bf__cl_rturn_ctx_st *)pvCtx);
      }
    }
  }
}

bool_t bf__cl_rturn_keepalive_armed(void)
{
  return g_bRTurnKeepaliveArmed;
}

static void bf__cl_rturn_keepalive_cb(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  uint32 u32I = 0u;
  uint64 u64NowMono = bf__cluster_now_mono_ms();
  bool_t bAnyTimedOut = DM_FALSE;

  (void)pstCtx;
  (void)pvUser;
  if (DM_FALSE == bf__cl_rturn_any_active())
  {
    bf__cl_rturn_keepalive_disarm();
    return;
  }
  /* BF-476 / BF-620: 检查远端静默超时，否则按心跳续租 presence */
  for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
  {
    bf__cl_out_rturn_st *pstOut = &g_astOutRTurns[u32I];
    if ((DM_TRUE == pstOut->bUsed) && (pstOut->i64BotID > 0) && (pstOut->i64TurnID > 0))
    {
      uint64 u64Ref = (pstOut->u64LastRealStreamMonoMs > 0u) ? pstOut->u64LastRealStreamMonoMs
                                                             : pstOut->u64StartedMonoMs;
      uint64 u64Silent = (u64NowMono >= u64Ref) ? (u64NowMono - u64Ref) : 0u;
      if ((u64Ref > 0u) && (u64Silent >= (uint64)g_u32RTurnSilenceTimeoutMs))
      {
        bf__cl_out_rturn_st stCopy = *pstOut;
        char acErr[256];
        memset(pstOut, 0, sizeof(*pstOut));
        bAnyTimedOut = DM_TRUE;
        (void)bf__cl_rturn_send_cancel_rpc(stCopy.acTargetDev, stCopy.i64TurnID, stCopy.acTurnUid,
                                           stCopy.acBotUid);
        (void)snprintf(acErr, sizeof(acErr),
                       "[REMOTE_TURN_SILENCE_TIMEOUT] no stream activity from '%s' for %us "
                       "(vendor=%s)",
                       stCopy.acTargetDev, (unsigned)(u64Silent / 1000ull),
                       ('\0' != stCopy.acVendor[0]) ? stCopy.acVendor : "agy");
        BF_DFX_WARN_RL(&g_stRTurnSilenceRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                       (&(bf_dfx_ctx_st){.pcOp = "RTURN_SILENCE_TIMEOUT",
                                         .i64BotID = stCopy.i64BotID,
                                         .i64TurnID = stCopy.i64TurnID,
                                         .i64Ms = (int64)u64Silent}),
                       "dev=%s", stCopy.acTargetDev);
        (void)bf_chat_turn_finish(stCopy.i64TurnID, stCopy.i64ConvID, stCopy.i64BotID, acErr, "{}",
                                  "error", NULL, NULL);
        bf__cl_rturn_emit_err_terminal(stCopy.i64ConvID, stCopy.i64BotID, stCopy.i64TurnID,
                                       "REMOTE_TURN_SILENCE_TIMEOUT", acErr);
        (void)bf_task_on_bot_turn_failed(stCopy.i64ProjID, stCopy.i64BotID, stCopy.i64TurnID,
                                         "REMOTE_TURN_SILENCE_TIMEOUT", acErr);
      }
      else
      {
        (void)push_presence_heartbeat(pstOut->i64BotID, pstOut->i64TurnID);
      }
    }
    if ((DM_TRUE == g_astInRTurns[u32I].bUsed) && (g_astInRTurns[u32I].i64LocalBotID > 0) &&
        (g_astInRTurns[u32I].i64OriginTurnID > 0))
    {
      (void)push_presence_heartbeat(g_astInRTurns[u32I].i64LocalBotID,
                                    g_astInRTurns[u32I].i64OriginTurnID);
    }
  }
  if (DM_TRUE == bAnyTimedOut)
  {
    bf__cl_rturn_keepalive_sync();
  }
}

void bf__cl_rturn_keepalive_sync(void)
{
  bf_sched_job_req_st stReq;
  uint32 u32Tick =
      (g_u32RTurnWatchdogTickMs > 0u) ? g_u32RTurnWatchdogTickMs : BF_CL_RTURN_KEEPALIVE_MS;

  if (DM_FALSE == bf__cl_rturn_any_active())
  {
    bf__cl_rturn_keepalive_disarm();
    return;
  }
  if ((DM_TRUE == g_bRTurnKeepaliveArmed) && (g_u32RTurnArmedTickMs == u32Tick))
  {
    return;
  }
  if (DM_FALSE == g_bRTurnSchedHeld)
  {
    if (DM_OK == bf_svc_sched_ensure_local())
    {
      g_bRTurnSchedHeld = DM_TRUE;
    }
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKey = "cluster.rturn.keepalive";
  stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
  stReq.u32DelayMs = u32Tick;
  stReq.u32RepeatMs = u32Tick;
  stReq.pfCb = bf__cl_rturn_keepalive_cb;
  if (DM_OK == sched_schedule(&stReq, NULL))
  {
    g_bRTurnKeepaliveArmed = DM_TRUE;
    g_u32RTurnArmedTickMs = u32Tick;
  }
}

/* ========================================================================== */
/* 双内存表：发起端在途追踪 g_astOutRTurns + 执行端幂等去重 g_astInRTurns       */
/* ========================================================================== */

bf__cl_out_rturn_st *bf__cl_out_find(dm_in int64 i64TurnID, dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
  {
    bf__cl_out_rturn_st *pstE = &g_astOutRTurns[u32I];
    if (DM_TRUE != pstE->bUsed)
    {
      continue;
    }
    if (((i64TurnID > 0) && (pstE->i64TurnID == i64TurnID)) ||
        ((i64TurnID <= 0) && (i64BotID > 0) && (pstE->i64BotID == i64BotID)))
    {
      return pstE;
    }
  }
  return NULL;
}

static void bf__cl_out_register(dm_in int64 i64TurnID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                dm_in int64 i64ProjID, dm_in const char *pcTurnUid,
                                dm_in const char *pcBotUid, dm_in const char *pcTargetDev,
                                dm_in const char *pcVendor)
{
  bf__cl_out_rturn_st *pstSlot = NULL;
  uint32 u32I = 0u;
  uint64 u64NowMono = bf__cluster_now_mono_ms();

  if (i64TurnID <= 0)
  {
    return;
  }
  pstSlot = bf__cl_out_find(i64TurnID, 0);
  if (NULL == pstSlot)
  {
    for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
    {
      if (DM_FALSE == g_astOutRTurns[u32I].bUsed)
      {
        pstSlot = &g_astOutRTurns[u32I];
        break;
      }
    }
  }
  if (NULL == pstSlot)
  {
    static bf_dfx_rl_bucket_st s_stOutFullRl;
    BF_DFX_WARN_RL(&s_stOutFullRl, 60000u, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "RTURN_OUT_TABLE_FULL", .i64TurnID = i64TurnID}),
                   NULL);
    return;
  }
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->i64TurnID = i64TurnID;
  pstSlot->i64ConvID = i64ConvID;
  pstSlot->i64BotID = i64BotID;
  pstSlot->i64ProjID = i64ProjID;
  bf_str_copy(pstSlot->acTurnUid, sizeof(pstSlot->acTurnUid), (NULL != pcTurnUid) ? pcTurnUid : "");
  bf_str_copy(pstSlot->acBotUid, sizeof(pstSlot->acBotUid), pcBotUid);
  bf_str_copy(pstSlot->acTargetDev, sizeof(pstSlot->acTargetDev), pcTargetDev);
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), (NULL != pcVendor) ? pcVendor : "");
  pstSlot->u64StartedMonoMs = u64NowMono;
  pstSlot->u64LastRealStreamMonoMs = u64NowMono;
  if (i64BotID > 0)
  {
    (void)push_presence_heartbeat(i64BotID, i64TurnID);
  }
  bf__cl_rturn_keepalive_sync();
}

static void bf__cl_out_remove(dm_in int64 i64TurnID, dm_in int64 i64BotID)
{
  bf__cl_out_rturn_st *pstSlot = bf__cl_out_find(i64TurnID, i64BotID);
  if (NULL != pstSlot)
  {
    memset(pstSlot, 0, sizeof(*pstSlot));
  }
  bf__cl_rturn_keepalive_sync();
}

static bf__cl_in_rturn_st *bf__cl_in_find(dm_in const char *pcOriginDev,
                                          dm_in int64 i64OriginTurnID)
{
  uint32 u32I = 0u;
  if ((NULL == pcOriginDev) || ('\0' == pcOriginDev[0]) || (i64OriginTurnID <= 0))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
  {
    bf__cl_in_rturn_st *pstE = &g_astInRTurns[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64OriginTurnID == i64OriginTurnID) &&
        (0 == strcmp(pstE->acOriginDev, pcOriginDev)))
    {
      return pstE;
    }
  }
  return NULL;
}

static bool_t bf__cl_in_register(dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                                 dm_in int64 i64LocalBotID)
{
  uint32 u32I = 0u;
  if ((NULL == pcOriginDev) || ('\0' == pcOriginDev[0]) || (i64OriginTurnID <= 0))
  {
    return DM_TRUE;
  }
  if (NULL != bf__cl_in_find(pcOriginDev, i64OriginTurnID))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
  {
    if (DM_FALSE == g_astInRTurns[u32I].bUsed)
    {
      memset(&g_astInRTurns[u32I], 0, sizeof(g_astInRTurns[u32I]));
      g_astInRTurns[u32I].bUsed = DM_TRUE;
      bf_str_copy(g_astInRTurns[u32I].acOriginDev, sizeof(g_astInRTurns[u32I].acOriginDev),
                  pcOriginDev);
      g_astInRTurns[u32I].i64OriginTurnID = i64OriginTurnID;
      g_astInRTurns[u32I].i64LocalBotID = i64LocalBotID;
      bf__cl_rturn_keepalive_sync();
      return DM_TRUE;
    }
  }
  {
    static bf_dfx_rl_bucket_st s_stInFullRl;
    BF_DFX_WARN_RL(&s_stInFullRl, 60000u, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "RTURN_IN_DEDUP_FULL", .i64TurnID = i64OriginTurnID}),
                   "origin=%s", pcOriginDev);
  }
  return DM_TRUE;
}

static void bf__cl_in_remove(dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID)
{
  uint32 u32I = 0u;
  if ((NULL == pcOriginDev) || ('\0' == pcOriginDev[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
  {
    bf__cl_in_rturn_st *pstE = &g_astInRTurns[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acOriginDev, pcOriginDev)) &&
        ((i64OriginTurnID <= 0) || (pstE->i64OriginTurnID == i64OriginTurnID)))
    {
      memset(pstE, 0, sizeof(*pstE));
    }
  }
  bf__cl_rturn_keepalive_sync();
}

/* ========================================================================== */
/* 资源释放与共享退避重试定时器（32 槽位 + L2 bf_sched_deadline_st）            */
/* ========================================================================== */

static void bf__cl_rturn_retry_rearm(void)
{
  uint32 u32I = 0u;
  bool_t bHasWork = DM_FALSE;
  uint64 u64MinDl = 0u;

  for (u32I = 0u; u32I < BF_CL_RTURN_RETRY_MAX; u32I++)
  {
    const bf__cl_rturn_retry_ent_st *pstE = &g_astRTurnRetries[u32I];
    if (DM_FALSE == pstE->bUsed)
    {
      continue;
    }
    if ((DM_FALSE == bHasWork) || ((int64)(pstE->u64DeadlineMonoMs - u64MinDl) < 0))
    {
      u64MinDl = pstE->u64DeadlineMonoMs;
      bHasWork = DM_TRUE;
    }
  }
  bf_sched_deadline_rearm(&g_stRTurnRetryDl, bHasWork, u64MinDl);
}

static void bf__cl_rturn_retry_on_due(dm_io void *pvUser)
{
  bf__cl_rturn_retry_ent_st astDue[BF_CL_RTURN_RETRY_MAX];
  uint32 u32Due = 0u;
  uint32 u32I = 0u;
  uint64 u64Now = bf__cluster_now_mono_ms();

  (void)pvUser;
  for (u32I = 0u; u32I < BF_CL_RTURN_RETRY_MAX; u32I++)
  {
    bf__cl_rturn_retry_ent_st *pstE = &g_astRTurnRetries[u32I];
    if ((DM_FALSE == pstE->bUsed) || ((int64)(u64Now - pstE->u64DeadlineMonoMs) < 0))
    {
      continue;
    }
    astDue[u32Due++] = *pstE;
    memset(pstE, 0, sizeof(*pstE));
  }
  for (u32I = 0u; u32I < u32Due; u32I++)
  {
    if (BF_CL_RTURN_RETRY_KIND_RFINISH == astDue[u32I].u8Kind)
    {
      bf__cl_rfinish_send((bf__cl_rfinish_ctx_st *)astDue[u32I].pvCtx);
    }
    else if (BF_CL_RTURN_RETRY_KIND_DB == astDue[u32I].u8Kind)
    {
      bf__cl_rturn_ctx_st *pstC = (bf__cl_rturn_ctx_st *)astDue[u32I].pvCtx;
      if (NULL != pstC)
      {
        if (DM_OK != dm_db_submit(bf__cl_rturn_resolve_local_db, bf__cl_rturn_launch_local, pstC))
        {
          bf__cl_rturn_launch_local(DM_IO, pstC);
        }
      }
    }
  }
  bf__cl_rturn_retry_rearm();
}

static bool_t bf__cl_rturn_retry_add(dm_in uint8 u8Kind, dm_in uint32 u32DelayMs, dm_io void *pvCtx)
{
  uint32 u32I = 0u;

  if (NULL == pvCtx)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_CL_RTURN_RETRY_MAX; u32I++)
  {
    if (DM_FALSE == g_astRTurnRetries[u32I].bUsed)
    {
      if ((NULL == g_stRTurnRetryDl.pfOnDue) || (DM_TRUE == g_stRTurnRetryDl.bStopping))
      {
        bf_sched_deadline_init(&g_stRTurnRetryDl, bf__cl_rturn_retry_on_due, NULL);
      }
      g_astRTurnRetries[u32I].bUsed = DM_TRUE;
      g_astRTurnRetries[u32I].u8Kind = u8Kind;
      g_astRTurnRetries[u32I].u64DeadlineMonoMs = bf__cluster_now_mono_ms() + (uint64)u32DelayMs;
      g_astRTurnRetries[u32I].pvCtx = pvCtx;
      bf__cl_rturn_retry_rearm();
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf__cl_rturn_free(dm_io bf__cl_rturn_ctx_st *pstC)
{
  if (NULL == pstC)
  {
    return;
  }
  if (NULL != pstC->pcPrompt)
  {
    dm_free_tag(pstC->pcPrompt);
  }
  if (NULL != pstC->pcAttach)
  {
    dm_free_tag(pstC->pcAttach);
  }
  dm_free_tag(pstC);
}

static void bf__cl_rfinish_free(dm_io bf__cl_rfinish_ctx_st *pstFin)
{
  if (NULL == pstFin)
  {
    return;
  }
  if (NULL != pstFin->pcRawJson)
  {
    dm_free_tag(pstFin->pcRawJson);
  }
  dm_free_tag(pstFin);
}

bool_t bf__cl_rturn_resp_is_error(dm_in const char *pcRespJson, dm_in size_t uRespLen)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  bool_t bErr = DM_FALSE;

  if ((NULL == pcRespJson) || (0u == uRespLen))
  {
    return DM_FALSE;
  }
  pstDoc = dm_json_read(pcRespJson, uRespLen, 65536u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstR = dm_json_doc_root(pstDoc);
  if (DM_FALSE == dm_json_bool(pstR, "/ok", DM_TRUE))
  {
    bErr = DM_TRUE;
  }
  dm_json_doc_free(pstDoc);
  return bErr;
}

static void bf__cl_rturn_emit_dispatch_phase(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                             dm_in int64 i64TurnID, dm_in const char *pcTurnUid)
{
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;

  if (i64ConvID <= 0)
  {
    return;
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    return;
  }
  pstO = dm_json_mut_obj(pstDoc);
  if (NULL == pstO)
  {
    dm_json_mut_free(pstDoc);
    return;
  }
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "kind", "phase");
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "conv_id", i64ConvID);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "bot_id", i64BotID);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "turn_id", i64TurnID);
  if ((NULL != pcTurnUid) && ('\0' != pcTurnUid[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "turn_uid", pcTurnUid);
  }
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "msg_id", 0);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "conv_seq", 0);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "phase", "connecting");
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "started_at_ms", bf_now_utc_ms());
  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL != pcRaw)
  {
    /* RTURN-GAP: 通过 push_emit 广播至所有观察端（bf_rpc_peer_push 按 out_target 排除执行端） */
    (void)push_emit((uint16)BF_CL_TOPIC_TURN_STREAM, "acp.phase", pcRaw, (uint32)uLen);
    dm_json_free(pcRaw);
  }
}

void bf__cl_rturn_emit_err_terminal(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                    dm_in int64 i64TurnID, dm_in const char *pcErrCode,
                                    dm_in const char *pcErrMsg)
{
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  bf_push_presence_set_st stIdle;

  if (i64ConvID > 0)
  {
    pstDoc = dm_json_mut_new(DM_FALSE);
    if (NULL != pstDoc)
    {
      pstO = dm_json_mut_obj(pstDoc);
      dm_json_mut_set_root(pstDoc, pstO);
      (void)dm_json_mut_obj_add_str(pstDoc, pstO, "kind", "error");
      (void)dm_json_mut_obj_add_int(pstDoc, pstO, "conv_id", i64ConvID);
      (void)dm_json_mut_obj_add_int(pstDoc, pstO, "bot_id", i64BotID);
      (void)dm_json_mut_obj_add_int(pstDoc, pstO, "turn_id", i64TurnID);
      (void)dm_json_mut_obj_add_int(pstDoc, pstO, "msg_id", 0);
      (void)dm_json_mut_obj_add_int(pstDoc, pstO, "elapsed_ms", 0);
      (void)dm_json_mut_obj_add_str(pstDoc, pstO, "error_code",
                                    (NULL != pcErrCode) ? pcErrCode : "REMOTE_ERROR");
      (void)dm_json_mut_obj_add_str(pstDoc, pstO, "error_message",
                                    (NULL != pcErrMsg) ? pcErrMsg : "");
      pcRaw = dm_json_write(pstDoc, &uLen);
      dm_json_mut_free(pstDoc);
      if (NULL != pcRaw)
      {
        (void)push_emit((uint16)BF_CL_TOPIC_TURN_STREAM, "acp.terminal", pcRaw, (uint32)uLen);
        dm_json_free(pcRaw);
      }
    }
  }
  if (i64BotID > 0)
  {
    bool_t bErrPres =
        ((NULL != pcErrCode) && ((0 == strcmp(pcErrCode, "REMOTE_TURN_SILENCE_TIMEOUT")) ||
                                 (0 == strcmp(pcErrCode, "VENDOR_COOLDOWN"))))
            ? DM_TRUE
            : DM_FALSE;
    memset(&stIdle, 0, sizeof(stIdle));
    stIdle.i64BotID = i64BotID;
    stIdle.eState = (DM_TRUE == bErrPres) ? BF_BOT_ST_ERROR : BF_BOT_ST_IDLE;
    stIdle.pcExecDeviceID = "";
    stIdle.pcErrorSummary = (DM_TRUE == bErrPres) ? ((NULL != pcErrMsg) ? pcErrMsg : "") : "";
    (void)push_presence_set(&stIdle);
  }
}

/* ========================================================================== */
/* 发起端派发与在途收口                                                        */
/* ========================================================================== */

static void bf__cl_rturn_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                              dm_io void *pvUser)
{
  bf__cl_rturn_ctx_st *pstC = (bf__cl_rturn_ctx_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK != iRc) || (DM_TRUE == bf__cl_rturn_resp_is_error(pcRespJson, uRespLen)))
  {
    char acErr[192];
    bf__cl_out_remove(pstC->i64TurnID, 0);
    (void)snprintf(acErr, sizeof(acErr), "[Remote Device Error] target '%s' dispatch failed (%d)",
                   pstC->acTargetDev, (DM_OK != iRc) ? iRc : DM_IO);
    (void)bf_chat_turn_finish(pstC->i64TurnID, pstC->i64ConvID, pstC->i64BotID, acErr, "{}",
                              "error", NULL, NULL);
    bf__cl_rturn_emit_err_terminal(pstC->i64ConvID, pstC->i64BotID, pstC->i64TurnID,
                                   "REMOTE_DISPATCH_FAILED", acErr);
  }
  bf__cl_rturn_free(pstC);
}

static int bf__cl_rturn_lookup_uid_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__cl_rturn_ctx_st *pstC = (bf__cl_rturn_ctx_st *)pvUser;
  (void)bf_chat_bot_get_rturn_meta_db(pstDb, pstC->i64BotID, &pstC->i64ProjID, pstC->acBotUid,
                                      sizeof(pstC->acBotUid), pstC->acVendor,
                                      sizeof(pstC->acVendor));
  (void)bf_chat_conv_get_uid_db(pstDb, pstC->i64ConvID, pstC->acConvUid, sizeof(pstC->acConvUid));
  return DM_OK;
}

static void bf__cl_rturn_send_after_uid(dm_in int iDbRc, dm_io void *pvUser)
{
  bf__cl_rturn_ctx_st *pstC = (bf__cl_rturn_ctx_st *)pvUser;
  bf_cluster_cooldown_info_st stCd;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK != iDbRc) || ('\0' == pstC->acBotUid[0]) || ('\0' == pstC->acConvUid[0]))
  {
    static const char s_acUidErr[] =
        "[Remote Device Error] missing bot_uid or conv_uid for remote dispatch";
    BF_DFX_WARN_RL(&g_stRTurnMissingUidRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "RTURN_MISSING_UID",
                                     .i64ConvID = pstC->i64ConvID,
                                     .i64BotID = pstC->i64BotID,
                                     .i64TurnID = pstC->i64TurnID,
                                     .i32Rc = iDbRc}),
                   NULL);
    bf__cl_out_remove(pstC->i64TurnID, 0);
    (void)bf_chat_turn_finish(pstC->i64TurnID, pstC->i64ConvID, pstC->i64BotID, s_acUidErr, "{}",
                              "error", NULL, NULL);
    bf__cl_rturn_emit_err_terminal(pstC->i64ConvID, pstC->i64BotID, pstC->i64TurnID,
                                   "REMOTE_UID_MISSING", s_acUidErr);
    bf__cl_rturn_free(pstC);
    return;
  }
  if (DM_TRUE == bf_cluster_cooldown_check(pstC->acTargetDev,
                                           ('\0' != pstC->acVendor[0]) ? pstC->acVendor : "agy",
                                           &stCd))
  {
    char acErr[256];
    bf__cl_out_remove(pstC->i64TurnID, 0);
    (void)snprintf(acErr, sizeof(acErr),
                   "[VENDOR_COOLDOWN] device=%s vendor=%s cooling down (err=%s, remaining=%us, "
                   "reset_at_ms=%lld)",
                   pstC->acTargetDev, stCd.acVendor, stCd.acErrCode, stCd.u32RemainingSec,
                   (long long)stCd.i64ResetAtUtcMs);
    (void)bf_chat_turn_finish(pstC->i64TurnID, pstC->i64ConvID, pstC->i64BotID, acErr, "{}",
                              "error", NULL, NULL);
    bf__cl_rturn_emit_err_terminal(pstC->i64ConvID, pstC->i64BotID, pstC->i64TurnID,
                                   "VENDOR_COOLDOWN", acErr);
    (void)bf_task_on_bot_turn_failed(pstC->i64ProjID, pstC->i64BotID, pstC->i64TurnID,
                                     "VENDOR_COOLDOWN", acErr);
    bf__cl_rturn_free(pstC);
    return;
  }
  bf__cl_out_register(pstC->i64TurnID, pstC->i64ConvID, pstC->i64BotID, pstC->i64ProjID,
                      pstC->acTurnUid, pstC->acBotUid, pstC->acTargetDev, pstC->acVendor);
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    bf__cl_rturn_done(DM_ALLOC, NULL, 0u, pstC);
    return;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "origin_device_id", pstC->acOriginDev);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "turn_id", pstC->i64TurnID);
  if ('\0' != pstC->acTurnUid[0])
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "turn_uid", pstC->acTurnUid);
  }
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "conv_id", pstC->i64ConvID);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "bot_id", pstC->i64BotID);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "bind_epoch", pstC->i64BindEpoch);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "bot_uid", pstC->acBotUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "conv_uid", pstC->acConvUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "exec_device_id", pstC->acTargetDev);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "prompt",
                                (NULL != pstC->pcPrompt) ? pstC->pcPrompt : "");
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "attachments_json",
                                (NULL != pstC->pcAttach) ? pstC->pcAttach : "[]");
  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    bf__cl_rturn_done(DM_ALLOC, NULL, 0u, pstC);
    return;
  }
  iRc = bf_svc_sync_rpc_call_peer_checked(pstC->acTargetDev, BF_CL_RPC_DEV_TURN_DISPATCH, 0u, pcRaw,
                                          uLen, 15000u, bf__cl_rturn_done, pstC);
  dm_json_free(pcRaw);
  if (DM_OK != iRc)
  {
    bf__cl_rturn_done(iRc, NULL, 0u, pstC);
    return;
  }
  bf__cl_rturn_emit_dispatch_phase(pstC->i64ConvID, pstC->i64BotID, pstC->i64TurnID,
                                   pstC->acTurnUid);
}

bool_t bf_cluster_rturn_dispatch(dm_in const struct bf_chat_dispatch_out *pstDisp,
                                 dm_io void *pvUser)
{
  bf_cluster_status_st stCl;
  bf__cl_rturn_ctx_st *pstCtx = NULL;
  const char *pcP = NULL;
  const char *pcA = NULL;

  (void)pvUser;
  memset(&stCl, 0, sizeof(stCl));
  if ((NULL == pstDisp) || ('\0' == pstDisp->acExecDeviceID[0]) ||
      (0 == strcmp(pstDisp->acExecDeviceID, "local")) || (DM_OK != bf_cluster_status_get(&stCl)) ||
      (0 == strcmp(pstDisp->acExecDeviceID, stCl.acLocalDeviceID)))
  {
    return DM_FALSE;
  }
  pstCtx = (bf__cl_rturn_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
  if (NULL == pstCtx)
  {
    (void)bf_chat_turn_finish(pstDisp->i64TurnID, pstDisp->i64ConvID, pstDisp->i64BotID,
                              "[Remote Device Error] out of memory dispatching remote turn", "{}",
                              "error", NULL, NULL);
    return DM_TRUE;
  }
  pstCtx->i64TurnID = pstDisp->i64TurnID;
  pstCtx->i64ConvID = pstDisp->i64ConvID;
  pstCtx->i64BotID = pstDisp->i64BotID;
  pstCtx->i64BindEpoch = pstDisp->i64BindEpoch;
  bf_str_copy(pstCtx->acTurnUid, sizeof(pstCtx->acTurnUid), pstDisp->acTurnUID);
  bf_str_copy(pstCtx->acBotUid, sizeof(pstCtx->acBotUid), pstDisp->acBotUID);
  bf_str_copy(pstCtx->acConvUid, sizeof(pstCtx->acConvUid), pstDisp->acConvUID);
  bf_str_copy(pstCtx->acOriginDev, sizeof(pstCtx->acOriginDev), stCl.acLocalDeviceID);
  bf_str_copy(pstCtx->acTargetDev, sizeof(pstCtx->acTargetDev), pstDisp->acExecDeviceID);
  pcP = (NULL != pstDisp->pcMergedPrompt) ? pstDisp->pcMergedPrompt : "";
  pcA = (NULL != pstDisp->pcDedupAttachJson) ? pstDisp->pcDedupAttachJson : "[]";
  pstCtx->pcPrompt = (char *)dm_malloc_tag(strlen(pcP) + 1u, DM_MEM_TAG_SCENARIO);
  pstCtx->pcAttach = (char *)dm_malloc_tag(strlen(pcA) + 1u, DM_MEM_TAG_SCENARIO);
  if ((NULL != pstCtx->pcPrompt) && (NULL != pstCtx->pcAttach))
  {
    memcpy(pstCtx->pcPrompt, pcP, strlen(pcP) + 1u);
    memcpy(pstCtx->pcAttach, pcA, strlen(pcA) + 1u);
  }
  bf__cl_out_register(pstCtx->i64TurnID, pstCtx->i64ConvID, pstCtx->i64BotID, 0, pstCtx->acTurnUid,
                      pstCtx->acBotUid, pstCtx->acTargetDev, "");
  if (DM_OK != dm_db_submit(bf__cl_rturn_lookup_uid_db, bf__cl_rturn_send_after_uid, pstCtx))
  {
    bf__cl_rturn_send_after_uid(DM_IO, pstCtx);
  }
  return DM_TRUE;
}

bool_t bf_cluster_rturn_has_active(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
  {
    if (DM_TRUE == g_astOutRTurns[u32I].bUsed)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

void bf_cluster_rturn_set_watchdog_cfg(dm_in uint32 u32SilenceTimeoutMs, dm_in uint32 u32TickMs)
{
  g_u32RTurnSilenceTimeoutMs =
      (u32SilenceTimeoutMs > 0u) ? u32SilenceTimeoutMs : BF_CL_RTURN_SILENCE_DEFAULT_MS;
  g_u32RTurnWatchdogTickMs = (u32TickMs > 0u) ? u32TickMs : BF_CL_RTURN_KEEPALIVE_MS;
  if (DM_TRUE == g_bRTurnKeepaliveArmed)
  {
    bf__cl_rturn_keepalive_sync();
  }
}

void bf_cluster_rturn_note_stream_activity(dm_in int64 i64TurnID, dm_in const char *pcTag,
                                           dm_in const char *pcPayloadJsonOpt)
{
  bf__cl_out_rturn_st *pstOut = NULL;
  bool_t bReal = DM_FALSE;

  if ((i64TurnID <= 0) || (NULL == pcTag) || ('\0' == pcTag[0]))
  {
    return;
  }
  pstOut = bf__cl_out_find(i64TurnID, 0);
  if (NULL == pstOut)
  {
    return;
  }
  if ((0 == strcmp(pcTag, "acp.chunk")) || (0 == strcmp(pcTag, "acp.thought")) ||
      (0 == strcmp(pcTag, "acp.tool")))
  {
    bReal = DM_TRUE;
  }
  else if (0 == strcmp(pcTag, "acp.phase"))
  {
    if ((NULL == pcPayloadJsonOpt) || (NULL == strstr(pcPayloadJsonOpt, "working_silent")))
    {
      bReal = DM_TRUE;
    }
  }
  if (DM_TRUE == bReal)
  {
    pstOut->u64LastRealStreamMonoMs = bf__cluster_now_mono_ms();
  }
}

bool_t bf_cluster_rturn_take_out_meta(dm_in int64 i64TurnID,
                                      dm_out bf_cluster_rturn_out_meta_st *pstOutOpt)
{
  bf__cl_out_rturn_st *pstSlot = NULL;
  if (NULL != pstOutOpt)
  {
    memset(pstOutOpt, 0, sizeof(*pstOutOpt));
  }
  if (i64TurnID <= 0)
  {
    return DM_FALSE;
  }
  pstSlot = bf__cl_out_find(i64TurnID, 0);
  if (NULL == pstSlot)
  {
    return DM_FALSE;
  }
  if (NULL != pstOutOpt)
  {
    pstOutOpt->i64ProjID = pstSlot->i64ProjID;
    bf_str_copy(pstOutOpt->acTargetDev, sizeof(pstOutOpt->acTargetDev), pstSlot->acTargetDev);
    bf_str_copy(pstOutOpt->acVendor, sizeof(pstOutOpt->acVendor), pstSlot->acVendor);
  }
  memset(pstSlot, 0, sizeof(*pstSlot));
  bf__cl_rturn_keepalive_sync();
  return DM_TRUE;
}

void bf_cluster_rturn_on_reconciled(dm_in int64 i64TurnID)
{
  (void)bf_cluster_rturn_take_out_meta(i64TurnID, NULL);
}

bool_t bf_cluster_rturn_is_in_flight(dm_in const char *pcOriginDeviceID,
                                     dm_in int64 i64OriginTurnID)
{
  return (NULL != bf__cl_in_find(pcOriginDeviceID, i64OriginTurnID)) ? DM_TRUE : DM_FALSE;
}

void bf_cluster_rturn_in_release(dm_in const char *pcOriginDeviceID, dm_in int64 i64OriginTurnID)
{
  bf__cl_in_remove(pcOriginDeviceID, i64OriginTurnID);
}

/* ========================================================================== */
/* 执行端流式回传、终态回写（含 2s 退避重试 <2 次）与入站解析                  */
/* ========================================================================== */

static void bf__cl_rfinish_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                                dm_io void *pvUser)
{
  bf__cl_rfinish_ctx_st *pstFin = (bf__cl_rfinish_ctx_st *)pvUser;
  bool_t bFailed = DM_FALSE;

  if (NULL == pstFin)
  {
    return;
  }
  bFailed = ((DM_OK != iRc) || (DM_TRUE == bf__cl_rturn_resp_is_error(pcRespJson, uRespLen)))
                ? DM_TRUE
                : DM_FALSE;
  if ((DM_TRUE == bFailed) && (DM_INVALID != iRc) && (DM_TRUE == g_stCluster.bInited) &&
      (pstFin->u8RetryCount < BF_CL_RFINISH_MAX_RETRIES))
  {
    if (DM_TRUE ==
        bf__cl_rturn_retry_add(BF_CL_RTURN_RETRY_KIND_RFINISH, BF_CL_RFINISH_RETRY_MS, pstFin))
    {
      static bf_dfx_rl_bucket_st s_stRfinRetryRl;
      pstFin->u8RetryCount++;
      BF_DFX_WARN_RL(
          &s_stRfinRetryRl, 60000u, 5u,
          (&(bf_dfx_ctx_st){
              .pcOp = "RTURN_RECONCILE_RETRY", .i32Rc = iRc, .i64Ms = BF_CL_RFINISH_RETRY_MS}),
          "retry=%u/%u", (unsigned)pstFin->u8RetryCount, (unsigned)BF_CL_RFINISH_MAX_RETRIES);
      return;
    }
  }
  if (DM_TRUE == bFailed)
  {
    static bf_dfx_rl_bucket_st s_stRfinFailRl;
    BF_DFX_WARN_RL(&s_stRfinFailRl, 60000u, 5u,
                   (&(bf_dfx_ctx_st){.pcOp = "RTURN_RECONCILE_FAIL", .i32Rc = iRc}), "retries=%u",
                   (unsigned)pstFin->u8RetryCount);
  }
  bf__cl_rfinish_free(pstFin);
}

static void bf__cl_rfinish_send(dm_io bf__cl_rfinish_ctx_st *pstFin)
{
  int iRc = DM_OK;
  if (NULL == pstFin)
  {
    return;
  }
  iRc = bf_svc_sync_rpc_call_peer_checked(pstFin->acOriginDev, BF_CL_RPC_DEV_TURN_RECONCILE, 0u,
                                          pstFin->pcRawJson, pstFin->uRawLen, 15000u,
                                          bf__cl_rfinish_done, pstFin);
  if (DM_OK != iRc)
  {
    bf__cl_rfinish_done(iRc, NULL, 0u, pstFin);
  }
}

void bf_cluster_rturn_stream(dm_in const char *pcOriginDev, dm_in int64 i64OriginTurnID,
                             dm_in int64 i64OriginConvID, dm_in int64 i64OriginBotID,
                             dm_in const char *pcTag, dm_in const char *pcPayloadJson,
                             dm_in size_t uPayloadLen, dm_io void *pvUser)
{
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char *pcPayloadCopy = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;

  (void)pvUser;
  if ((NULL == pcOriginDev) || ('\0' == pcOriginDev[0]) || (NULL == pcPayloadJson) ||
      (0u == uPayloadLen))
  {
    return;
  }
  pcPayloadCopy = (char *)dm_malloc_tag(uPayloadLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcPayloadCopy)
  {
    return;
  }
  memcpy(pcPayloadCopy, pcPayloadJson, uPayloadLen);
  pcPayloadCopy[uPayloadLen] = '\0';
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_free_tag(pcPayloadCopy);
    return;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_bool(pstDoc, pstO, "stream_event", DM_TRUE);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "turn_id", i64OriginTurnID);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "conv_id", i64OriginConvID);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "bot_id", i64OriginBotID);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "event_tag",
                                ((NULL != pcTag) && ('\0' != pcTag[0])) ? pcTag : "acp.chunk");
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "payload_json", pcPayloadCopy);
  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  dm_free_tag(pcPayloadCopy);
  if (NULL == pcRaw)
  {
    return;
  }
  (void)bf_svc_sync_rpc_call_peer_checked(pcOriginDev, BF_CL_RPC_DEV_TURN_RECONCILE, 0u, pcRaw,
                                          uLen, 5000u, NULL, NULL);
  dm_json_free(pcRaw);
}

void bf_cluster_rturn_finish(dm_in const bf_cluster_rturn_finish_in_st *pstIn, dm_io void *pvUser)
{
  const char *pcOriginDeviceID = (NULL != pstIn) ? pstIn->pcOriginDeviceID : NULL;
  int64 i64OriginTurnID = (NULL != pstIn) ? pstIn->i64OriginTurnID : 0;
  int64 i64OriginConvID = (NULL != pstIn) ? pstIn->i64OriginConvID : 0;
  int64 i64OriginBotID = (NULL != pstIn) ? pstIn->i64OriginBotID : 0;
  const char *pcStatus = (NULL != pstIn) ? pstIn->pcStatus : NULL;
  const char *pcReplyText = (NULL != pstIn) ? pstIn->pcReplyText : NULL;
  const char *pcThinkingText = (NULL != pstIn) ? pstIn->pcThinkingText : NULL;
  int64 i64ThinkingMs = (NULL != pstIn) ? pstIn->i64ThinkingMs : 0;
  const char *pcUsageJson = (NULL != pstIn) ? pstIn->pcUsageJson : NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  bf__cl_rfinish_ctx_st *pstFin = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;

  (void)pvUser;
  if (NULL == pstIn)
  {
    return;
  }
  bf__cl_in_remove(pcOriginDeviceID, i64OriginTurnID);
  if ((NULL == pcOriginDeviceID) || ('\0' == pcOriginDeviceID[0]) || (i64OriginTurnID <= 0) ||
      (i64OriginConvID <= 0) || (i64OriginBotID <= 0))
  {
    return;
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    return;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "turn_id", i64OriginTurnID);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "conv_id", i64OriginConvID);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "bot_id", i64OriginBotID);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "status",
                                ((NULL != pcStatus) && ('\0' != pcStatus[0])) ? pcStatus : "done");
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "reply_text",
                                (NULL != pcReplyText) ? pcReplyText : "");
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "thinking",
                                (NULL != pcThinkingText) ? pcThinkingText : "");
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "thinking_ms",
                                (i64ThinkingMs > 0) ? i64ThinkingMs : 0);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "usage_json",
                                ((NULL != pcUsageJson) && ('\0' != pcUsageJson[0])) ? pcUsageJson
                                                                                    : "{}");
  if ((NULL != pstIn->pcErrCode) && ('\0' != pstIn->pcErrCode[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "error_code", pstIn->pcErrCode);
  }
  if ((NULL != pstIn->pcVendor) && ('\0' != pstIn->pcVendor[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "vendor", pstIn->pcVendor);
  }
  if ((NULL != pstIn->pcExecDeviceID) && ('\0' != pstIn->pcExecDeviceID[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "exec_device_id", pstIn->pcExecDeviceID);
  }
  else
  {
    bf_cluster_status_st stClLocal;
    memset(&stClLocal, 0, sizeof(stClLocal));
    if ((DM_OK == bf_cluster_status_get(&stClLocal)) && ('\0' != stClLocal.acLocalDeviceID[0]))
    {
      (void)dm_json_mut_obj_add_str(pstDoc, pstO, "exec_device_id", stClLocal.acLocalDeviceID);
    }
  }
  if (pstIn->u32CooldownSec > 0u)
  {
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "cooldown_sec", (int64)pstIn->u32CooldownSec);
  }
  if (pstIn->i64CooldownResetAtMs > 0)
  {
    (void)dm_json_mut_obj_add_int(pstDoc, pstO, "cooldown_reset_at_ms",
                                  pstIn->i64CooldownResetAtMs);
  }
  if ((NULL != pstIn->pcTtlSource) && ('\0' != pstIn->pcTtlSource[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "ttl_source", pstIn->pcTtlSource);
  }
  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return;
  }
  pstFin = (bf__cl_rfinish_ctx_st *)dm_calloc_tag(1u, sizeof(*pstFin), DM_MEM_TAG_SCENARIO);
  if (NULL == pstFin)
  {
    dm_json_free(pcRaw);
    return;
  }
  pstFin->pcRawJson = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pstFin->pcRawJson)
  {
    dm_json_free(pcRaw);
    dm_free_tag(pstFin);
    return;
  }
  memcpy(pstFin->pcRawJson, pcRaw, uLen + 1u);
  pstFin->uRawLen = uLen;
  bf_str_copy(pstFin->acOriginDev, sizeof(pstFin->acOriginDev), pcOriginDeviceID);
  dm_json_free(pcRaw);
  bf__cl_rfinish_send(pstFin);
}

static int bf__cl_rturn_resolve_local_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__cl_rturn_ctx_st *pstC = (bf__cl_rturn_ctx_st *)pvUser;
  if ('\0' != pstC->acBotUid[0])
  {
    pstC->i64LocalBotID = bf_chat_bot_find_id_by_uid_db(pstDb, pstC->acBotUid);
  }
  if ('\0' != pstC->acConvUid[0])
  {
    pstC->i64LocalConvID = bf_chat_conv_find_id_by_uid_db(pstDb, pstC->acConvUid);
  }
  return DM_OK;
}

static bool_t bf__cl_rturn_schedule_db_retry(dm_io bf__cl_rturn_ctx_st *pstC)
{
  return bf__cl_rturn_retry_add(BF_CL_RTURN_RETRY_KIND_DB, BF_CL_RTURN_SYNC_RETRY_MS, pstC);
}

static void bf__cl_rturn_launch_local(dm_in int iDbRc, dm_io void *pvUser)
{
  static char s_acEmpty[] = "";
  static char s_acEmptyArr[] = "[]";
  bf__cl_rturn_ctx_st *pstC = (bf__cl_rturn_ctx_st *)pvUser;
  bf_cluster_rturn_exec_st stReq;
  bf_cluster_status_st stCl;
  bf__cl_in_rturn_st *pstIn = NULL;
  bool_t bMissing = DM_FALSE;

  (void)iDbRc;
  if (NULL == pstC)
  {
    return;
  }
  if (('\0' != pstC->acOriginDev[0]) && (pstC->i64TurnID > 0) &&
      (NULL == bf__cl_in_find(pstC->acOriginDev, pstC->i64TurnID)))
  {
    bf__cl_rturn_free(pstC);
    return;
  }
  bMissing =
      ((pstC->i64LocalBotID <= 0) || (('\0' != pstC->acConvUid[0]) && (pstC->i64LocalConvID <= 0)))
          ? DM_TRUE
          : DM_FALSE;
  if (DM_TRUE == bMissing)
  {
    if ((pstC->u8RetryCount < 1u) && (DM_TRUE == bf__cl_rturn_schedule_db_retry(pstC)))
    {
      pstC->u8RetryCount++;
      return;
    }
    if ('\0' != pstC->acOriginDev[0])
    {
      bf_cluster_rturn_finish_in_st stRf;
      memset(&stRf, 0, sizeof(stRf));
      stRf.pcOriginDeviceID = pstC->acOriginDev;
      stRf.i64OriginTurnID = pstC->i64TurnID;
      stRf.i64OriginConvID = pstC->i64ConvID;
      stRf.i64OriginBotID = pstC->i64BotID;
      stRf.pcStatus = "error";
      stRf.pcReplyText = "[Remote Device Error] bot/conversation not synced on exec device";
      stRf.pcThinkingText = "";
      stRf.pcUsageJson = "{}";
      stRf.pcErrCode = "REMOTE_SYNC_MISSING";
      bf_cluster_rturn_finish(&stRf, NULL);
    }
    else
    {
      bf__cl_in_remove(pstC->acOriginDev, pstC->i64TurnID);
    }
    bf__cl_rturn_free(pstC);
    return;
  }
  pstIn = bf__cl_in_find(pstC->acOriginDev, pstC->i64TurnID);
  if (NULL != pstIn)
  {
    pstIn->i64LocalBotID = pstC->i64LocalBotID;
  }
  memset(&stReq, 0, sizeof(stReq));
  memset(&stCl, 0, sizeof(stCl));
  (void)bf_cluster_status_get(&stCl);
  stReq.i64TurnID = pstC->i64TurnID;
  stReq.i64ConvID = pstC->i64LocalConvID;
  stReq.i64BotID = pstC->i64LocalBotID;
  bf_str_copy(stReq.acExecDeviceID, sizeof(stReq.acExecDeviceID), stCl.acLocalDeviceID);
  stReq.pcPrompt = (NULL != pstC->pcPrompt) ? pstC->pcPrompt : s_acEmpty;
  stReq.pcAttachJson = (NULL != pstC->pcAttach) ? pstC->pcAttach : s_acEmptyArr;
  bf_str_copy(stReq.acOriginDeviceID, sizeof(stReq.acOriginDeviceID), pstC->acOriginDev);
  stReq.i64OriginTurnID = pstC->i64TurnID;
  stReq.i64OriginConvID = pstC->i64ConvID;
  stReq.i64OriginBotID = pstC->i64BotID;
  if (NULL != pstC->pfExec)
  {
    pstC->pfExec(&stReq, pstC->pvExecUser);
  }
  else
  {
    bf__cl_in_remove(pstC->acOriginDev, pstC->i64TurnID);
  }
  bf__cl_rturn_free(pstC);
}

void bf_cluster_rturn_on_incoming(dm_in const char *pcOriginDeviceID, dm_in int64 i64TurnID,
                                  dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                  dm_in const char *pcBotUid, dm_in const char *pcConvUid,
                                  dm_in const char *pcPrompt, dm_in const char *pcAttachJson,
                                  dm_in bf_cluster_rturn_local_exec_fn pfExec, dm_io void *pvUser)
{
  bf__cl_rturn_ctx_st *pstC = NULL;
  const char *pcP = (NULL != pcPrompt) ? pcPrompt : "";
  const char *pcA = (NULL != pcAttachJson) ? pcAttachJson : "[]";

  if (DM_FALSE == bf__cl_in_register(pcOriginDeviceID, i64TurnID, 0))
  {
    static bf_dfx_rl_bucket_st s_stInDedupRl;
    BF_DFX_INFO_RL(&s_stInDedupRl, 60000u, 5u,
                   (&(bf_dfx_ctx_st){.pcOp = "RTURN_IN_DEDUP", .i64TurnID = i64TurnID}),
                   "origin=%s", (NULL != pcOriginDeviceID) ? pcOriginDeviceID : "");
    return;
  }
  pstC = (bf__cl_rturn_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    bf__cl_in_remove(pcOriginDeviceID, i64TurnID);
    return;
  }
  pstC->i64TurnID = i64TurnID;
  pstC->i64ConvID = i64ConvID;
  pstC->i64BotID = i64BotID;
  pstC->i64LocalBotID = ('\0' == ((NULL != pcBotUid) ? pcBotUid[0] : '\0')) ? i64BotID : 0;
  pstC->i64LocalConvID = 0;
  bf_str_copy(pstC->acOriginDev, sizeof(pstC->acOriginDev), pcOriginDeviceID);
  bf_str_copy(pstC->acBotUid, sizeof(pstC->acBotUid), pcBotUid);
  bf_str_copy(pstC->acConvUid, sizeof(pstC->acConvUid), pcConvUid);
  pstC->pfExec = pfExec;
  pstC->pvExecUser = pvUser;
  pstC->pcPrompt = (char *)dm_malloc_tag(strlen(pcP) + 1u, DM_MEM_TAG_SCENARIO);
  pstC->pcAttach = (char *)dm_malloc_tag(strlen(pcA) + 1u, DM_MEM_TAG_SCENARIO);
  if ((NULL != pstC->pcPrompt) && (NULL != pstC->pcAttach))
  {
    memcpy(pstC->pcPrompt, pcP, strlen(pcP) + 1u);
    memcpy(pstC->pcAttach, pcA, strlen(pcA) + 1u);
  }
  if (DM_OK != dm_db_submit(bf__cl_rturn_resolve_local_db, bf__cl_rturn_launch_local, pstC))
  {
    bf__cl_rturn_launch_local(DM_IO, pstC);
  }
}

bool_t bf_cluster_rturn_in_origin_for_bot(dm_in int64 i64LocalBotID, dm_in int64 i64TurnID,
                                          dm_out char *pcOriginOut, dm_in size_t uCap)
{
  uint32 u32I = 0u;

  if ((i64LocalBotID <= 0) || (NULL == pcOriginOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcOriginOut[0] = '\0';
  for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
  {
    const bf__cl_in_rturn_st *pstE = &g_astInRTurns[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64LocalBotID == i64LocalBotID) &&
        ((i64TurnID <= 0) || (pstE->i64OriginTurnID == i64TurnID)) &&
        ('\0' != pstE->acOriginDev[0]))
    {
      bf_str_copy(pcOriginOut, uCap, pstE->acOriginDev);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

int64 bf_cluster_rturn_out_turn_for_bot(dm_in int64 i64LocalBotID, dm_in const char *pcTargetDev)
{
  uint32 u32I = 0u;

  if (i64LocalBotID <= 0)
  {
    return 0;
  }
  for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
  {
    const bf__cl_out_rturn_st *pstE = &g_astOutRTurns[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64BotID == i64LocalBotID) &&
        ((NULL == pcTargetDev) || ('\0' == pcTargetDev[0]) ||
         (0 == strcmp(pstE->acTargetDev, pcTargetDev))))
    {
      return pstE->i64TurnID;
    }
  }
  return 0;
}

bool_t bf_cluster_rturn_out_target_for_turn(dm_in int64 i64TurnID, dm_out char *pcTargetOut,
                                            dm_in size_t uCap)
{
  uint32 u32I = 0u;
  if ((i64TurnID <= 0) || (NULL == pcTargetOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcTargetOut[0] = '\0';
  for (u32I = 0u; u32I < BF_CL_RTURN_TABLE_MAX; u32I++)
  {
    const bf__cl_out_rturn_st *pstE = &g_astOutRTurns[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64TurnID == i64TurnID) &&
        ('\0' != pstE->acTargetDev[0]))
    {
      bf_str_copy(pcTargetOut, uCap, pstE->acTargetDev);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}
