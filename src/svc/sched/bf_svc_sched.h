/**
 ******************************************************************************
 * @file    bf_svc_sched.h
 * @brief   M5 定时与后台调度服务公开契约（共享单定时器、PRIMARY_ONLY/LOCAL_ONLY 与冷却表）。
 ******************************************************************************
 */
#ifndef BF_SVC_SCHED_H
#define BF_SVC_SCHED_H

#include <dm/adapter.h>
#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_SCHED_JOB_MAX 256u
#define BF_SCHED_COOLDOWN_MAX 256u
#define BF_SCHED_KEY_CAP 96u

typedef enum bf_sched_scope
{
  BF_SCHED_SCOPE_ALL = 0,
  BF_SCHED_SCOPE_PRIMARY_ONLY = 1,
  BF_SCHED_SCOPE_LOCAL_ONLY = 2
} bf_sched_scope_et;

typedef struct bf_sched_fire_ctx
{
  uint32 u32JobID;
  uint64 u64ClusterEpoch;
  uint64 u64Tag;
  bool_t bIsPrimary;
  char acKey[BF_SCHED_KEY_CAP];
} bf_sched_fire_ctx_st;

typedef void (*bf_sched_cb_fn)(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser);

typedef struct bf_sched_job_req
{
  const char *pcKey;
  bf_sched_scope_et eScope;
  uint32 u32DelayMs;
  uint32 u32RepeatMs;
  uint32 u32CooldownMs;
  uint64 u64Tag;
  bool_t bUnrefAllowed;
  bf_sched_cb_fn pfCb;
  void *pvUser;
} bf_sched_job_req_st;

typedef void (*bf_sched_deadline_cb)(dm_io void *pvUser);

typedef struct bf_sched_deadline
{
  dm_timer_st stTimer;
  uint8 u8State;
  bool_t bArmed;
  bool_t bStopping;
  uint64 u64DeadlineMs;
  bf_sched_deadline_cb pfOnDue;
  void *pvUser;
} bf_sched_deadline_st;

int bf_svc_sched_init(dm_in bool_t bIsPrimary, dm_in uint64 u64ClusterEpoch);
void bf_svc_sched_fini(void);
int bf_svc_sched_ensure_local(void);
void bf_svc_sched_release_local(void);
void sched_set_primary(dm_in bool_t bIsPrimary, dm_in uint64 u64ClusterEpoch);
bool_t sched_is_primary(void);

void bf_sched_deadline_init(dm_io bf_sched_deadline_st *pstDl, dm_in bf_sched_deadline_cb pfOnDue,
                            dm_io void *pvUser);
void bf_sched_deadline_rearm(dm_io bf_sched_deadline_st *pstDl, dm_in bool_t bHasWork,
                             dm_in uint64 u64NextDeadlineMs);
void bf_sched_deadline_fini(dm_io bf_sched_deadline_st *pstDl);

int sched_schedule(dm_in const bf_sched_job_req_st *pstReq, dm_out uint32 *pu32JobID);
int sched_cancel(dm_in uint32 u32JobID);
int sched_cancel_key(dm_in const char *pcKey);
uint32 sched_cancel_primary_all(void);
bool_t sched_cooldown_active(dm_in const char *pcKey, dm_in int64 i64NowMs);
int sched_cooldown_mark(dm_in const char *pcKey, dm_in int64 i64NowMs, dm_in int64 i64DurationMs);
void sched_cooldown_clear(dm_in const char *pcKey);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_SCHED_H */
