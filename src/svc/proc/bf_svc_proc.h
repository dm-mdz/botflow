/**
 ******************************************************************************
 * @file    bf_svc_proc.h
 * @brief   M1 进程管理公共服务公开契约（32位代次句柄、托管子进程/PTY、脱敏环境与孤儿清理）。
 ******************************************************************************
 */
#ifndef BF_SVC_PROC_H
#define BF_SVC_PROC_H

#include <dm/errno.h>
#include <dm/proc_ext.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef uint32 bf_proc_h;
#define BF_PROC_H_INVALID 0u
#define BF_PROC_MAX 256u
#define BF_PROC_H_MAKE(gen, slot) ((((uint32)(gen) & 0xFFFFu) << 16u) | ((uint32)(slot) & 0xFFFFu))
#define BF_PROC_H_SLOT(h) ((uint32)((h) & 0xFFFFu))
#define BF_PROC_H_GEN(h) ((uint32)(((h) >> 16u) & 0xFFFFu))

typedef enum bf_proc_kind
{
  BF_PROC_RESIDENT = 1,
  BF_PROC_OWNED = 2,
  BF_PROC_ONESHOT = 3
} bf_proc_kind_et;

typedef enum bf_proc_state
{
  BF_PROC_ST_FREE = 0,
  BF_PROC_ST_RUN = 1,
  BF_PROC_ST_STOPPING = 2,
  BF_PROC_ST_BACKOFF = 3
} bf_proc_state_et;

typedef enum bf_proc_why
{
  BF_PROC_WHY_SELF = 0,
  BF_PROC_WHY_IDLE = 1,
  BF_PROC_WHY_MAX = 2,
  BF_PROC_WHY_STOP = 3,
  BF_PROC_WHY_KILL = 4,
  BF_PROC_WHY_SHUTDOWN = 5,
  BF_PROC_WHY_SILENCE = 6,
  BF_PROC_WHY_ZOMBIE_PIPE = 7
} bf_proc_why_et;

typedef struct bf_proc_spawn_opt
{
  const char *pcLabel;
  const char *pcProgram;
  const char *const *ppcArgs;
  const char *const *ppcEnvAdd;
  const char *pcCwd;
  uint8 u8Kind;
  bool_t bPty;
  uint16 u16Cols;
  uint16 u16Rows;
  uint32 u32IdleSec;
  uint32 u32MaxSec;
  uint32 u32SilenceMs;
  uint32 u32WatchMs;
  bool_t bExitWatchdog;
  bool_t bAutoRestart;
  uint32 u32RestartBaseMs;
  uint32 u32MaxRestarts;
  dm_proc_out_cb pfOut;
  dm_proc_exit_cb pfExit;
  void *pvUser;
} bf_proc_spawn_opt_st;

typedef struct bf_proc_info
{
  bf_proc_h hProc;
  int iPid;
  uint8 u8Kind;
  uint8 u8State;
  uint8 u8EndWhy;
  char acLabel[48];
  uint32 u32Holds;
  uint32 u32Restarts;
  uint64 u64StartMs;
  uint64 u64IdleSinceMs;
} bf_proc_info_st;

typedef void (*bf_svc_proc_change_cb)(dm_in const bf_proc_info_st *pstInfo, dm_io void *pvUser);

typedef struct bf_svc_proc_opt
{
  const char *pcDataDir;
  bf_svc_proc_change_cb pfOnChange;
  void *pvUser;
} bf_svc_proc_opt_st;

int bf_svc_proc_init(dm_in const bf_svc_proc_opt_st *pstOpt);
void bf_svc_proc_fini(void);
int bf_svc_proc_reap_orphans(dm_out uint32 *pu32Cleaned, dm_out uint32 *pu32Skipped);

int proc_spawn_managed(dm_in const bf_proc_spawn_opt_st *pstOpt, dm_out bf_proc_h *phOut);
int proc_run_isolated(dm_in const dm_proc_opt_st *pstOpt, dm_out char *pcOut, dm_in size_t uCap,
                      dm_out size_t *puOutLen, dm_out dm_proc_res_st *pstRes);
int proc_write(dm_in bf_proc_h hProc, dm_in const void *pvData, dm_in uint32 u32Len);
int proc_resize(dm_in bf_proc_h hProc, dm_in uint16 u16Cols, dm_in uint16 u16Rows);
int proc_stop(dm_in bf_proc_h hProc);
int proc_kill(dm_in bf_proc_h hProc);
int proc_hold(dm_in bf_proc_h hProc);
int proc_release(dm_in bf_proc_h hProc);
int proc_list(dm_out bf_proc_info_st *pastOut, dm_in uint32 u32Cap, dm_out uint32 *pu32Count);
int proc_env_build(dm_in const char *const *ppcAdd, dm_in bool_t bPty, dm_out char ***pppcEnv);
void proc_env_free(dm_io char **ppcEnv);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_PROC_H */
