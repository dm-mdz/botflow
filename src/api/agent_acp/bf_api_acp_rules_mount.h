/**
 ******************************************************************************
 * @file    bf_api_acp_rules_mount.h
 * @brief   BF-650 全厂商（claude / codex / agy）全局 AGENTS.md 非破坏标记块挂载、
 *          路径安全防线与 O(1) 挂载状态缓存接口（0 OS 宏）。
 ******************************************************************************
 */
#ifndef BF_API_ACP_RULES_MOUNT_H
#define BF_API_ACP_RULES_MOUNT_H

#include "biz/chat/bf_biz_chat_global_rules.h"

#include <dm/errno.h>
#include <dm/type.h>

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* 1. 内存非破坏标记块合并（UTF-8 BOM / CRLF 保真、dao 共存、畸形/重复标记 fail-closed） */
int bf_acp_rules_merge_block(dm_in const char *pcExisting, dm_in size_t uExistingLen,
                             dm_in const char *pcContent, dm_in size_t uContentLen,
                             dm_in int64 i64Rev, dm_out char **ppcOut, dm_out size_t *puOutLen,
                             dm_out bool_t *pbChangedOut);

/* 2. 向本机全部已启用厂商原生目录原子挂载全局 AGENTS.md 并刷新 O(1) 缓存 */
void bf_acp_rules_mount_apply(dm_in const char *pcContent, dm_in size_t uLen, dm_in int64 i64Rev,
                              dm_io void *pvUser);

/* 3. O(1) 读取缓存的全厂商挂载状态（0 磁盘 I/O） */
uint32 bf_acp_rules_mount_get_status(dm_out bf_chat_rules_mount_stat_st *pastOut,
                                     dm_in uint32 u32Cap, dm_io void *pvUser);

/* 4. 退出清理：销毁挂载遥测互斥锁与限流桶 */
void bf_acp_rules_mount_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* BF_API_ACP_RULES_MOUNT_H */
