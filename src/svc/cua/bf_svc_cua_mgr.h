/**
 ******************************************************************************
 * @file    bf_svc_cua_mgr.h
 * @brief   BF-761 (origin BF-261) L2 CUA (cua-driver) 生命周期管理公开契约：
 *          - 4 级确定性二进制解析（override -> managed -> bundled -> external）；
 *          - 工作线程异步版本/能力/TCC 探测（5714 tool.cua.status）；
 *          - SHA-256 强校验原子热升级与回滚（5715 tool.cua.upgrade）及
 *            macOS TeamIdentifier 强守卫（防破坏 TCC 权限）。
 ******************************************************************************
 */
#ifndef BF_SVC_CUA_MGR_H
#define BF_SVC_CUA_MGR_H

#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_CUA_PATH_CAP 1024u
#define BF_CUA_VER_CAP 64u
#define BF_CUA_MIN_COMPAT_VER "0.73.0"
#define BF_CUA_STATUS_CACHE_TTL_MS (6LL * 60LL * 60LL * 1000LL)

typedef struct bf_cua_resolve_info
{
  bool_t bInstalled;
  char acSource[16]; /* "override" | "managed" | "bundled" | "external" | "missing" */
  char acPath[BF_CUA_PATH_CAP];
  char acBundledPath[BF_CUA_PATH_CAP];
  char acManagedPath[BF_CUA_PATH_CAP];
  char acSha256[65];
  bool_t bExternalFallbackWarn;
} bf_cua_resolve_info_st;

typedef struct bf_cua_status_res
{
  bool_t bInstalled;
  char acSource[16];
  char acPath[BF_CUA_PATH_CAP];
  char acVersion[BF_CUA_VER_CAP];
  char acBundledVersion[BF_CUA_VER_CAP];
  char acLatestVersion[BF_CUA_VER_CAP];
  bool_t bUpdateAvailable;
  bool_t bCompatOk;
  char acTccAccessibility[16];   /* "granted" | "denied" | "unknown" | "na" */
  char acTccScreenRecording[16]; /* "granted" | "denied" | "unknown" | "na" */
  char acDisplayBackend[32];     /* "macos_quartz" | "win32" | "wayland" | "x11" | "headless" */
  char acUpgradeMode[24];        /* "hot_sidecar" | "host_app_update" | "manual" */
  char acReleaseNotesUrl[256];
  char acSha256[65];
  char acTeamID[32];
  int64 i64ProbedAtMs;
} bf_cua_status_res_st;

typedef struct bf_cua_upgrade_req
{
  char acAction[16]; /* "upgrade" | "rollback" */
  char acSourcePath[BF_CUA_PATH_CAP];
  char acExpectedSha256[65];
  char acTargetVersion[BF_CUA_VER_CAP];
  bool_t bAllowMacSignedFeed; /* DM_TRUE when caller explicitly uses signed feed/local pkg */
} bf_cua_upgrade_req_st;

typedef struct bf_cua_upgrade_res
{
  bool_t bOk;
  bool_t bRollbackOk;
  char acAction[16];
  char acUpgradeMode[24];
  char acPrevVersion[BF_CUA_VER_CAP];
  char acNewVersion[BF_CUA_VER_CAP];
  char acActivePath[BF_CUA_PATH_CAP];
  char acSha256[65];
  char acError[256];
} bf_cua_upgrade_res_st;

typedef void (*bf_cua_status_cb)(dm_in int iRc, dm_in const bf_cua_status_res_st *pstRes,
                                 dm_io void *pvUser);
typedef void (*bf_cua_upgrade_cb)(dm_in int iRc, dm_in const bf_cua_upgrade_res_st *pstRes,
                                  dm_io void *pvUser);

int bf_svc_cua_mgr_init(dm_in const char *pcDataDir);
void bf_svc_cua_mgr_fini(void);

/* 确定性 4 级二进制解析（可在任意线程调用，不阻塞执行子进程） */
int bf_svc_cua_resolve(dm_out bf_cua_resolve_info_st *pstOut);

/* 快速非阻塞诊断摘要（用于 5712 tool.diag.harness 与 ACP 注入） */
int bf_svc_cua_summary_get(dm_out bf_cua_status_res_st *pstOut);

/* 5714 tool.cua.status：工作线程异步版本/更新/能力探测（6h 缓存，force_refresh 穿透） */
int bf_svc_cua_status_async(dm_in bool_t bForceRefresh, dm_in bf_cua_status_cb pfDone,
                            dm_io void *pvUser);

/* 校验 /target_version 严格白名单 [A-Za-z0-9._-]（禁 / \ .. 前导. 空串 超长>63） */
bool_t bf_svc_cua_target_version_valid(dm_in const char *pcVer);

/* 5715 tool.cua.upgrade：工作线程 SHA-256 校验 + 原子热切换/回滚 + macOS TeamID 守卫 */
int bf_svc_cua_upgrade_async(dm_in const bf_cua_upgrade_req_st *pstReq,
                             dm_in bf_cua_upgrade_cb pfDone, dm_io void *pvUser);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_CUA_MGR_H */
