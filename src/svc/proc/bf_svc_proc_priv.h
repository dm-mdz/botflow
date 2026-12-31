/**
 ******************************************************************************
 * @file    bf_svc_proc_priv.h
 * @brief   M1 进程管理内部共享结构与跨 TU 辅助声明（仅限 src/svc/proc/ 内部包含）。
 ******************************************************************************
 */
#ifndef BF_SVC_PROC_PRIV_H
#define BF_SVC_PROC_PRIV_H

#include "bf_svc_proc.h"

#include <dm.h>
#include <dm/pty.h>

#include <stdatomic.h>

#define BF_PROC_E_GONE (-201001)
#define BF_PROC_E_STOPPING (-201002)
#define BF_PROC_E_BIN_MISSING (-201003)
#define BF_PROC_E_NOT_MINE (-201004)
#define BF_PROC_E_FULL (-201005)
#define BF_PROC_E_BAD_CWD (-201006)

#define BF__PROC_PATH_CAP 1024u
#define BF__PROC_PIDS_JSON_CAP 65536u
#define BF__PROC_PIDS_FILE_MODE 0600

typedef struct bf__proc_slot
{
  uint16 u16Gen;
  bf_proc_h hProc;
  uint8 u8State;
  uint8 u8Kind;
  uint8 u8EndWhy;
  bool_t bPty;
  bool_t bExitWatchdog;
  bool_t bAutoRestart;
  bool_t bRootExited;
  int iPid;
  int iPendingExitCode;
  int iPendingExitSig;
  uint16 u16Cols;
  uint16 u16Rows;
  uint32 u32Holds;
  uint32 u32Restarts;
  uint32 u32DeadTicks;
  uint32 u32IdleSec;
  uint32 u32MaxSec;
  uint32 u32SilenceMs;
  uint32 u32WatchMs;
  uint32 u32RestartBaseMs;
  uint32 u32MaxRestarts;
  uint64 u64StartMs;
  uint64 u64IdleSinceMs;
  uint64 u64IdleSinceMonoMs;
  uint64 u64SpawnMonoMs;
  uint64 u64LastOutMonoMs;
  uint64 u64NextWatchMonoMs;
  uint64 u64RestartAtMonoMs;
  char acLabel[48];
  dm_proc_st *pstProc;
  dm_pty_st *pstPty;
  dm_proc_out_cb pfOut;
  dm_proc_exit_cb pfExit;
  void *pvUser;
  char *pcProgram;
  char *pcCwd;
  char **ppcArgs;
  char **ppcEnvAdd;
} bf__proc_slot_st;

typedef struct bf__proc_persist_req
{
  dm_work_st stWork;
  uint64 u64Seq;
  char acPath[BF__PROC_PATH_CAP];
  char *pcJson;
  size_t uJsonLen;
} bf__proc_persist_req_st;

typedef struct bf__proc_mgr
{
  bool_t bInited;
  bool_t bPersistLockInited;
  dm_mutex_t stPersistLock;
  _Atomic uint64 u64PersistSeq;
  uint64 u64PersistedSeq;
  uint32 u32PersistInFlight;
  char acDataDir[BF__PROC_PATH_CAP];
  bf_svc_proc_change_cb pfOnChange;
  void *pvUser;
  dm_timer_st stTimer;
  uint8 u8TimerState;
  bool_t bTimerArmed;
  uint64 u64TimerDeadlineMs;
  bf__proc_slot_st astSlots[BF_PROC_MAX];
} bf__proc_mgr_st;

extern bf__proc_mgr_st g_stProcMgr;

/* 同模块内部桥接（定义于 bf_svc_proc_env.c） */
int bf__proc_check_cwd(dm_in const char *pcCwd);
int bf__proc_resolve_program(dm_in const char *pcProgram, dm_out char *pcResolved,
                             dm_in size_t uCap);
char *bf__dup_str_tag(dm_in const char *pcSrc);
char **bf__dup_strv_tag(dm_in const char *const *ppcSrc);
void bf__free_strv_tag(dm_io char **ppcVec, dm_in bool_t bZero);
void bf__copy_label(dm_out char acDst[48], dm_in const char *pcLabel, dm_in const char *pcProgram);

/* proc_pids.json 原子持久化与孤儿核对（定义于 bf_svc_proc_persist.c） */
int bf__proc_pids_path(dm_out char *pcOut, dm_in size_t uCap);
void bf__proc_persist_lock_ensure(void);
void bf__proc_pids_persist(void);
void bf__proc_pids_persist_drain(void);
void bf__proc_pids_persist_empty_sync(dm_in const char *pcPath);

#endif /* BF_SVC_PROC_PRIV_H */
