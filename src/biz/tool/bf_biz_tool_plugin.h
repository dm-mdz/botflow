/**
 ******************************************************************************
 * @file    bf_biz_tool_plugin.h
 * @brief   B4 插件发现、授信校验、plugin-config.json 持久化、loopback 进程与票据引擎。
 ******************************************************************************
 */
#ifndef BF_BIZ_TOOL_PLUGIN_H
#define BF_BIZ_TOOL_PLUGIN_H

#include <dm/errno.h>
#include <dm/type.h>

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_TOOL_PLUGIN_ENV_MAX 24u
#define BF_TOOL_PLUGIN_POLL_MS 100u

typedef struct bf_tool_plugin_proxy_target
{
  char acPluginID[65];
  char acMode[16]; /* "static" | "loopback" */
  char acRootDir[512];
  char acEntry[256];
  uint16 u16Port;
  char acDaoToken[128];
} bf_tool_plugin_proxy_target_st;

typedef struct bf_tool_plugin_env
{
  char *apcEntries[BF_TOOL_PLUGIN_ENV_MAX];
  uint32 u32Count;
} bf_tool_plugin_env_st;

typedef void (*bf_tool_plugin_rpc_cb)(dm_in int iRc, dm_in const char *pcRespJson,
                                      dm_in size_t uRespLen, dm_io void *pvUser);
typedef void (*bf_tool_plugin_poll_sync_cb)(dm_in bool_t bNeedPoll);
typedef void (*bf_tool_plugin_emit_err_cb)(dm_in bf_tool_plugin_rpc_cb pfDone, dm_io void *pvUser,
                                           dm_in int iRc, dm_in const char *pcMsgOpt);
typedef bool_t (*bf_tool_plugin_resolve_exe_cb)(dm_in const char *pcCmd, dm_out char *pcOut,
                                                dm_in size_t uCap);
typedef int (*bf_tool_plugin_build_env_cb)(dm_in uint16 u16Port,
                                           dm_out bf_tool_plugin_env_st *pstOut);
typedef void (*bf_tool_plugin_free_env_cb)(dm_io bf_tool_plugin_env_st *pstEnv);

typedef struct bf_tool_plugin_opt
{
  const char *pcDataDir;
  uint16 u16HttpPort;
  bf_tool_plugin_poll_sync_cb pfPollSync;
  bf_tool_plugin_emit_err_cb pfEmitErr;
  bf_tool_plugin_resolve_exe_cb pfResolveExe;
  bf_tool_plugin_build_env_cb pfBuildEnv;
  bf_tool_plugin_free_env_cb pfFreeEnv;
} bf_tool_plugin_opt_st;

void bf_biz_tool_plugin_init(dm_in const bf_tool_plugin_opt_st *pstOpt);
void bf_biz_tool_plugin_set_runtime(dm_in const char *pcDataDir, dm_in uint16 u16HttpPort);
void bf_biz_tool_plugin_reset_all(void);
void bf_biz_tool_plugin_fini(void);
void bf_biz_tool_plugin_poll_tick(void);

bool_t bf_biz_tool_plugin_resolve_exe(dm_in const char *pcCmd, dm_out char *pcOut,
                                      dm_in size_t uCap);
int bf_biz_tool_plugin_build_env(dm_in uint16 u16Port, dm_out bf_tool_plugin_env_st *pstOut);
void bf_biz_tool_plugin_free_env(dm_io bf_tool_plugin_env_st *pstEnv);

bool_t bf_biz_tool_plugin_resolve_direct(dm_in const char *pcID,
                                         dm_out bf_tool_plugin_proxy_target_st *pstOut);
bool_t bf_biz_tool_plugin_resolve_ticket(dm_in const char *pcTik, dm_in const char *pcID,
                                         dm_out bf_tool_plugin_proxy_target_st *pstOut);
bool_t bf_biz_tool_plugin_is_port_in_use(dm_in uint16 u16Port);

int bf_biz_tool_plugin_list(dm_in bool_t bRefresh, dm_in bf_tool_plugin_rpc_cb pfDone,
                            dm_io void *pvUser);
int bf_biz_tool_plugin_enable(dm_in const char *pcID, dm_in bool_t bEnabled,
                              dm_in bf_tool_plugin_rpc_cb pfDone, dm_io void *pvUser);
int bf_biz_tool_plugin_launch(dm_in const char *pcID, dm_in bf_tool_plugin_rpc_cb pfDone,
                              dm_io void *pvUser);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_TOOL_PLUGIN_H */
