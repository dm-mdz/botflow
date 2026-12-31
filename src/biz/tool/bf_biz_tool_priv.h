/**
 ******************************************************************************
 * @file    bf_biz_tool_priv.h
 * @brief   B4 工作区工具模块内部共享状态与辅助声明（严禁跨模块包含）。
 ******************************************************************************
 */
#ifndef BF_BIZ_TOOL_PRIV_H
#define BF_BIZ_TOOL_PRIV_H

#include "bf_biz_tool.h"
#include "common/bf_common_util.h"

#include <dm.h>

#define BF_TOOL_BROWSER_PROJ_MAX 64u
#define BF_TOOL_ACL_CACHE_MAX 512u
#define BF_TOOL_PATH_CAP 1024u

typedef struct bf__tool_preview_slot
{
  bool_t bUsed;
  int64 i64ProjID;
  char acToken[65];
  char acResolvedPath[BF_TOOL_PATH_CAP];
  char acMimeHint[96];
  char acFileName[160];
  int64 i64ExpireMs;
  int64 i64IssuedMs;
  uint32 u32UsesLeft;
} bf__tool_preview_slot_st;

typedef struct bf__tool_acl_entry
{
  bool_t bUsed;
  int64 i64ID;
  int64 i64ProjID;
  bool_t bIsWhitelist;
  bool_t bEnabled;
  char acPattern[BF_BROWSER_PATTERN_MAX + 1u];
} bf__tool_acl_entry_st;

typedef struct bf__tool_mgr
{
  bool_t bInited;
  dm_mutex_t stLock;
  char acDataDir[512];
  bf_tool_human_idle_ms_fn pfGetHumanIdleMs;
  bf_tool_cua_exec_fn pfExecCua;
  void *pvUser;

  /* 浏览器 BF-242 独立双锁状态 */
  bf_browser_lock_state_st astBrowserLocks[BF_TOOL_BROWSER_PROJ_MAX];
  bool_t abBrowserLockUsed[BF_TOOL_BROWSER_PROJ_MAX];

  /* 浏览器 ACL 内存镜像缓存 */
  bf__tool_acl_entry_st astAclCache[BF_TOOL_ACL_CACHE_MAX];

  /* 预览令牌 256 槽 */
  bf__tool_preview_slot_st astTokens[BF_PREVIEW_TOKEN_MAX];

  /* 附件保留天数策略缓存 */
  int32 i32RetentionDays;
  int64 i64PolicyUpdatedMs;

  /* Git 超时覆盖（0 = 使用默认 BF_GIT_TIMEOUT_MS 15000ms） */
  uint32 u32GitTimeoutOverrideMs;

  /* CUA 全局独占租约 */
  bf_cua_lease_st stCuaLease;
} bf__tool_mgr_st;

extern bf__tool_mgr_st g_stBizTool;

/* 跨文件共享工具函数 */
char bf__tool_ascii_lower(dm_in char cCh);
bool_t bf__tool_file_is_regular(dm_in const char *pcPath);
bool_t bf__tool_path_is_dir(dm_in const char *pcPath);
bool_t bf__tool_find_bin_in_path(dm_in const char *pcBin, dm_out char *pcOut, dm_in size_t uCap);
bool_t bf__tool_realpath_sync(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap);
int bf__tool_check_work_or_managed_attach_path(dm_in const char *pcWorkDir,
                                               dm_in const char *pcTargetPath,
                                               dm_out char *pcResolvedOut, dm_in size_t uCap);

/* 子域清理与跨文件缓存钩子（供同模块调用） */
void bf__tool_acl_cache_upsert(dm_in int64 i64ID, dm_in int64 i64ProjID, dm_in bool_t bIsWhitelist,
                               dm_in const char *pcPattern, dm_in bool_t bEnabled);
void bf__tool_acl_cache_remove(dm_in int64 i64ID);
void bf__tool_term_fini_all(void);
uint32 bf__tool_term_active_count(void);
void bf__tool_cua_reset(void);

/* CUA 前台/后台描边与人工抢占退避状态机辅助（bf_biz_tool_cua_sm.c） */
const char *bf__tool_cua_sm_norm_mode(dm_in const char *pcMode);
void bf__tool_cua_sm_init_defaults(dm_io bf_cua_lease_st *pstLease);
int bf__tool_cua_sm_on_preempt_locked(dm_io bf_cua_lease_st *pstLease, dm_in int64 i64NowMs,
                                      dm_in const char *pcReason, dm_out bool_t *pbEmitOut,
                                      dm_out uint64 *pu64DelayMsOut);
void bf__tool_cua_sm_on_active_locked(dm_io bf_cua_lease_st *pstLease, dm_in const char *pcMode,
                                      dm_out bool_t *pbEmitOut);
void bf__tool_cua_sm_on_clear_locked(dm_io bf_cua_lease_st *pstLease, dm_in bool_t bKeepPaused,
                                     dm_out bool_t *pbEmitOut);
void bf__tool_cua_sm_emit_border(dm_in const bf_cua_lease_st *pstSnap, dm_in uint64 u64DelayMs,
                                 dm_in const char *pcReason);

/* DOM 脱敏共享缓冲与辅助函数（bf_biz_tool_browser_redact.c） */
typedef struct bf__tool_buf
{
  char *pcData;
  size_t uLen;
  size_t uCap;
} bf__tool_buf_st;

typedef struct bf__tool_tag_attr
{
  size_t uNameOff;
  size_t uNameLen;
  size_t uValOff;
  size_t uValLen;
  size_t uRawValStart; /* 含引号起止，供 value 替换 */
  size_t uRawValEnd;
  bool_t bHasVal;
} bf__tool_tag_attr_st;

int bf__tool_buf_append(dm_io bf__tool_buf_st *pstB, dm_in const char *pcSrc, dm_in size_t uAdd);
bool_t bf__tool_ieq_n(dm_in const char *pcA, dm_in size_t uLen, dm_in const char *pcLit);
bool_t bf__tool_icontains_n(dm_in const char *pcHay, dm_in size_t uHayLen,
                            dm_in const char *pcNeedle);
bool_t bf__tool_is_ws(dm_in char cCh);
bool_t bf__tool_is_void_tag(dm_in const char *pcTag, dm_in size_t uLen);
int bf__tool_emit_redacted_values(dm_in const char *pcTag, dm_in size_t uTagLen,
                                  dm_in const bf__tool_tag_attr_st *pastAttrs,
                                  dm_in uint32 u32AttrCnt, dm_io bf__tool_buf_st *pstOut);

/* 插件 dao 运行时根路径与 serve-<port>.json 口令读取（bf_biz_tool_plugin_dao.c） */
bool_t bf__plug_dao_resolve_root(dm_in const char *pcSlotDaoRoot, dm_out char *pcOut,
                                 dm_in size_t uCap);
bool_t bf__plug_dao_read_token(dm_in uint16 u16Port, dm_in const char *pcSlotLocalDir,
                               dm_out char *pcOut, dm_in size_t uCap);

#endif /* BF_BIZ_TOOL_PRIV_H */
