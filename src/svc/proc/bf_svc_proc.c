/**
 ******************************************************************************
 * @file    bf_svc_proc.c
 * @brief   M1 进程管理公共服务实现（128 槽位代次句柄、500ms×2 看门狗、脱敏环境、
 *          proc_pids.json 孤儿核对清理、PTY 托管与常驻空闲回收/指数退避重启）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.proc"

#include "bf_mem_tags.h"
#include "bf_svc_proc_priv.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"

#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

/* ============================ 模块常量 ============================ */

#define BF__PROC_DEFAULT_WATCH_MS 500u
#define BF__PROC_DEFAULT_IDLE_SEC 900u
#define BF__PROC_DEFAULT_MAX_SEC 600u
#define BF__PROC_GRACE_MS 10000u
#define BF__PROC_DEFAULT_RESTART_BASE_MS 200u
#define BF__PROC_RESTART_CAP_MS 60000ull
#define BF__PROC_DEFAULT_MAX_RESTARTS 5u
#define BF__PROC_WATCH_DEAD_TICKS 2u
#define BF__PROC_ENV_MAX_PATH_BYTES 32768u

#define BF__TIMER_ST_CLOSED 0u
#define BF__TIMER_ST_OPEN 1u
#define BF__TIMER_ST_CLOSING 2u

bf__proc_mgr_st g_stProcMgr;

/* ============================ 槽位管理与共享定时器 ============================ */

static void bf__proc_on_timer(dm_in dm_timer_st *pstTimer);
static void bf__proc_timer_sync(void);
static int bf__proc_launch_slot(dm_io bf__proc_slot_st *pstS);

static void bf__proc_fill_info(dm_in const bf__proc_slot_st *pstS, dm_out bf_proc_info_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->hProc = pstS->hProc;
  pstOut->iPid = pstS->iPid;
  pstOut->u8Kind = pstS->u8Kind;
  pstOut->u8State = pstS->u8State;
  pstOut->u8EndWhy = pstS->u8EndWhy;
  memcpy(pstOut->acLabel, pstS->acLabel, sizeof(pstOut->acLabel));
  pstOut->u32Holds = pstS->u32Holds;
  pstOut->u32Restarts = pstS->u32Restarts;
  pstOut->u64StartMs = pstS->u64StartMs;
  pstOut->u64IdleSinceMs = pstS->u64IdleSinceMs;
  return;
}

static void bf__proc_emit_change(dm_in const bf__proc_slot_st *pstS)
{
  bf_proc_info_st stInfo;

  if (NULL == g_stProcMgr.pfOnChange)
  {
    return;
  }
  bf__proc_fill_info(pstS, &stInfo);
  g_stProcMgr.pfOnChange(&stInfo, g_stProcMgr.pvUser);
  return;
}

static void bf__proc_deadline_min(dm_io bool_t *pbHas, dm_io uint64 *pu64Best, dm_in uint64 u64Cand)
{
  if ((DM_FALSE == *pbHas) || ((int64)(u64Cand - *pu64Best) < 0))
  {
    *pbHas = DM_TRUE;
    *pu64Best = u64Cand;
  }
}

static bool_t bf__proc_slot_next_deadline(dm_in const bf__proc_slot_st *pstS,
                                          dm_out uint64 *pu64DeadlineOut)
{
  bool_t bHas = DM_FALSE;
  uint64 u64Best = 0u;

  if (BF_PROC_ST_FREE == pstS->u8State)
  {
    return DM_FALSE;
  }
  if (BF_PROC_ST_BACKOFF == pstS->u8State)
  {
    *pu64DeadlineOut = pstS->u64RestartAtMonoMs;
    return DM_TRUE;
  }
  if (BF_PROC_ST_RUN != pstS->u8State)
  {
    return DM_FALSE;
  }
  if (pstS->u32SilenceMs > 0u)
  {
    bf__proc_deadline_min(&bHas, &u64Best, pstS->u64LastOutMonoMs + (uint64)pstS->u32SilenceMs);
  }
  if (DM_TRUE == pstS->bRootExited)
  {
    bf__proc_deadline_min(&bHas, &u64Best, pstS->u64NextWatchMonoMs);
  }
  if ((BF_PROC_RESIDENT == pstS->u8Kind) && (0u == pstS->u32Holds) && (pstS->u32IdleSec > 0u))
  {
    bf__proc_deadline_min(&bHas, &u64Best,
                          pstS->u64IdleSinceMonoMs + ((uint64)pstS->u32IdleSec * 1000ull));
  }
  if ((BF_PROC_ONESHOT == pstS->u8Kind) && (pstS->u32MaxSec > 0u))
  {
    bf__proc_deadline_min(&bHas, &u64Best,
                          pstS->u64SpawnMonoMs + ((uint64)pstS->u32MaxSec * 1000ull));
  }
  if (DM_TRUE == bHas)
  {
    *pu64DeadlineOut = u64Best;
  }
  return bHas;
}

static bool_t bf__proc_next_deadline(dm_out uint64 *pu64DeadlineOut)
{
  bool_t bHas = DM_FALSE;
  uint64 u64Best = 0u;
  uint32 u32Idx = 0u;

  for (u32Idx = 0u; u32Idx < BF_PROC_MAX; u32Idx++)
  {
    uint64 u64SlotDl = 0u;
    if (DM_TRUE == bf__proc_slot_next_deadline(&g_stProcMgr.astSlots[u32Idx], &u64SlotDl))
    {
      bf__proc_deadline_min(&bHas, &u64Best, u64SlotDl);
    }
  }
  if (DM_TRUE == bHas)
  {
    *pu64DeadlineOut = u64Best;
  }
  return bHas;
}

static void bf__proc_on_timer_close(dm_in dm_handle_st *pstHandle)
{
  uint64 u64Unused = 0u;

  (void)pstHandle;
  g_stProcMgr.u8TimerState = BF__TIMER_ST_CLOSED;
  g_stProcMgr.bTimerArmed = DM_FALSE;
  g_stProcMgr.u64TimerDeadlineMs = 0u;
  if ((DM_TRUE == g_stProcMgr.bInited) && (DM_TRUE == bf__proc_next_deadline(&u64Unused)))
  {
    bf__proc_timer_sync();
  }
  return;
}

static void bf__proc_timer_sync(void)
{
  uint64 u64NextDeadline = 0u;
  bool_t bNeed =
      (DM_TRUE == g_stProcMgr.bInited) ? bf__proc_next_deadline(&u64NextDeadline) : DM_FALSE;

  if (DM_TRUE == bNeed)
  {
    uint64 u64Now = (uint64)bf_now_mono_ms();
    int64 i64Diff = (int64)(u64NextDeadline - u64Now);
    uint64 u64DelayMs = (i64Diff > 0) ? (uint64)i64Diff : 1u;

    if (BF__TIMER_ST_CLOSED == g_stProcMgr.u8TimerState)
    {
      if (DM_SUCCESS != dm_timer_init(dm_default_loop(), &g_stProcMgr.stTimer))
      {
        BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "PROC_TIMER_INIT_FAIL"}), NULL);
        return;
      }
      g_stProcMgr.u8TimerState = BF__TIMER_ST_OPEN;
      g_stProcMgr.bTimerArmed = DM_FALSE;
    }
    if ((BF__TIMER_ST_OPEN == g_stProcMgr.u8TimerState) &&
        ((DM_FALSE == g_stProcMgr.bTimerArmed) ||
         (0 == dm_is_active((const dm_handle_st *)&g_stProcMgr.stTimer)) ||
         (u64NextDeadline != g_stProcMgr.u64TimerDeadlineMs)))
    {
      (void)dm_timer_stop(&g_stProcMgr.stTimer);
      (void)dm_timer_start(&g_stProcMgr.stTimer, bf__proc_on_timer, u64DelayMs, 0u);
      g_stProcMgr.u64TimerDeadlineMs = u64NextDeadline;
      g_stProcMgr.bTimerArmed = DM_TRUE;
    }
    return;
  }

  g_stProcMgr.bTimerArmed = DM_FALSE;
  g_stProcMgr.u64TimerDeadlineMs = 0u;
  if (BF__TIMER_ST_OPEN == g_stProcMgr.u8TimerState)
  {
    (void)dm_timer_stop(&g_stProcMgr.stTimer);
    if (0 == dm_is_closing((const dm_handle_st *)&g_stProcMgr.stTimer))
    {
      g_stProcMgr.u8TimerState = BF__TIMER_ST_CLOSING;
      dm_close((dm_handle_st *)&g_stProcMgr.stTimer, bf__proc_on_timer_close);
    }
  }
  return;
}

static void bf__proc_free_slot_meta(dm_io bf__proc_slot_st *pstS)
{
  if (NULL != pstS->pcProgram)
  {
    dm_free_tag(pstS->pcProgram);
    pstS->pcProgram = NULL;
  }
  if (NULL != pstS->pcCwd)
  {
    dm_free_tag(pstS->pcCwd);
    pstS->pcCwd = NULL;
  }
  bf__free_strv_tag(pstS->ppcArgs, DM_FALSE);
  pstS->ppcArgs = NULL;
  bf__free_strv_tag(pstS->ppcEnvAdd, DM_TRUE);
  pstS->ppcEnvAdd = NULL;
  return;
}

static void bf__proc_finalize_slot(dm_io bf__proc_slot_st *pstS, dm_in int iExitCode,
                                   dm_in int iSig)
{
  dm_proc_exit_cb pfExit = pstS->pfExit;
  void *pvUser = pstS->pvUser;
  uint16 u16Gen = pstS->u16Gen;
  bf_proc_info_st stFinalInfo;
  bool_t bNotify = (NULL != g_stProcMgr.pfOnChange) ? DM_TRUE : DM_FALSE;

  if (NULL != pstS->pstProc)
  {
    dm_proc_free(pstS->pstProc);
    pstS->pstProc = NULL;
  }
  if (NULL != pstS->pstPty)
  {
    (void)dm_pty_close(pstS->pstPty);
    pstS->pstPty = NULL;
  }

  pstS->u8State = BF_PROC_ST_FREE;
  bf__proc_fill_info(pstS, &stFinalInfo);
  bf__proc_free_slot_meta(pstS);
  memset(pstS, 0, sizeof(*pstS));
  pstS->u16Gen = u16Gen;

  bf__proc_pids_persist();
  bf__proc_timer_sync();

  if (DM_TRUE == bNotify)
  {
    g_stProcMgr.pfOnChange(&stFinalInfo, g_stProcMgr.pvUser);
  }
  if (NULL != pfExit)
  {
    pfExit(iExitCode, iSig, pvUser);
  }
  return;
}

static bf__proc_slot_st *bf__proc_lookup(dm_in bf_proc_h hProc, dm_out int *piErr)
{
  uint32 u32Slot = BF_PROC_H_SLOT(hProc);
  uint32 u32Gen = BF_PROC_H_GEN(hProc);
  bf__proc_slot_st *pstS = NULL;

  if ((BF_PROC_H_INVALID == hProc) || (u32Slot >= BF_PROC_MAX) || (0u == u32Gen))
  {
    if (NULL != piErr)
    {
      *piErr = BF_PROC_E_GONE;
    }
    return NULL;
  }
  pstS = &g_stProcMgr.astSlots[u32Slot];
  if ((BF_PROC_ST_FREE == pstS->u8State) || ((uint32)pstS->u16Gen != u32Gen))
  {
    if (NULL != piErr)
    {
      *piErr = BF_PROC_E_GONE;
    }
    return NULL;
  }
  return pstS;
}

static void bf__proc_on_dm_out(dm_in const uint8 *pu8Data, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf__proc_slot_st *pstS = (bf__proc_slot_st *)pvUser;

  if ((NULL == pstS) || (BF_PROC_ST_FREE == pstS->u8State))
  {
    return;
  }
  pstS->u64LastOutMonoMs = (uint64)bf_now_mono_ms();
  if (NULL != pstS->pfOut)
  {
    pstS->pfOut(pu8Data, u32Len, pstS->pvUser);
  }
  return;
}

static void bf__proc_schedule_backoff(dm_io bf__proc_slot_st *pstS, dm_in uint64 u64Now)
{
  uint32 u32Base =
      (pstS->u32RestartBaseMs > 0u) ? pstS->u32RestartBaseMs : BF__PROC_DEFAULT_RESTART_BASE_MS;
  uint32 u32Shift = (pstS->u32Restarts < 16u) ? pstS->u32Restarts : 16u;
  uint64 u64Delay = (uint64)u32Base << u32Shift;

  if (u64Delay > BF__PROC_RESTART_CAP_MS)
  {
    u64Delay = BF__PROC_RESTART_CAP_MS;
  }

  if (NULL != pstS->pstProc)
  {
    dm_proc_free(pstS->pstProc);
    pstS->pstProc = NULL;
  }
  if (NULL != pstS->pstPty)
  {
    (void)dm_pty_close(pstS->pstPty);
    pstS->pstPty = NULL;
  }
  pstS->iPid = 0;
  pstS->u64StartMs = 0u;
  pstS->bRootExited = DM_FALSE;
  pstS->u32DeadTicks = 0u;
  pstS->u32Restarts++;
  pstS->u8State = BF_PROC_ST_BACKOFF;
  pstS->u64RestartAtMonoMs = u64Now + u64Delay;

  bf__proc_pids_persist();
  bf__proc_emit_change(pstS);
  bf__proc_timer_sync();
  return;
}

static bool_t bf__proc_pgid_has_alive(dm_in int iPid)
{
  int iGrpRc = 0;

  if (iPid <= 0)
  {
    return DM_FALSE;
  }
  iGrpRc = dm_kill(-iPid, 0);
  return ((0 == iGrpRc) || (DM_EPERM == iGrpRc)) ? DM_TRUE : DM_FALSE;
}

static void bf__proc_try_backoff_or_finalize(dm_io bf__proc_slot_st *pstS, dm_in uint64 u64Now,
                                             dm_in int iExitCode, dm_in int iSig,
                                             dm_in uint8 u8DefaultWhy)
{
  if ((BF_PROC_ST_RUN == pstS->u8State) && (BF_PROC_RESIDENT == pstS->u8Kind) &&
      (DM_TRUE == pstS->bAutoRestart) && ((0 != iExitCode) || (0 != iSig)))
  {
    uint32 u32MaxR =
        (pstS->u32MaxRestarts > 0u) ? pstS->u32MaxRestarts : BF__PROC_DEFAULT_MAX_RESTARTS;
    if (pstS->u32Restarts < u32MaxR)
    {
      bf__proc_schedule_backoff(pstS, u64Now);
      return;
    }
  }

  if (BF_PROC_ST_RUN == pstS->u8State)
  {
    pstS->u8EndWhy = u8DefaultWhy;
  }
  bf__proc_finalize_slot(pstS, iExitCode, iSig);
  return;
}

static void bf__proc_on_dm_exit(dm_in int iExitCode, dm_in int iSig, dm_io void *pvUser)
{
  bf__proc_slot_st *pstS = (bf__proc_slot_st *)pvUser;
  uint64 u64Now = (uint64)bf_now_mono_ms();

  if ((NULL == pstS) || (BF_PROC_ST_FREE == pstS->u8State))
  {
    return;
  }

  /* 开启 500ms×2 根 PID 看门狗且仍有孙进程占用进程组/管道：交由看门狗连续 2 周期确认后强杀 */
  if ((BF_PROC_ST_RUN == pstS->u8State) && (DM_TRUE == pstS->bExitWatchdog) &&
      (DM_FALSE == pstS->bPty) && (DM_TRUE == bf__proc_pgid_has_alive(pstS->iPid)))
  {
    pstS->bRootExited = DM_TRUE;
    pstS->iPendingExitCode = iExitCode;
    pstS->iPendingExitSig = iSig;
    pstS->u32DeadTicks = 0u;
    pstS->u64NextWatchMonoMs = u64Now + (uint64)pstS->u32WatchMs;
    bf__proc_timer_sync();
    return;
  }

  bf__proc_try_backoff_or_finalize(pstS, u64Now, iExitCode, iSig, BF_PROC_WHY_SELF);
  return;
}

static void bf__proc_tick_slot(dm_io bf__proc_slot_st *pstS, dm_in uint64 u64Now)
{
  if (BF_PROC_ST_BACKOFF == pstS->u8State)
  {
    if ((int64)(u64Now - pstS->u64RestartAtMonoMs) >= 0)
    {
      int iRc = bf__proc_launch_slot(pstS);
      if (DM_OK != iRc)
      {
        uint32 u32MaxR =
            (pstS->u32MaxRestarts > 0u) ? pstS->u32MaxRestarts : BF__PROC_DEFAULT_MAX_RESTARTS;
        if (pstS->u32Restarts < u32MaxR)
        {
          bf__proc_schedule_backoff(pstS, u64Now);
        }
        else
        {
          pstS->u8EndWhy = BF_PROC_WHY_SELF;
          bf__proc_finalize_slot(pstS, -1, 0);
        }
      }
      else
      {
        bf__proc_pids_persist();
        bf__proc_emit_change(pstS);
      }
    }
    return;
  }

  if (BF_PROC_ST_RUN != pstS->u8State)
  {
    return;
  }

  /* 1. 静默看门狗检查 */
  if ((pstS->u32SilenceMs > 0u) &&
      ((u64Now - pstS->u64LastOutMonoMs) >= (uint64)pstS->u32SilenceMs))
  {
    pstS->u8EndWhy = BF_PROC_WHY_SILENCE;
    pstS->u8State = BF_PROC_ST_STOPPING;
    bf__proc_emit_change(pstS);
    if (DM_TRUE == pstS->bPty)
    {
      bf__proc_finalize_slot(pstS, 128 + 9, 9);
    }
    else if (NULL != pstS->pstProc)
    {
      (void)dm_proc_stop(pstS->pstProc, 0u);
    }
    return;
  }

  /* 2. 500ms×2 根 PID 看门狗（BF-201 防孙进程占管道假活） */
  if ((DM_TRUE == pstS->bExitWatchdog) && ((int64)(u64Now - pstS->u64NextWatchMonoMs) >= 0))
  {
    pstS->u64NextWatchMonoMs = u64Now + (uint64)pstS->u32WatchMs;
    if ((DM_TRUE == pstS->bRootExited) || (DM_FALSE == dm_proc_is_alive(pstS->iPid)))
    {
      if ((DM_TRUE == pstS->bRootExited) && (DM_FALSE == bf__proc_pgid_has_alive(pstS->iPid)))
      {
        bf__proc_try_backoff_or_finalize(pstS, u64Now, pstS->iPendingExitCode,
                                         pstS->iPendingExitSig, BF_PROC_WHY_SELF);
        return;
      }
      pstS->u32DeadTicks++;
      if (pstS->u32DeadTicks >= BF__PROC_WATCH_DEAD_TICKS)
      {
        BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PROC_WATCHDOG_ZOMBIE_KILL"}), "pid=%d label=%s",
                    pstS->iPid, pstS->acLabel);
        pstS->u8EndWhy = BF_PROC_WHY_ZOMBIE_PIPE;
        (void)dm_proc_kill_tree(pstS->iPid);
        bf__proc_finalize_slot(pstS, pstS->iPendingExitCode, pstS->iPendingExitSig);
        return;
      }
    }
    else
    {
      pstS->u32DeadTicks = 0u;
    }
  }

  /* 3. 常驻进程空闲回收 */
  if ((BF_PROC_RESIDENT == pstS->u8Kind) && (0u == pstS->u32Holds) && (pstS->u32IdleSec > 0u) &&
      ((u64Now - pstS->u64IdleSinceMonoMs) >= ((uint64)pstS->u32IdleSec * 1000ull)))
  {
    pstS->u8EndWhy = BF_PROC_WHY_IDLE;
    pstS->u8State = BF_PROC_ST_STOPPING;
    bf__proc_emit_change(pstS);
    if (DM_TRUE == pstS->bPty)
    {
      bf__proc_finalize_slot(pstS, 0, 0);
    }
    else if (NULL != pstS->pstProc)
    {
      (void)dm_proc_stop(pstS->pstProc, BF__PROC_GRACE_MS);
    }
    return;
  }

  /* 4. 一次性受管长命令最长时间回收 */
  if ((BF_PROC_ONESHOT == pstS->u8Kind) && (pstS->u32MaxSec > 0u) &&
      ((u64Now - pstS->u64SpawnMonoMs) >= ((uint64)pstS->u32MaxSec * 1000ull)))
  {
    pstS->u8EndWhy = BF_PROC_WHY_MAX;
    pstS->u8State = BF_PROC_ST_STOPPING;
    bf__proc_emit_change(pstS);
    if (DM_TRUE == pstS->bPty)
    {
      bf__proc_finalize_slot(pstS, 128 + 9, 9);
    }
    else if (NULL != pstS->pstProc)
    {
      (void)dm_proc_stop(pstS->pstProc, 0u);
    }
  }
  return;
}

static void bf__proc_on_timer(dm_in dm_timer_st *pstTimer)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint32 u32Idx = 0u;

  (void)pstTimer;
  g_stProcMgr.bTimerArmed = DM_FALSE;
  g_stProcMgr.u64TimerDeadlineMs = 0u;
  for (u32Idx = 0u; u32Idx < BF_PROC_MAX; u32Idx++)
  {
    if (BF_PROC_ST_FREE != g_stProcMgr.astSlots[u32Idx].u8State)
    {
      bf__proc_tick_slot(&g_stProcMgr.astSlots[u32Idx], u64Now);
    }
  }
  bf__proc_timer_sync();
  return;
}

static int bf__proc_launch_slot(dm_io bf__proc_slot_st *pstS)
{
  char **ppcEnv = NULL;
  uint64 u64Now = (uint64)bf_now_mono_ms();
  int iRc = DM_OK;

  iRc = proc_env_build((const char *const *)pstS->ppcEnvAdd, pstS->bPty, &ppcEnv);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if (DM_TRUE == pstS->bPty)
  {
    dm_pty_opt_st stPtyOpt;
    memset(&stPtyOpt, 0, sizeof(stPtyOpt));
    stPtyOpt.pcShell = pstS->pcProgram;
    stPtyOpt.ppcArgs = (const char *const *)pstS->ppcArgs;
    stPtyOpt.ppcEnv = (const char *const *)ppcEnv;
    stPtyOpt.pcCwd = pstS->pcCwd;
    stPtyOpt.u16Cols = pstS->u16Cols;
    stPtyOpt.u16Rows = pstS->u16Rows;
    iRc = dm_pty_open(&stPtyOpt, bf__proc_on_dm_out, bf__proc_on_dm_exit, pstS, &pstS->pstPty);
    proc_env_free(ppcEnv);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    pstS->iPid = dm_pty_pid(pstS->pstPty);
  }
  else
  {
    dm_proc_opt_st stProcOpt;
    memset(&stProcOpt, 0, sizeof(stProcOpt));
    stProcOpt.pcExe = pstS->pcProgram;
    stProcOpt.ppcArgs = (const char *const *)pstS->ppcArgs;
    stProcOpt.ppcEnv = (const char *const *)ppcEnv;
    stProcOpt.pcCwd = pstS->pcCwd;
    stProcOpt.u32SilenceMs = 0u; /* 静默超期由 M1 看门狗统一裁决以精确标注 BF_PROC_WHY_SILENCE */
    stProcOpt.bHideWindow = DM_TRUE;
    stProcOpt.bMergeStderr = DM_TRUE;
    iRc = dm_proc_spawn(&stProcOpt, bf__proc_on_dm_out, bf__proc_on_dm_exit, pstS, &pstS->pstProc);
    proc_env_free(ppcEnv);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    pstS->iPid = dm_proc_pid(pstS->pstProc);
  }

  pstS->u64StartMs = 0u;
  if (pstS->iPid > 0)
  {
    (void)dm_proc_start_ms(pstS->iPid, &pstS->u64StartMs);
  }
  pstS->u8State = BF_PROC_ST_RUN;
  pstS->u8EndWhy = BF_PROC_WHY_SELF;
  pstS->bRootExited = DM_FALSE;
  pstS->u32DeadTicks = 0u;
  pstS->u64SpawnMonoMs = u64Now;
  pstS->u64LastOutMonoMs = u64Now;
  pstS->u64NextWatchMonoMs = u64Now + (uint64)pstS->u32WatchMs;
  if (0u == pstS->u32Holds)
  {
    pstS->u64IdleSinceMonoMs = u64Now;
    pstS->u64IdleSinceMs = (uint64)bf_now_utc_ms();
  }
  return DM_OK;
}

/* ============================ 公开生命周期与孤儿清理 ============================ */

int bf_svc_proc_init(dm_in const bf_svc_proc_opt_st *pstOpt)
{
  if (DM_TRUE == g_stProcMgr.bInited)
  {
    bf_svc_proc_fini();
  }

  memset(g_stProcMgr.acDataDir, 0, sizeof(g_stProcMgr.acDataDir));
  g_stProcMgr.pfOnChange = NULL;
  g_stProcMgr.pvUser = NULL;

  if (NULL != pstOpt)
  {
    if ((NULL != pstOpt->pcDataDir) && ('\0' != pstOpt->pcDataDir[0]))
    {
      size_t uLen = strlen(pstOpt->pcDataDir);
      if (uLen >= sizeof(g_stProcMgr.acDataDir))
      {
        return DM_OVERFLOW;
      }
      memcpy(g_stProcMgr.acDataDir, pstOpt->pcDataDir, uLen + 1u);
      (void)dm_fs_mkdir_p(g_stProcMgr.acDataDir, 0700);
    }
    g_stProcMgr.pfOnChange = pstOpt->pfOnChange;
    g_stProcMgr.pvUser = pstOpt->pvUser;
  }

  bf__proc_persist_lock_ensure();
  g_stProcMgr.bInited = DM_TRUE;
  return DM_OK;
}

void bf_svc_proc_fini(void)
{
  uint32 u32Idx = 0u;

  if (DM_FALSE == g_stProcMgr.bInited)
  {
    return;
  }
  g_stProcMgr.bInited = DM_FALSE;

  for (u32Idx = 0u; u32Idx < BF_PROC_MAX; u32Idx++)
  {
    bf__proc_slot_st *pstS = &g_stProcMgr.astSlots[u32Idx];
    uint16 u16Gen = pstS->u16Gen;

    if (BF_PROC_ST_FREE == pstS->u8State)
    {
      continue;
    }
    pstS->u8EndWhy = BF_PROC_WHY_SHUTDOWN;
    if (NULL != pstS->pstProc)
    {
      dm_proc_free(pstS->pstProc);
      pstS->pstProc = NULL;
    }
    if (NULL != pstS->pstPty)
    {
      (void)dm_pty_close(pstS->pstPty);
      pstS->pstPty = NULL;
    }
    bf__proc_free_slot_meta(pstS);
    memset(pstS, 0, sizeof(*pstS));
    pstS->u16Gen = u16Gen;
  }

  /* BF-836 GAP-PROC-2/3: drain async proc_pids.json persist work & close timer before return */
  bf__proc_pids_persist_drain();
  {
    char acPath[BF__PROC_PATH_CAP];
    if (DM_OK == bf__proc_pids_path(acPath, sizeof(acPath)))
    {
      bf__proc_pids_persist_empty_sync(acPath);
    }
  }
  bf__proc_timer_sync();
  for (u32Idx = 0u; (u32Idx < 16u) && (BF__TIMER_ST_CLOSING == g_stProcMgr.u8TimerState); u32Idx++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  g_stProcMgr.pfOnChange = NULL;
  g_stProcMgr.pvUser = NULL;
  memset(g_stProcMgr.acDataDir, 0, sizeof(g_stProcMgr.acDataDir));
  return;
}

/* ============================ 公开进程托管 API ============================ */

int proc_spawn_managed(dm_in const bf_proc_spawn_opt_st *pstOpt, dm_out bf_proc_h *phOut)
{
  char acResolved[BF__PROC_PATH_CAP];
  bool_t bLoginShell = DM_FALSE;
  uint32 u32SlotIdx = BF_PROC_MAX;
  uint32 u32Idx = 0u;
  uint16 u16Gen = 0u;
  bf__proc_slot_st *pstS = NULL;
  int iRc = DM_OK;

  if ((NULL == pstOpt) || (NULL == phOut))
  {
    return DM_INVALID;
  }
  *phOut = BF_PROC_H_INVALID;

  if (DM_FALSE == g_stProcMgr.bInited)
  {
    g_stProcMgr.bInited = DM_TRUE;
  }

  iRc = bf__proc_check_cwd(pstOpt->pcCwd);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if ((DM_TRUE == pstOpt->bPty) && ((NULL == pstOpt->pcProgram) || ('\0' == pstOpt->pcProgram[0]) ||
                                    (0 == strcmp(pstOpt->pcProgram, "@shell"))))
  {
    bLoginShell = DM_TRUE;
    acResolved[0] = '\0';
  }
  else
  {
    iRc = bf__proc_resolve_program(pstOpt->pcProgram, acResolved, sizeof(acResolved));
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }

  for (u32Idx = 0u; u32Idx < BF_PROC_MAX; u32Idx++)
  {
    if (BF_PROC_ST_FREE == g_stProcMgr.astSlots[u32Idx].u8State)
    {
      u32SlotIdx = u32Idx;
      break;
    }
  }
  if (BF_PROC_MAX == u32SlotIdx)
  {
    return BF_PROC_E_FULL;
  }

  pstS = &g_stProcMgr.astSlots[u32SlotIdx];
  {
    uint16 u16NextGen = (uint16)(pstS->u16Gen + 1u);
    if (0u == u16NextGen)
    {
      u16NextGen = 1u;
    }
    memset(pstS, 0, sizeof(*pstS));
    pstS->u16Gen = u16NextGen;
    pstS->hProc = BF_PROC_H_MAKE(u16NextGen, u32SlotIdx);
  }

  pstS->u8Kind = (0u != pstOpt->u8Kind) ? pstOpt->u8Kind : (uint8)BF_PROC_OWNED;
  pstS->bPty = pstOpt->bPty;
  pstS->u16Cols = pstOpt->u16Cols;
  pstS->u16Rows = pstOpt->u16Rows;
  pstS->u32IdleSec =
      (BF_PROC_RESIDENT == pstS->u8Kind)
          ? ((pstOpt->u32IdleSec > 0u) ? pstOpt->u32IdleSec : BF__PROC_DEFAULT_IDLE_SEC)
          : 0u;
  pstS->u32MaxSec = (BF_PROC_ONESHOT == pstS->u8Kind)
                        ? ((pstOpt->u32MaxSec > 0u) ? pstOpt->u32MaxSec : BF__PROC_DEFAULT_MAX_SEC)
                        : 0u;
  pstS->u32SilenceMs = pstOpt->u32SilenceMs;
  pstS->u32WatchMs = (pstOpt->u32WatchMs > 0u) ? pstOpt->u32WatchMs : BF__PROC_DEFAULT_WATCH_MS;
  pstS->bExitWatchdog = pstOpt->bExitWatchdog;
  pstS->bAutoRestart = pstOpt->bAutoRestart;
  pstS->u32RestartBaseMs = pstOpt->u32RestartBaseMs;
  pstS->u32MaxRestarts = pstOpt->u32MaxRestarts;
  pstS->pfOut = pstOpt->pfOut;
  pstS->pfExit = pstOpt->pfExit;
  pstS->pvUser = pstOpt->pvUser;
  bf__copy_label(pstS->acLabel, pstOpt->pcLabel,
                 (DM_TRUE == bLoginShell) ? "shell" : pstOpt->pcProgram);

  if (DM_FALSE == bLoginShell)
  {
    pstS->pcProgram = bf__dup_str_tag(acResolved);
    if (NULL == pstS->pcProgram)
    {
      iRc = DM_ALLOC;
      goto fail;
    }
  }
  if ((NULL != pstOpt->pcCwd) && ('\0' != pstOpt->pcCwd[0]))
  {
    pstS->pcCwd = bf__dup_str_tag(pstOpt->pcCwd);
    if (NULL == pstS->pcCwd)
    {
      iRc = DM_ALLOC;
      goto fail;
    }
  }
  if (NULL != pstOpt->ppcArgs)
  {
    pstS->ppcArgs = bf__dup_strv_tag(pstOpt->ppcArgs);
    if (NULL == pstS->ppcArgs)
    {
      iRc = DM_ALLOC;
      goto fail;
    }
  }
  if (NULL != pstOpt->ppcEnvAdd)
  {
    pstS->ppcEnvAdd = bf__dup_strv_tag(pstOpt->ppcEnvAdd);
    if (NULL == pstS->ppcEnvAdd)
    {
      iRc = DM_ALLOC;
      goto fail;
    }
  }

  iRc = bf__proc_launch_slot(pstS);
  if (DM_OK != iRc)
  {
    goto fail;
  }

  *phOut = pstS->hProc;
  bf__proc_pids_persist();
  bf__proc_timer_sync();
  bf__proc_emit_change(pstS);
  return DM_OK;

fail:
  u16Gen = pstS->u16Gen;
  bf__proc_free_slot_meta(pstS);
  memset(pstS, 0, sizeof(*pstS));
  pstS->u16Gen = u16Gen;
  return iRc;
}

int proc_write(dm_in bf_proc_h hProc, dm_in const void *pvData, dm_in uint32 u32Len)
{
  int iErr = DM_OK;
  bf__proc_slot_st *pstS = bf__proc_lookup(hProc, &iErr);

  if (NULL == pstS)
  {
    return iErr;
  }
  if (BF_PROC_ST_STOPPING == pstS->u8State)
  {
    return BF_PROC_E_STOPPING;
  }
  if (BF_PROC_ST_RUN != pstS->u8State)
  {
    return BF_PROC_E_GONE;
  }
  if (DM_TRUE == pstS->bPty)
  {
    return dm_pty_write(pstS->pstPty, pvData, u32Len);
  }
  return dm_proc_write(pstS->pstProc, pvData, u32Len);
}

int proc_resize(dm_in bf_proc_h hProc, dm_in uint16 u16Cols, dm_in uint16 u16Rows)
{
  int iErr = DM_OK;
  bf__proc_slot_st *pstS = bf__proc_lookup(hProc, &iErr);

  if (NULL == pstS)
  {
    return iErr;
  }
  if (DM_FALSE == pstS->bPty)
  {
    return DM_UNSUPPORTED;
  }
  if (BF_PROC_ST_STOPPING == pstS->u8State)
  {
    return BF_PROC_E_STOPPING;
  }
  return dm_pty_resize(pstS->pstPty, u16Cols, u16Rows);
}

int proc_stop(dm_in bf_proc_h hProc)
{
  int iErr = DM_OK;
  bf__proc_slot_st *pstS = bf__proc_lookup(hProc, &iErr);

  if (NULL == pstS)
  {
    return iErr;
  }
  if (BF_PROC_ST_BACKOFF == pstS->u8State)
  {
    pstS->u8EndWhy = BF_PROC_WHY_STOP;
    bf__proc_finalize_slot(pstS, 0, 0);
    return DM_OK;
  }
  if (BF_PROC_ST_STOPPING == pstS->u8State)
  {
    return DM_OK;
  }
  pstS->u8EndWhy = BF_PROC_WHY_STOP;
  pstS->u8State = BF_PROC_ST_STOPPING;
  bf__proc_emit_change(pstS);
  bf__proc_timer_sync();

  if (DM_TRUE == pstS->bPty)
  {
    bf__proc_finalize_slot(pstS, 0, 0);
    return DM_OK;
  }
  return dm_proc_stop(pstS->pstProc, BF__PROC_GRACE_MS);
}

int proc_kill(dm_in bf_proc_h hProc)
{
  int iErr = DM_OK;
  bf__proc_slot_st *pstS = bf__proc_lookup(hProc, &iErr);

  if (NULL == pstS)
  {
    return iErr;
  }
  if (BF_PROC_ST_BACKOFF == pstS->u8State)
  {
    pstS->u8EndWhy = BF_PROC_WHY_KILL;
    bf__proc_finalize_slot(pstS, 128 + 9, 9);
    return DM_OK;
  }
  pstS->u8EndWhy = BF_PROC_WHY_KILL;
  pstS->u8State = BF_PROC_ST_STOPPING;
  bf__proc_emit_change(pstS);
  bf__proc_timer_sync();

  if (DM_TRUE == pstS->bPty)
  {
    bf__proc_finalize_slot(pstS, 128 + 9, 9);
    return DM_OK;
  }
  if (NULL != pstS->pstProc)
  {
    (void)dm_proc_stop(pstS->pstProc, 0u);
  }
  else if (pstS->iPid > 0)
  {
    (void)dm_proc_kill_tree(pstS->iPid);
  }
  return DM_OK;
}

int proc_hold(dm_in bf_proc_h hProc)
{
  int iErr = DM_OK;
  bf__proc_slot_st *pstS = bf__proc_lookup(hProc, &iErr);

  if (NULL == pstS)
  {
    return iErr;
  }
  if (BF_PROC_ST_STOPPING == pstS->u8State)
  {
    return BF_PROC_E_STOPPING;
  }
  pstS->u32Holds++;
  pstS->u64IdleSinceMs = 0u;
  pstS->u64IdleSinceMonoMs = 0u;
  bf__proc_timer_sync();
  return DM_OK;
}

int proc_release(dm_in bf_proc_h hProc)
{
  int iErr = DM_OK;
  bf__proc_slot_st *pstS = bf__proc_lookup(hProc, &iErr);

  if (NULL == pstS)
  {
    return iErr;
  }
  if (pstS->u32Holds > 0u)
  {
    pstS->u32Holds--;
  }
  if (0u == pstS->u32Holds)
  {
    pstS->u64IdleSinceMonoMs = (uint64)bf_now_mono_ms();
    pstS->u64IdleSinceMs = (uint64)bf_now_utc_ms();
  }
  bf__proc_timer_sync();
  return DM_OK;
}

int proc_list(dm_out bf_proc_info_st *pastOut, dm_in uint32 u32Cap, dm_out uint32 *pu32Count)
{
  uint32 u32Idx = 0u;
  uint32 u32Count = 0u;

  if (NULL == pu32Count)
  {
    return DM_INVALID;
  }
  if ((u32Cap > 0u) && (NULL == pastOut))
  {
    return DM_INVALID;
  }

  for (u32Idx = 0u; u32Idx < BF_PROC_MAX; u32Idx++)
  {
    const bf__proc_slot_st *pstS = &g_stProcMgr.astSlots[u32Idx];
    if (BF_PROC_ST_FREE == pstS->u8State)
    {
      continue;
    }
    if (u32Count < u32Cap)
    {
      bf__proc_fill_info(pstS, &pastOut[u32Count]);
    }
    u32Count++;
  }
  *pu32Count = (u32Count < u32Cap) ? u32Count : u32Cap;
  if (0u == u32Cap)
  {
    *pu32Count = u32Count;
  }
  return DM_OK;
}
