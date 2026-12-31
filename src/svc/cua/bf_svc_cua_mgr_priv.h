/**
 ******************************************************************************
 * @file    bf_svc_cua_mgr_priv.h
 * @brief   src/svc/cua 内部共享结构与跨文件辅助声明（严禁跨模块包含）。
 ******************************************************************************
 */
#ifndef BF_SVC_CUA_MGR_PRIV_H
#define BF_SVC_CUA_MGR_PRIV_H

#include "bf_svc_cua_mgr.h"
#include "common/bf_common_util.h"

#include <dm.h>

#define BF_CUA_TOPIC_TOOL_STATE 11u

typedef struct bf__cua_mgr_state
{
  bool_t bInited;
  dm_mutex_t stLock;
  char acDataDir[512];
  bool_t bHasCache;
  bf_cua_status_res_st stCachedStatus;
} bf__cua_mgr_state_st;

extern bf__cua_mgr_state_st g_stCuaMgr;

bool_t bf__cua_is_windows(void);
bool_t bf__cua_is_macos(void);
const char *bf__cua_bin_name(void);
bool_t bf__cua_file_exists_reg(dm_in const char *pcPath);
bool_t bf__cua_getenv_str(dm_in const char *pcKey, dm_out char *pcOut, dm_in size_t uCap);
int bf__cua_semver_cmp(dm_in const char *pcA, dm_in const char *pcB);
bool_t bf__cua_parse_version_str(dm_in const char *pcRaw, dm_out char *pcOut, dm_in size_t uCap);
bool_t bf__cua_read_trimmed(dm_in const char *pcPath, dm_out char *pcOut, dm_in size_t uCap);
bool_t bf__cua_verify_file_sha256(dm_in const char *pcPath, dm_in const char *pcExpectedHex,
                                  dm_out char *pcActualHexOpt, dm_in size_t uActualCap);
bool_t bf__cua_probe_bin_version_worker(dm_in const char *pcBinPath, dm_out char *pcVerOut,
                                        dm_in size_t uVerCap);
bool_t bf__cua_macos_verify_team_worker(dm_in const char *pcBinPath, dm_out char *pcTeamOut,
                                        dm_in size_t uTeamCap, dm_out char *pcErrOut,
                                        dm_in size_t uErrCap);
void bf__cua_fill_platform_caps(dm_out bf_cua_status_res_st *pstRes);
void bf__cua_build_sidecar_root(dm_out char *pcOut, dm_in size_t uCap);
void bf__cua_emit_upgrade_progress(dm_in const char *pcState, dm_in uint32 u32Pct,
                                   dm_in const char *pcVersion, dm_in const char *pcDetail);

#endif /* BF_SVC_CUA_MGR_PRIV_H */
