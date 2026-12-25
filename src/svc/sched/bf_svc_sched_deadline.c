/**
 ******************************************************************************
 * @file    bf_svc_sched_deadline.c
 * @brief   L2 共享三态（CLOSED/OPEN/CLOSING）单次超时收敛定时器助手（BF-679）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sched.dl"

#include "bf_svc_sched.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <string.h>

#define BF__DL_ST_CLOSED 0u
#define BF__DL_ST_OPEN 1u
#define BF__DL_ST_CLOSING 2u

static void bf__dl_on_timer(dm_in dm_timer_st *pstTimer);

static void bf__dl_start_open(dm_io bf_sched_deadline_st *pstDl)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint64 u64Delay = 1ull;

  if ((int64)(pstDl->u64DeadlineMs - u64Now) > 0)
  {
    u64Delay = pstDl->u64DeadlineMs - u64Now;
  }
  (void)dm_timer_start(&pstDl->stTimer, bf__dl_on_timer, u64Delay, 0u);
}

static void bf__dl_on_close(dm_in dm_handle_st *pstHandle)
{
  bf_sched_deadline_st *pstDl = (bf_sched_deadline_st *)pstHandle->data;

  if (NULL == pstDl)
  {
    return;
  }
  pstDl->u8State = BF__DL_ST_CLOSED;
  if ((DM_FALSE == pstDl->bStopping) && (DM_TRUE == pstDl->bArmed))
  {
    if (DM_SUCCESS != dm_timer_init(dm_default_loop(), &pstDl->stTimer))
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "SCHED_DL_INIT_FAIL"}), NULL);
      pstDl->bArmed = DM_FALSE;
      return;
    }
    pstDl->stTimer.data = pstDl;
    pstDl->u8State = BF__DL_ST_OPEN;
    bf__dl_start_open(pstDl);
  }
}

static void bf__dl_on_timer(dm_in dm_timer_st *pstTimer)
{
  bf_sched_deadline_st *pstDl = (bf_sched_deadline_st *)pstTimer->data;

  if ((NULL == pstDl) || (DM_TRUE == pstDl->bStopping))
  {
    return;
  }
  pstDl->bArmed = DM_FALSE;
  pstDl->u64DeadlineMs = 0u;
  if (NULL != pstDl->pfOnDue)
  {
    pstDl->pfOnDue(pstDl->pvUser);
  }
}

void bf_sched_deadline_init(dm_io bf_sched_deadline_st *pstDl, dm_in bf_sched_deadline_cb pfOnDue,
                            dm_io void *pvUser)
{
  if (NULL == pstDl)
  {
    return;
  }
  if (BF__DL_ST_OPEN == pstDl->u8State)
  {
    (void)dm_timer_stop(&pstDl->stTimer);
    if (0 == dm_is_closing((const dm_handle_st *)&pstDl->stTimer))
    {
      pstDl->u8State = BF__DL_ST_CLOSING;
      dm_close((dm_handle_st *)&pstDl->stTimer, bf__dl_on_close);
    }
  }
  if (BF__DL_ST_CLOSED == pstDl->u8State)
  {
    memset(&pstDl->stTimer, 0, sizeof(pstDl->stTimer));
  }
  pstDl->bArmed = DM_FALSE;
  pstDl->bStopping = DM_FALSE;
  pstDl->u64DeadlineMs = 0u;
  pstDl->pfOnDue = pfOnDue;
  pstDl->pvUser = pvUser;
}

void bf_sched_deadline_rearm(dm_io bf_sched_deadline_st *pstDl, dm_in bool_t bHasWork,
                             dm_in uint64 u64NextDeadlineMs)
{
  if ((NULL == pstDl) || (DM_TRUE == pstDl->bStopping))
  {
    return;
  }
  if (DM_FALSE == bHasWork)
  {
    pstDl->bArmed = DM_FALSE;
    pstDl->u64DeadlineMs = 0u;
    if (BF__DL_ST_OPEN == pstDl->u8State)
    {
      (void)dm_timer_stop(&pstDl->stTimer);
      if (0 == dm_is_closing((const dm_handle_st *)&pstDl->stTimer))
      {
        pstDl->u8State = BF__DL_ST_CLOSING;
        dm_close((dm_handle_st *)&pstDl->stTimer, bf__dl_on_close);
      }
    }
    return;
  }

  pstDl->u64DeadlineMs = u64NextDeadlineMs;
  pstDl->bArmed = DM_TRUE;
  if (BF__DL_ST_CLOSED == pstDl->u8State)
  {
    if (DM_SUCCESS != dm_timer_init(dm_default_loop(), &pstDl->stTimer))
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "SCHED_DL_INIT_FAIL"}), NULL);
      pstDl->bArmed = DM_FALSE;
      return;
    }
    pstDl->stTimer.data = pstDl;
    pstDl->u8State = BF__DL_ST_OPEN;
  }
  if (BF__DL_ST_OPEN == pstDl->u8State)
  {
    bf__dl_start_open(pstDl);
  }
}

void bf_sched_deadline_fini(dm_io bf_sched_deadline_st *pstDl)
{
  if (NULL == pstDl)
  {
    return;
  }
  pstDl->bStopping = DM_TRUE;
  pstDl->bArmed = DM_FALSE;
  pstDl->u64DeadlineMs = 0u;
  if (BF__DL_ST_OPEN == pstDl->u8State)
  {
    (void)dm_timer_stop(&pstDl->stTimer);
    if (0 == dm_is_closing((const dm_handle_st *)&pstDl->stTimer))
    {
      pstDl->u8State = BF__DL_ST_CLOSING;
      dm_close((dm_handle_st *)&pstDl->stTimer, bf__dl_on_close);
    }
  }
}
