/**
 ******************************************************************************
 * @file    bf_dfx_log.h
 * @brief   BF-477/BF-658 华为 VRP / 华三 Comware 风格单行结构化 DFX 运维日志与
 *          线程安全热路径限频器。
 *          格式：%%01<MOD>/<LVL>/<OP>(l): conv=<i64> bot=<i64> turn=<i64> slot=<u32> rc=<i32>
 *          ms=<i64> [suppressed=<u32>] [extra_kv...]
 *          严守 BF-ARCH-01：归属 L1 src/common，供全部 svc/biz/api 模块统一复用。
 ******************************************************************************
 */
#ifndef BF_DFX_LOG_H
#define BF_DFX_LOG_H

#include <dm/log.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_DFX_RL_DEFAULT_WIN_MS 60000u

typedef struct bf_dfx_ctx
{
  const char *pcOp;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  uint32 u32SlotID;
  int32 i32Rc;
  int64 i64Ms;
} bf_dfx_ctx_st;

/* 静态编译期限频桶（零堆分配，O(1) 判定，由内部 dm_mutex_t 保障线程安全） */
typedef struct bf_dfx_rl_bucket
{
  uint64 u64WindowStartMs;
  uint32 u32EmittedInWin;
  uint32 u32Suppressed;
} bf_dfx_rl_bucket_st;

/* 通用就地敏感凭据脱敏：覆盖 Auth/Bearer/Cookie/API
 * Key/Token/Password/x-botflow-token/sk-/ghp_/gho_/github_pat_/AIza/AKIA/PEM
 * 私钥块，返回命中脱敏次数 */
uint32 bf_dfx_redact_text_inplace(dm_io char *pcBuf);

/* 常规单行结构化 DFX 输出（DEBUG / INFO / WARN / ERROR） */
void bf_dfx_log_emit(dm_in dm_log_level_et eLevel, dm_in const char *pcMod,
                     dm_in const char *pcFile, dm_in int iLine, dm_in const bf_dfx_ctx_st *pstCtx,
                     dm_in const char *pcExtraFmt, ...) DM_PRINTF_FMT(6, 7);

/* 热路径线程安全限频输出：每 u32WindowMs（0=60s）最多放行 u32Burst 条，超限汇总至下一窗口
 * suppressed=<N> */
void bf_dfx_log_emit_rl(dm_in dm_log_level_et eLevel, dm_in const char *pcMod,
                        dm_in const char *pcFile, dm_in int iLine,
                        dm_io bf_dfx_rl_bucket_st *pstBucket, dm_in uint32 u32WindowMs,
                        dm_in uint32 u32Burst, dm_in const bf_dfx_ctx_st *pstCtx,
                        dm_in const char *pcExtraFmt, ...) DM_PRINTF_FMT(9, 10);

/* 零开销日志级别短路判定（复用 dm_log_get_level() 无锁原子读） */
#define BF_DFX_LEVEL_ENABLED(eLvl) ((eLvl) >= dm_log_get_level())

#define BF_LOG_DEBUG(...)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_DEBUG))                                                  \
    {                                                                                              \
      DM_LOG_DEBUG(__VA_ARGS__);                                                                   \
    }                                                                                              \
  } while (0)

#define BF_DFX_DEBUG(pstCtx, ...)                                                                  \
  do                                                                                               \
  {                                                                                                \
    if (BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_DEBUG))                                                  \
    {                                                                                              \
      bf_dfx_log_emit(DM_LOG_LEVEL_DEBUG, DM_LOG_MOD, __FILE__, __LINE__, (pstCtx), __VA_ARGS__);  \
    }                                                                                              \
  } while (0)

#define BF_DFX_INFO(pstCtx, ...)                                                                   \
  do                                                                                               \
  {                                                                                                \
    if (BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_INFO))                                                   \
    {                                                                                              \
      bf_dfx_log_emit(DM_LOG_LEVEL_INFO, DM_LOG_MOD, __FILE__, __LINE__, (pstCtx), __VA_ARGS__);   \
    }                                                                                              \
  } while (0)

#define BF_DFX_WARN(pstCtx, ...)                                                                   \
  do                                                                                               \
  {                                                                                                \
    if (BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_WARN))                                                   \
    {                                                                                              \
      bf_dfx_log_emit(DM_LOG_LEVEL_WARN, DM_LOG_MOD, __FILE__, __LINE__, (pstCtx), __VA_ARGS__);   \
    }                                                                                              \
  } while (0)

#define BF_DFX_ERROR(pstCtx, ...)                                                                  \
  do                                                                                               \
  {                                                                                                \
    if (BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_ERROR))                                                  \
    {                                                                                              \
      bf_dfx_log_emit(DM_LOG_LEVEL_ERROR, DM_LOG_MOD, __FILE__, __LINE__, (pstCtx), __VA_ARGS__);  \
    }                                                                                              \
  } while (0)

#define BF_DFX_INFO_RL(pstBkt, uWinMs, uBurst, pstCtx, ...)                                        \
  do                                                                                               \
  {                                                                                                \
    if (BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_INFO))                                                   \
    {                                                                                              \
      bf_dfx_log_emit_rl(DM_LOG_LEVEL_INFO, DM_LOG_MOD, __FILE__, __LINE__, (pstBkt), (uWinMs),    \
                         (uBurst), (pstCtx), __VA_ARGS__);                                         \
    }                                                                                              \
  } while (0)

#define BF_DFX_WARN_RL(pstBkt, uWinMs, uBurst, pstCtx, ...)                                        \
  do                                                                                               \
  {                                                                                                \
    if (BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_WARN))                                                   \
    {                                                                                              \
      bf_dfx_log_emit_rl(DM_LOG_LEVEL_WARN, DM_LOG_MOD, __FILE__, __LINE__, (pstBkt), (uWinMs),    \
                         (uBurst), (pstCtx), __VA_ARGS__);                                         \
    }                                                                                              \
  } while (0)

#define BF_DFX_ERROR_RL(pstBkt, uWinMs, uBurst, pstCtx, ...)                                       \
  do                                                                                               \
  {                                                                                                \
    if (BF_DFX_LEVEL_ENABLED(DM_LOG_LEVEL_ERROR))                                                  \
    {                                                                                              \
      bf_dfx_log_emit_rl(DM_LOG_LEVEL_ERROR, DM_LOG_MOD, __FILE__, __LINE__, (pstBkt), (uWinMs),   \
                         (uBurst), (pstCtx), __VA_ARGS__);                                         \
    }                                                                                              \
  } while (0)

#ifdef __cplusplus
}
#endif

#endif /* BF_DFX_LOG_H */
