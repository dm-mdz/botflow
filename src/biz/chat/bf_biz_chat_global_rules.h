/**
 ******************************************************************************
 * @file    bf_biz_chat_global_rules.h
 * @brief   BF-650 全局统一 AGENTS.md（L3 单事实源持久化、CAS 修订、敏感词扫描、
 *          跨机 LWW 提交安全缓存与 O(1) 挂载遥测接口）。
 ******************************************************************************
 */
#ifndef BF_BIZ_CHAT_GLOBAL_RULES_H
#define BF_BIZ_CHAT_GLOBAL_RULES_H

#include <dm/db.h>
#include <dm/errno.h>
#include <dm/type.h>

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_GLOBAL_RULES_MAX_BYTES 65536u
#define BF_GLOBAL_RULES_MOUNT_MAX 4u
#define BF_GLOBAL_RULES_UPDATED_BY_CAP 64u

#ifndef BF_CHAT_E_RULES_CONFLICT
#define BF_CHAT_E_RULES_CONFLICT (-207021)
#endif

typedef struct bf_chat_global_rules
{
  char *pcContent;
  size_t uLen;
  int64 i64Rev;
  int64 i64UpdatedMs;
  char acUpdatedBy[BF_GLOBAL_RULES_UPDATED_BY_CAP];
} bf_chat_global_rules_st;

typedef struct bf_chat_rules_mount_stat
{
  char acVendor[16];
  char acStatus[32];
  int64 i64Rev;
  int32 i32ErrCode;
} bf_chat_rules_mount_stat_st;

typedef void (*bf_chat_global_rules_cb)(dm_in int iRc,
                                        dm_in const bf_chat_global_rules_st *pstRules,
                                        dm_io void *pvUser);

typedef void (*bf_chat_rules_on_changed_fn)(dm_in const char *pcContent, dm_in size_t uLen,
                                            dm_in int64 i64Rev, dm_io void *pvUser);

typedef uint32 (*bf_chat_rules_mount_status_fn)(dm_out bf_chat_rules_mount_stat_st *pastOut,
                                                dm_in uint32 u32Cap, dm_io void *pvUser);

/* 1. 幂等 Migration #12（PRAGMA table_info 检查后逐列添加，仅 init 阶段调用） */
int bf_chat_global_rules_migrate_v12_init(dm_in dm_db_st *pstDb);

/* 2. 退出清理：释放缓存快照与钩子并销毁叶子互斥锁 */
void bf_chat_global_rules_fini(void);

/* 3. 正文校验与纯 C11 敏感凭据扫描（保存与跨机同步收包双端复用） */
int bf_chat_global_rules_validate_and_scan(dm_in const char *pcContent, dm_in size_t uLen,
                                           dm_out char *pcTagOut, dm_in size_t uTagCap);

/* 4. 跨机 sync apply_db 提交前暂存快照（由 pfAfterCommit 晋升，防回滚污染缓存） */
void bf_chat_global_rules_stage_sync_snapshot(dm_in const char *pcContent, dm_in size_t uLen,
                                              dm_in int64 i64Rev, dm_in int64 i64UpdatedMs,
                                              dm_in const char *pcUpdatedBy);

/* 5. pfAfterCommit 阶段晋升已提交同步快照为活跃缓存（0 主线程 DB I/O） */
void bf_chat_global_rules_commit_staged_sync(void);

/* 6. 在主线程触发已登记的变更挂载回调（带重入快照拷贝） */
void bf_chat_global_rules_notify_changed(void);

/* 7. DM_LANE_DB 异步读取全局 AGENTS.md */
int bf_chat_global_rules_get_async(dm_in bf_chat_global_rules_cb pfDone, dm_io void *pvUser);

/* 8. DM_LANE_DB 异步写入全局 AGENTS.md（含 expected_rev CAS、同步通知与本地挂载） */
int bf_chat_global_rules_set_async(dm_in const char *pcContent, dm_in size_t uLen,
                                   dm_in int64 i64ExpectedRev, dm_in const char *pcUpdatedBy,
                                   dm_in bf_chat_global_rules_cb pfDone, dm_io void *pvUser);

/* 9. 释放 bf_chat_global_rules_st 内部堆内存 */
void bf_chat_global_rules_free(dm_io bf_chat_global_rules_st *pstRules);

/* 10. O(1) 读取缓存的全厂商挂载状态（0 主线程磁盘 I/O） */
uint32 bf_chat_global_rules_get_mount_status(dm_out bf_chat_rules_mount_stat_st *pastOut,
                                             dm_in uint32 u32Cap);

/* 11. 注册 L4 挂载回调与遥测回调（bf_api_acp_init 挂载，bf_api_acp_fini 传 NULL 解绑） */
void bf_chat_global_rules_set_hooks(dm_in bf_chat_rules_on_changed_fn pfOnChanged,
                                    dm_in bf_chat_rules_mount_status_fn pfMountStatus,
                                    dm_io void *pvUser);

/* 12. 异步启动对账（DM_LANE_DB；空库 rev==0 零写盘，fini 后按 epoch 防 UAF） */
int bf_chat_global_rules_boot_reconcile(void);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_CHAT_GLOBAL_RULES_H */
