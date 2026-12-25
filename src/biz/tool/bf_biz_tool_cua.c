/**
 ******************************************************************************
 * @file    bf_biz_tool_cua.c
 * @brief   B4 受控桌面 CUA 操控服务实现：2,000ms 本机人工活跃精准让权、
 *          15s 全局独占租约防抢占、tool_cu_audit 审计落库与 AUD-15 移动端
 *          强释放硬隔离（零外部遥测与外传代码）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.cua"

#include "bf_biz_tool_priv.h"

#include <dm/db.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <string.h>

static bool_t bf__tool_cua_action_valid(dm_in const char *pcAction)
{
  static const char *const s_apcActions[] = {"click", "dblclick", "rclick", "drag", "scroll",
                                             "type",  "key",      "hotkey", "shot"};
  uint32 u32I = 0u;

  if ((NULL == pcAction) || ('\0' == pcAction[0]))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < ARRAY_SIZE(s_apcActions); u32I++)
  {
    if (0 == strcmp(pcAction, s_apcActions[u32I]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf__tool_cua_channel_valid(dm_in const char *pcKind)
{
  if ((NULL == pcKind) || ('\0' == pcKind[0]))
  {
    return DM_TRUE;
  }
  return ((0 == strcmp(pcKind, "local")) || (0 == strcmp(pcKind, "peer_exec")) ||
          (0 == strcmp(pcKind, "mobile_takeover")) || (0 == strcmp(pcKind, "human_takeover")))
             ? DM_TRUE
             : DM_FALSE;
}

static int bf__tool_cua_insert_audit_db(dm_in dm_db_st *pstDb,
                                        dm_in const bf_tool_cua_action_req_st *pstReq,
                                        dm_in const char *pcStatus, dm_in int64 i64NowMs,
                                        dm_out int64 *pi64AuditIdOut)
{
  dm_stmt_st *pstStmt = NULL;
  const char *pcTarget = (NULL != pstReq->pcTargetDesc) ? pstReq->pcTargetDesc : "";
  const char *pcShot = (NULL != pstReq->pcScreenshotPath) ? pstReq->pcScreenshotPath : "";
  const char *pcRemDev = (NULL != pstReq->pcRemoteDeviceID) ? pstReq->pcRemoteDeviceID : "";
  const char *pcChan = ((NULL != pstReq->pcChannelKind) && ('\0' != pstReq->pcChannelKind[0]))
                           ? pstReq->pcChannelKind
                           : "local";
  int iRc = DM_OK;

  if (NULL == pstDb)
  {
    return DM_OK;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO tool_cu_audit(proj_id, bot_id, turn_id, action, target_desc, "
                   "status, screenshot_path, remote_device_id, channel_kind, created_ms) "
                   "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10);",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstReq->i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 2, pstReq->i64BotID);
    (void)dm_db_bind_int64(pstStmt, 3, pstReq->i64TurnID);
    (void)dm_db_bind_text(pstStmt, 4, pstReq->pcAction, -1);
    (void)dm_db_bind_text(pstStmt, 5, pcTarget, -1);
    (void)dm_db_bind_text(pstStmt, 6, pcStatus, -1);
    (void)dm_db_bind_text(pstStmt, 7, pcShot, -1);
    (void)dm_db_bind_text(pstStmt, 8, pcRemDev, -1);
    (void)dm_db_bind_text(pstStmt, 9, pcChan, -1);
    (void)dm_db_bind_int64(pstStmt, 10, i64NowMs);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == iRc)
  {
    int64 i64RowID = dm_db_last_rowid(pstDb);
    iRc = dm_db_commit(pstDb);
    if ((DM_OK == iRc) && (NULL != pi64AuditIdOut))
    {
      *pi64AuditIdOut = i64RowID;
    }
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

/* 校验 2000ms 人工活跃让权与 15s 独占租约（纯内存快路径，不碰 DB） */
static int bf__tool_cua_acquire_gate(dm_in const bf_tool_cua_action_req_st *pstReq,
                                     dm_out int64 *pi64NowOut, dm_out const char **ppcAuditStatus,
                                     dm_out bf_tool_cua_exec_fn *ppfExec, dm_out void **ppvUser)
{
  int64 i64Now = 0;
  uint64 u64IdleMs = UINT64_MAX;
  bool_t bIsHuman = DM_FALSE;

  *pi64NowOut = 0;
  *ppcAuditStatus = "error";
  if (NULL != ppfExec)
  {
    *ppfExec = NULL;
  }
  if (NULL != ppvUser)
  {
    *ppvUser = NULL;
  }

  if ((DM_FALSE == g_stBizTool.bInited) || (NULL == pstReq))
  {
    return DM_INVALID;
  }
  if ((DM_FALSE == bf__tool_cua_action_valid(pstReq->pcAction)) ||
      (DM_FALSE == bf__tool_cua_channel_valid(pstReq->pcChannelKind)))
  {
    return DM_INVALID;
  }
  bIsHuman =
      ((NULL != pstReq->pcChannelKind) && (0 == strcmp(pstReq->pcChannelKind, "human_takeover")))
          ? DM_TRUE
          : DM_FALSE;
  if ((DM_FALSE == bIsHuman) && (pstReq->i64BotID <= 0))
  {
    return DM_INVALID;
  }

  i64Now = (pstReq->i64NowMs > 0) ? pstReq->i64NowMs : bf_now_utc_ms();
  *pi64NowOut = i64Now;

  /* 1. 铁律 #3：本机人工键鼠 < 2,000 ms 内活跃立即精准让权（human_takeover 通道豁免） */
  if (DM_FALSE == bIsHuman)
  {
    if (pstReq->i64HumanIdleMs >= 0)
    {
      u64IdleMs = (uint64)pstReq->i64HumanIdleMs;
    }
    else if (NULL != g_stBizTool.pfGetHumanIdleMs)
    {
      u64IdleMs = g_stBizTool.pfGetHumanIdleMs(g_stBizTool.pvUser);
    }
    if (u64IdleMs < (uint64)BF_CUA_IDLE_YIELD_MS)
    {
      *ppcAuditStatus = "user_active";
      return BF_TOOL_E_TAKEOVER_ACTIVE;
    }
  }

  /* 2. 铁律 #4：15 秒全局独占租约校验与续期（human_takeover 释放 Bot 租约且不占 Bot 租约） */
  dm_mutex_lock(&g_stBizTool.stLock);
  if ((DM_TRUE == g_stBizTool.stCuaLease.bHeld) && (i64Now >= g_stBizTool.stCuaLease.i64ExpireMs))
  {
    bool_t bPaused = g_stBizTool.stCuaLease.bTakeoverPaused;
    memset(&g_stBizTool.stCuaLease, 0, sizeof(g_stBizTool.stCuaLease));
    g_stBizTool.stCuaLease.bTakeoverPaused = bPaused;
  }

  if (DM_TRUE == g_stBizTool.stCuaLease.bTakeoverPaused)
  {
    dm_mutex_unlock(&g_stBizTool.stLock);
    *ppcAuditStatus = "user_active";
    return BF_TOOL_E_TAKEOVER_ACTIVE;
  }

  if (DM_TRUE == bIsHuman)
  {
    if (DM_TRUE == g_stBizTool.stCuaLease.bHeld)
    {
      g_stBizTool.stCuaLease.bHeld = DM_FALSE;
      g_stBizTool.stCuaLease.i64ProjID = 0;
      g_stBizTool.stCuaLease.i64BotID = 0;
      g_stBizTool.stCuaLease.i64TurnID = 0;
      g_stBizTool.stCuaLease.acHolderDev[0] = '\0';
      g_stBizTool.stCuaLease.i64ExpireMs = 0;
    }
    if (NULL != ppfExec)
    {
      *ppfExec = g_stBizTool.pfExecCua;
    }
    if (NULL != ppvUser)
    {
      *ppvUser = g_stBizTool.pvUser;
    }
    dm_mutex_unlock(&g_stBizTool.stLock);
    *ppcAuditStatus = "ok";
    return DM_OK;
  }

  if ((DM_TRUE == g_stBizTool.stCuaLease.bHeld) &&
      (g_stBizTool.stCuaLease.i64BotID != pstReq->i64BotID))
  {
    dm_mutex_unlock(&g_stBizTool.stLock);
    *ppcAuditStatus = "busy";
    return DM_BUSY;
  }

  g_stBizTool.stCuaLease.bHeld = DM_TRUE;
  g_stBizTool.stCuaLease.i64ProjID = pstReq->i64ProjID;
  g_stBizTool.stCuaLease.i64BotID = pstReq->i64BotID;
  g_stBizTool.stCuaLease.i64TurnID = pstReq->i64TurnID;
  bf_str_copy(g_stBizTool.stCuaLease.acHolderDev, sizeof(g_stBizTool.stCuaLease.acHolderDev),
              (NULL != pstReq->pcRemoteDeviceID) ? pstReq->pcRemoteDeviceID : "");
  g_stBizTool.stCuaLease.i64ExpireMs = i64Now + BF_CUA_LEASE_TTL_MS;
  if (NULL != ppfExec)
  {
    *ppfExec = g_stBizTool.pfExecCua;
  }
  if (NULL != ppvUser)
  {
    *ppvUser = g_stBizTool.pvUser;
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
  *ppcAuditStatus = "ok";
  return DM_OK;
}

typedef struct bf__cua_audit_job_ctx
{
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64TurnID;
  char acAction[24];
  char acTargetDesc[256];
  char acStatus[24];
  char acScreenshotPath[256];
  char acRemoteDeviceID[64];
  char acChannelKind[24];
  int64 i64NowMs;
  int iActionRc;
  int64 i64AuditID;
  bf_tool_cua_done_cb pfDone;
  void *pvUser;
} bf__cua_audit_job_ctx_st;

static int bf__tool_cua_audit_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__cua_audit_job_ctx_st *pstJ = (bf__cua_audit_job_ctx_st *)pvUser;
  bf_tool_cua_action_req_st stReq;

  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = pstJ->i64ProjID;
  stReq.i64BotID = pstJ->i64BotID;
  stReq.i64TurnID = pstJ->i64TurnID;
  stReq.pcAction = pstJ->acAction;
  stReq.pcTargetDesc = pstJ->acTargetDesc;
  stReq.pcScreenshotPath = pstJ->acScreenshotPath;
  stReq.pcRemoteDeviceID = pstJ->acRemoteDeviceID;
  stReq.pcChannelKind = pstJ->acChannelKind;
  return bf__tool_cua_insert_audit_db(pstDb, &stReq, pstJ->acStatus, pstJ->i64NowMs,
                                      &pstJ->i64AuditID);
}

static void bf__tool_cua_audit_done(dm_in int iDbRc, dm_io void *pvUser)
{
  bf__cua_audit_job_ctx_st *pstJ = (bf__cua_audit_job_ctx_st *)pvUser;
  int iFinalRc = (DM_OK != pstJ->iActionRc) ? pstJ->iActionRc : iDbRc;

  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iFinalRc, pstJ->i64AuditID, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

/* 非 DB 线程入口：在 DB 线程外调用可选 pfExecCua 动作钩子，并异步投递审计至 DB 线程（P2-4） */
int bf_biz_tool_cua_execute(dm_in const bf_tool_cua_action_req_st *pstReq,
                            dm_in bf_tool_cua_done_cb pfDone, dm_io void *pvUser)
{
  int64 i64Now = 0;
  const char *pcStatus = "error";
  bf_tool_cua_exec_fn pfExec = NULL;
  void *pvExecUser = NULL;
  bf__cua_audit_job_ctx_st *pstJob = NULL;
  int iRc = DM_OK;
  int iSubRc = DM_OK;

  iRc = bf__tool_cua_acquire_gate(pstReq, &i64Now, &pcStatus, &pfExec, &pvExecUser);
  if (DM_INVALID == iRc)
  {
    return DM_INVALID;
  }
  if ((DM_OK == iRc) && (NULL != pfExec))
  {
    iRc = pfExec(pstReq, pvExecUser);
    pcStatus = (DM_OK == iRc) ? "ok" : ((DM_PERM == iRc) ? "permission_denied" : "failed");
  }

  pstJob = (bf__cua_audit_job_ctx_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJob)
  {
    return (DM_OK != iRc) ? iRc : DM_ALLOC;
  }
  pstJob->i64ProjID = pstReq->i64ProjID;
  pstJob->i64BotID = pstReq->i64BotID;
  pstJob->i64TurnID = pstReq->i64TurnID;
  bf_str_copy(pstJob->acAction, sizeof(pstJob->acAction), pstReq->pcAction);
  bf_str_copy(pstJob->acTargetDesc, sizeof(pstJob->acTargetDesc), pstReq->pcTargetDesc);
  bf_str_copy(pstJob->acStatus, sizeof(pstJob->acStatus), pcStatus);
  bf_str_copy(pstJob->acScreenshotPath, sizeof(pstJob->acScreenshotPath), pstReq->pcScreenshotPath);
  bf_str_copy(pstJob->acRemoteDeviceID, sizeof(pstJob->acRemoteDeviceID), pstReq->pcRemoteDeviceID);
  bf_str_copy(pstJob->acChannelKind, sizeof(pstJob->acChannelKind),
              ((NULL != pstReq->pcChannelKind) && ('\0' != pstReq->pcChannelKind[0]))
                  ? pstReq->pcChannelKind
                  : "local");
  pstJob->i64NowMs = i64Now;
  pstJob->iActionRc = iRc;
  pstJob->pfDone = pfDone;
  pstJob->pvUser = pvUser;

  iSubRc = dm_db_submit(bf__tool_cua_audit_job, bf__tool_cua_audit_done, pstJob);
  if (DM_OK != iSubRc)
  {
    dm_free_tag(pstJob);
    return (DM_OK != iRc) ? iRc : iSubRc;
  }
  return iRc;
}

int bf_biz_tool_cua_audit_async(dm_in const bf_tool_cua_action_req_st *pstReq,
                                dm_in const char *pcStatus)
{
  bf__cua_audit_job_ctx_st *pstJob = NULL;
  int iSubRc = DM_OK;

  if ((DM_FALSE == g_stBizTool.bInited) || (NULL == pstReq) || (NULL == pstReq->pcAction) ||
      ('\0' == pstReq->pcAction[0]))
  {
    return DM_INVALID;
  }
  pstJob = (bf__cua_audit_job_ctx_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  pstJob->i64ProjID = pstReq->i64ProjID;
  pstJob->i64BotID = pstReq->i64BotID;
  pstJob->i64TurnID = pstReq->i64TurnID;
  bf_str_copy(pstJob->acAction, sizeof(pstJob->acAction), pstReq->pcAction);
  bf_str_copy(pstJob->acTargetDesc, sizeof(pstJob->acTargetDesc), pstReq->pcTargetDesc);
  bf_str_copy(pstJob->acStatus, sizeof(pstJob->acStatus),
              ((NULL != pcStatus) && ('\0' != pcStatus[0])) ? pcStatus : "ok");
  bf_str_copy(pstJob->acScreenshotPath, sizeof(pstJob->acScreenshotPath), pstReq->pcScreenshotPath);
  bf_str_copy(pstJob->acRemoteDeviceID, sizeof(pstJob->acRemoteDeviceID), pstReq->pcRemoteDeviceID);
  bf_str_copy(pstJob->acChannelKind, sizeof(pstJob->acChannelKind),
              ((NULL != pstReq->pcChannelKind) && ('\0' != pstReq->pcChannelKind[0]))
                  ? pstReq->pcChannelKind
                  : "local");
  pstJob->i64NowMs = (pstReq->i64NowMs > 0) ? pstReq->i64NowMs : bf_now_utc_ms();
  pstJob->iActionRc = DM_OK;
  iSubRc = dm_db_submit(bf__tool_cua_audit_job, bf__tool_cua_audit_done, pstJob);
  if (DM_OK != iSubRc)
  {
    dm_free_tag(pstJob);
    return iSubRc;
  }
  return DM_OK;
}

/* DB 线程纯校验+落库入口（严禁在 DB 线程内同步执行阻塞 pfExecCua 平台操控钩子，防串行 DB 队列卡死）
 */
int bf_biz_tool_cua_action_db(dm_in dm_db_st *pstDb, dm_in const bf_tool_cua_action_req_st *pstReq,
                              dm_out int64 *pi64AuditIdOut)
{
  int64 i64Now = 0;
  const char *pcStatus = "error";
  int iGateRc = DM_OK;
  int iDbRc = DM_OK;

  if (NULL != pi64AuditIdOut)
  {
    *pi64AuditIdOut = 0;
  }
  iGateRc = bf__tool_cua_acquire_gate(pstReq, &i64Now, &pcStatus, NULL, NULL);
  if (DM_INVALID == iGateRc)
  {
    return DM_INVALID;
  }

  iDbRc = bf__tool_cua_insert_audit_db(pstDb, pstReq, pcStatus, i64Now, pi64AuditIdOut);
  if (DM_OK != iGateRc)
  {
    return iGateRc;
  }
  return iDbRc;
}

int bf_biz_tool_cua_lease_status(dm_in int64 i64NowMs, dm_out bf_cua_lease_st *pstOut)
{
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();

  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  if (DM_FALSE == g_stBizTool.bInited)
  {
    return DM_OK;
  }

  dm_mutex_lock(&g_stBizTool.stLock);
  if ((DM_TRUE == g_stBizTool.stCuaLease.bHeld) && (i64Now >= g_stBizTool.stCuaLease.i64ExpireMs))
  {
    bool_t bPaused = g_stBizTool.stCuaLease.bTakeoverPaused;
    memset(&g_stBizTool.stCuaLease, 0, sizeof(g_stBizTool.stCuaLease));
    g_stBizTool.stCuaLease.bTakeoverPaused = bPaused;
  }
  *pstOut = g_stBizTool.stCuaLease;
  dm_mutex_unlock(&g_stBizTool.stLock);
  return DM_OK;
}

void bf_biz_tool_cua_set_takeover_paused(dm_in bool_t bPaused)
{
  if (DM_FALSE == g_stBizTool.bInited)
  {
    return;
  }
  dm_mutex_lock(&g_stBizTool.stLock);
  g_stBizTool.stCuaLease.bTakeoverPaused = bPaused;
  if (DM_TRUE == bPaused)
  {
    g_stBizTool.stCuaLease.bHeld = DM_FALSE;
    g_stBizTool.stCuaLease.i64ProjID = 0;
    g_stBizTool.stCuaLease.i64BotID = 0;
    g_stBizTool.stCuaLease.i64TurnID = 0;
    g_stBizTool.stCuaLease.acHolderDev[0] = '\0';
    g_stBizTool.stCuaLease.i64ExpireMs = 0;
  }
  dm_mutex_unlock(&g_stBizTool.stLock);
}

/* AUD-15 不可妥协红线：MOBILE 角色严禁调用 tool.cu.lease.release(5665)，强拦返 DM_PERM(-100008) */
int bf_biz_tool_cua_lease_release(dm_in uint32 u32CallerRole, dm_in bool_t bForce,
                                  dm_in int64 i64BotIDOpt)
{
  if (DM_FALSE == g_stBizTool.bInited)
  {
    return DM_INVALID;
  }
  if ((0u != (u32CallerRole & DM_ROLE_MOBILE)) ||
      (0u == (u32CallerRole & (DM_ROLE_UI | DM_ROLE_CLI))))
  {
    return DM_PERM;
  }

  dm_mutex_lock(&g_stBizTool.stLock);
  if ((DM_FALSE == bForce) && (DM_TRUE == g_stBizTool.stCuaLease.bHeld) && (i64BotIDOpt > 0) &&
      (g_stBizTool.stCuaLease.i64BotID != i64BotIDOpt))
  {
    dm_mutex_unlock(&g_stBizTool.stLock);
    return DM_PERM;
  }
  g_stBizTool.stCuaLease.bHeld = DM_FALSE;
  g_stBizTool.stCuaLease.i64ProjID = 0;
  g_stBizTool.stCuaLease.i64BotID = 0;
  g_stBizTool.stCuaLease.i64TurnID = 0;
  g_stBizTool.stCuaLease.acHolderDev[0] = '\0';
  g_stBizTool.stCuaLease.i64ExpireMs = 0;
  dm_mutex_unlock(&g_stBizTool.stLock);
  return DM_OK;
}

int bf_biz_tool_cua_audit_list_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjIDOpt,
                                  dm_in uint32 u32Limit, dm_out bf_tool_cu_audit_item_st *pastOut,
                                  dm_in uint32 u32Cap, dm_out uint32 *pu32Count)
{
  uint32 u32EffLimit = (0u == u32Limit) ? BF_CUA_AUDIT_LIMIT_DEFAULT : u32Limit;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pu32Count))
  {
    return DM_INVALID;
  }
  *pu32Count = 0u;
  if (u32EffLimit > BF_CUA_AUDIT_LIMIT_MAX)
  {
    u32EffLimit = BF_CUA_AUDIT_LIMIT_MAX;
  }

  if (i64ProjIDOpt > 0)
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, proj_id, bot_id, turn_id, action, target_desc, status, "
                     "screenshot_path, remote_device_id, channel_kind, created_ms "
                     "FROM tool_cu_audit WHERE proj_id=?1 ORDER BY created_ms DESC, id DESC "
                     "LIMIT ?2;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64ProjIDOpt);
      (void)dm_db_bind_int(pstStmt, 2, (int)u32EffLimit);
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, proj_id, bot_id, turn_id, action, target_desc, status, "
                     "screenshot_path, remote_device_id, channel_kind, created_ms "
                     "FROM tool_cu_audit ORDER BY created_ms DESC, id DESC LIMIT ?1;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int(pstStmt, 1, (int)u32EffLimit);
    }
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }

  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    if ((NULL != pastOut) && (u32Cnt < u32Cap))
    {
      bf_tool_cu_audit_item_st *pstIt = &pastOut[u32Cnt];
      memset(pstIt, 0, sizeof(*pstIt));
      pstIt->i64ID = dm_db_col_int64(pstStmt, 0);
      pstIt->i64ProjID = dm_db_col_int64(pstStmt, 1);
      pstIt->i64BotID = dm_db_col_int64(pstStmt, 2);
      pstIt->i64TurnID = dm_db_col_int64(pstStmt, 3);
      bf_str_copy(pstIt->acAction, sizeof(pstIt->acAction), dm_db_col_text(pstStmt, 4));
      bf_str_copy(pstIt->acTargetDesc, sizeof(pstIt->acTargetDesc), dm_db_col_text(pstStmt, 5));
      bf_str_copy(pstIt->acStatus, sizeof(pstIt->acStatus), dm_db_col_text(pstStmt, 6));
      bf_str_copy(pstIt->acScreenshotPath, sizeof(pstIt->acScreenshotPath),
                  dm_db_col_text(pstStmt, 7));
      bf_str_copy(pstIt->acRemoteDeviceID, sizeof(pstIt->acRemoteDeviceID),
                  dm_db_col_text(pstStmt, 8));
      bf_str_copy(pstIt->acChannelKind, sizeof(pstIt->acChannelKind), dm_db_col_text(pstStmt, 9));
      pstIt->i64CreatedMs = dm_db_col_int64(pstStmt, 10);
    }
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  *pu32Count = ((NULL != pastOut) && (u32Cnt > u32Cap)) ? u32Cap : u32Cnt;
  return DM_OK;
}

void bf__tool_cua_reset(void)
{
  memset(&g_stBizTool.stCuaLease, 0, sizeof(g_stBizTool.stCuaLease));
}
