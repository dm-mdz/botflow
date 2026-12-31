/**
 ******************************************************************************
 * @file    main_hooks.h
 * @brief   botflow-core 全模块有序装配、BF-836 启动接线与卸载契约。
 ******************************************************************************
 */
#ifndef BF_MAIN_HOOKS_H
#define BF_MAIN_HOOKS_H

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/link.h>
#include "bf_mem_tags.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "api/agent_acp/bf_api_acp.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/mcp_server/bf_api_mcp.h"
#include "api/proxy/bf_api_proxy.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_global_rules.h"
#include "biz/cluster/bf_biz_account_reg.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/usage/bf_catalog_gen.h"
#include "svc/usage/bf_svc_catalog.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/usage/bf_svc_usage.h"
#include "svc/usage/bf_svc_usage_ext.h"

#ifdef __cplusplus
extern "C"
{
#endif

#ifndef BF_CLI_EXIT_ACCOUNT_SWITCH
#define BF_CLI_EXIT_ACCOUNT_SWITCH 42
#endif

typedef struct bf_main_cfg
{
  bool_t bVersion;
  bool_t bHeadless;
  bool_t bNoBootProbe;
  bool_t bTestEphemeralKek;
  const char *pcDataDir;
  const char *pcRootDataDir;
  const char *pcAccountID;
  const char *pcVaultKekEnv;
  const char *pcBindHost;
  const char *pcIpcPath;
  const char *pcDeviceID;
  const char *pcAuthEnv;
  const char *pcLogFilePath;
  const char *pcDevID;
  const char *pcDevName;
  char acDevID[64];
  char acDevName[64];
  uint16 u16TcpPort;
  uint16 u16HttpPort;
  uint32 u32RoleTier;
  bf_api_rpc_shutdown_fn pfOnShutdown;
} bf_main_cfg_st;

/* BF-836 T3-B2a/M4 零明文多账号密钥环入口（实现位于 bf_svc_gate_acct_vault.c / bf_svc_sec.c） */
int gate_acct_vault_init(const char *pcRootDir);
void gate_acct_vault_fini(void);
int gate_acct_vault_unlock_kek(const uint8 au8Kek[32], uint16 u16Mode);
int gate_acct_vault_unlock_kek_encoded(const char *pcEncoded, uint16 u16Mode);
bool_t gate_acct_vault_is_unlocked(void);
int gate_acct_vault_add(const char *pcAcct, const uint8 au8Grp[32], const char *pcRefOpt,
                        const char *pcPassOpt);
int gate_acct_vault_activate(const char *pcAcct, const char *pcDirOpt, uint8 au8GrpOut[32],
                             char *pcRefOut, size_t uCap);
int gate_acct_vault_activate_or_provision(const char *pcAcct, const char *pcDirOpt);
typedef int (*gate_acct_vault_keep_fn)(const char *pcAcctID, void *pvUser);
int gate_acct_vault_reconcile_deleting_ex(gate_acct_vault_keep_fn pfShouldKeep, void *pvUser,
                                          uint32 *pu32DoneOpt);
uint32 gate_acct_vault_reconcile_deleting(gate_acct_vault_keep_fn pfShouldKeep, void *pvUser);
void gate_acct_vault_revoke_all_on_switch(const char *pcReason);
bool_t sec__hex_to_bytes(dm_in const char *pcHex, dm_out uint8 *pu8Out, dm_in size_t uOutBytes);

int bf_main_vault_kek_boot_init(dm_in const bf_main_cfg_st *pstCfg);
int bf_main_boot_open_account(dm_io bf_main_cfg_st *pstCfg, dm_in const char *pcRootDir,
                              dm_out bf_acct_boot_res_st *pstBootOut,
                              dm_out bool_t *pbRolledBackOut);
int bf_main_modules_init(dm_in const bf_main_cfg_st *pstCfg);
void bf_main_modules_fini(void);
int bf_main_exit_code_get(dm_in const char *pcRootDir, dm_in int iInitRc);

#ifdef __cplusplus
}
#endif

#endif /* BF_MAIN_HOOKS_H */
