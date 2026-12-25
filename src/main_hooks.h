/**
 ******************************************************************************
 * @file    main_hooks.h
 * @brief   botflow-core 全模块有序装配与卸载入口（仅暴露顶层初始化/退出契约）。
 ******************************************************************************
 */
#ifndef BF_MAIN_HOOKS_H
#define BF_MAIN_HOOKS_H

#include "api/local_rpc/bf_api_local_rpc.h"

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct bf_main_cfg
{
  bool_t bVersion;
  bool_t bHeadless;
  bool_t bNoBootProbe;
  const char *pcDataDir;
  const char *pcBindHost;
  const char *pcIpcPath;
  const char *pcDeviceID;
  const char *pcAuthEnv;
  const char *pcLogFilePath;
  const char *pcDevID;
  const char *pcDevName;
  uint16 u16TcpPort;
  uint16 u16HttpPort;
  uint32 u32RoleTier;
  bf_api_rpc_shutdown_fn pfOnShutdown;
} bf_main_cfg_st;

int bf_main_modules_init(dm_in const bf_main_cfg_st *pstCfg);
void bf_main_modules_fini(void);

#ifdef __cplusplus
}
#endif

#endif /* BF_MAIN_HOOKS_H */
