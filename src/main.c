/* main.c - BotFlow 三期核心守护进程装配入口（<= 250 行；全模块有序拉起与优雅退出） */
#define DM_LOG_MOD "bf.main"
#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/link.h>
#include "common/bf_dfx_log.h"
#include "api/agent_acp/bf_api_acp.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat_global_rules.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "main_hooks.h"
#include "svc/catalog/bf_svc_catalog.h"
#include "svc/sync/bf_svc_sync.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_CORE_VERSION "3.0.0"

static dm_timer_st g_stStopTimer;
static dm_signal_st g_stSigInt, g_stSigTerm;
static bool_t g_bStopTimerInit = DM_FALSE, g_bBootProbePending = DM_FALSE,
              g_bShuttingDown = DM_FALSE;
static void bf__on_boot_probe_done(dm_in int iRc, dm_io void *pvUser)
{
  g_bBootProbePending = DM_FALSE;
  if (DM_TRUE == g_bShuttingDown)
    return;
  bf_cluster_sync_local_harnesses();
  bf_acp_probe_vendor_models_on_catalog_ready(iRc, pvUser);
}
static void bf__on_stop_timer(dm_io dm_timer_st *pstT)
{
  (void)pstT;
  g_bShuttingDown = DM_TRUE;
  dm_stop(dm_default_loop());
}
static void bf__on_shutdown_req(dm_io void *pvUser)
{
  (void)pvUser;
  g_bShuttingDown = DM_TRUE;
  if (DM_TRUE == g_bStopTimerInit)
    (void)dm_timer_start(&g_stStopTimer, bf__on_stop_timer, 40u, 0u);
  else
    dm_stop(dm_default_loop());
}
static void bf__on_signal(dm_io dm_signal_st *pstSig, dm_in int iSigNum)
{
  (void)pstSig;
  (void)iSigNum;
  g_bShuttingDown = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void bf__core_run_loop(dm_in const bf_main_cfg_st *pstCfg)
{
  const char *pcNoProbe = getenv("BOTFLOW_DISABLE_BOOT_PROBE");
  bool_t bSkipProbe = pstCfg->bNoBootProbe ||
                      ((NULL != pcNoProbe) &&
                       ((0 == strcmp(pcNoProbe, "1")) || (0 == strcmp(pcNoProbe, "true")) ||
                        (0 == strcmp(pcNoProbe, "TRUE")) || (0 == strcmp(pcNoProbe, "yes"))));

  g_bBootProbePending =
      (!bSkipProbe && (DM_OK == catalog_probe_local_clis(bf__on_boot_probe_done, NULL)));
  g_bStopTimerInit = (0 == dm_timer_init(dm_default_loop(), &g_stStopTimer));
  (void)dm_signal_init(dm_default_loop(), &g_stSigInt);
  (void)dm_signal_start_oneshot(&g_stSigInt, bf__on_signal, SIGINT);
  (void)dm_signal_init(dm_default_loop(), &g_stSigTerm);
  (void)dm_signal_start_oneshot(&g_stSigTerm, bf__on_signal, SIGTERM);
  (void)fprintf(stderr,
                "[botflow-core] ready version=%s host=%s ipc=%s port=%u http=%u boot_id=%s\n",
                BF_CORE_VERSION, pstCfg->pcBindHost ? pstCfg->pcBindHost : "127.0.0.1",
                pstCfg->pcIpcPath ? pstCfg->pcIpcPath : "", (unsigned)pstCfg->u16TcpPort,
                (unsigned)pstCfg->u16HttpPort, bf_api_local_rpc_boot_id());
  (void)fflush(stderr);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  g_bShuttingDown = DM_TRUE;
  (void)dm_signal_stop(&g_stSigInt);
  (void)dm_signal_stop(&g_stSigTerm);
  dm_close((dm_handle_st *)&g_stSigInt, NULL);
  dm_close((dm_handle_st *)&g_stSigTerm, NULL);
  if (g_bStopTimerInit)
  {
    (void)dm_timer_stop(&g_stStopTimer);
    dm_close((dm_handle_st *)&g_stStopTimer, NULL);
    g_bStopTimerInit = DM_FALSE;
  }
}

static int bf__core_run_daemon(dm_io bf_main_cfg_st *pstCfg, dm_in int iArgcU8,
                               dm_io char **ppcArgvU8)
{
  char acDbPath[576], acLogDir[576], acLogFile[640], acDevID[64], acDevName[64];
  int iRc = DM_OK;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow.db", pstCfg->pcDataDir);
  (void)snprintf(acLogDir, sizeof(acLogDir), "%s/logs", pstCfg->pcDataDir);
  (void)snprintf(acLogFile, sizeof(acLogFile), "%s/botflow-core.log", acLogDir);
  if ((DM_OK != (iRc = dm_fs_mkdir_p(pstCfg->pcDataDir, 0700))) ||
      (DM_OK != (iRc = dm_link_init())) || (DM_OK != (iRc = dm_db_open(acDbPath))))
    goto out_free;
  bf_cluster_resolve_device_identity(pstCfg->pcDataDir, pstCfg->pcDeviceID, acDevID,
                                     sizeof(acDevID), acDevName, sizeof(acDevName));
  /* BF-366: 守护态日志落盘后关闭 console 输出，防父进程未消费管道导致写阻塞 */
  if (DM_OK == dm_log_init(acLogDir, "botflow-core", DM_LOG_LEVEL_INFO, 10, 3))
    dm_log_set_console(0);
  pstCfg->pcLogFilePath = acLogFile;
  pstCfg->pcDevID = acDevID;
  pstCfg->pcDevName = acDevName;
  pstCfg->pfOnShutdown = bf__on_shutdown_req;
  iRc = bf_main_modules_init(pstCfg);
  dm_set_init_phase(DM_FALSE);
  if (DM_OK == iRc)
  {
    (void)bf_chat_global_rules_boot_reconcile();
    bf__core_run_loop(pstCfg);
  }
  while ((DM_TRUE == g_bBootProbePending) && (0 != dm_run(dm_default_loop(), DM_RUN_ONCE)))
    continue;
  bf_main_modules_fini();
  dm_db_close();
  dm_link_fini();
  for (uint32 u32D = 0u; (u32D < 64u) && (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT)); u32D++)
    continue;
  (void)dm_loop_close(dm_default_loop());
  dm_log_close();
  dm_library_shutdown();
out_free:
  dm_os_argv_free(iArgcU8, ppcArgvU8);
  if (0u != dm_mem_leaked_bytes())
    dm_mem_dump();
  (void)fprintf(stderr, "[botflow-core] stopped leaked_bytes=%llu\n",
                (unsigned long long)dm_mem_leaked_bytes());
  return (DM_OK == iRc) ? BF_CLI_EXIT_OK : bf_cli_exit_code(iRc);
}

static int bf__core_parse_args(dm_in int argc, dm_in char **argv, dm_io bf_main_cfg_st *pstCfg)
{
  for (int i = 1; i < argc; i++)
  {
    const char *pcA = argv[i];
    bool_t bN = ((i + 1) < argc);
    if (0 == strcmp(pcA, "--version"))
      pstCfg->bVersion = DM_TRUE;
    else if (0 == strcmp(pcA, "--headless"))
      pstCfg->bHeadless = DM_TRUE;
    else if (0 == strcmp(pcA, "--no-boot-probe"))
      pstCfg->bNoBootProbe = DM_TRUE;
    else if ((0 == strcmp(pcA, "--help")) || (0 == strcmp(pcA, "-h")))
    {
      (void)fputs("usage: botflow-core [--version] [--headless] [--no-boot-probe] [--data-dir D] "
                  "[--host ADDR] [--ipc PATH] [--port N] [--http-port N] [--role-tier 10|20|30] "
                  "[--device-id ID] [--auth-token-env ENV]\n",
                  stderr);
      return 1;
    }
    else if (bN && (0 == strcmp(pcA, "--data-dir")))
      pstCfg->pcDataDir = argv[++i];
    else if (bN && ((0 == strcmp(pcA, "--host")) || (0 == strcmp(pcA, "--bind-host"))))
      pstCfg->pcBindHost = argv[++i];
    else if (bN && (0 == strcmp(pcA, "--ipc")))
      pstCfg->pcIpcPath = argv[++i];
    else if (bN && (0 == strcmp(pcA, "--device-id")))
      pstCfg->pcDeviceID = argv[++i];
    else if (bN && (0 == strcmp(pcA, "--auth-token-env")))
      pstCfg->pcAuthEnv = argv[++i];
    else if (bN && (0 == strcmp(pcA, "--port")))
      pstCfg->u16TcpPort = (uint16)atoi(argv[++i]);
    else if (bN && (0 == strcmp(pcA, "--http-port")))
      pstCfg->u16HttpPort = (uint16)atoi(argv[++i]);
    else if (bN && (0 == strcmp(pcA, "--role-tier")))
      pstCfg->u32RoleTier = (uint32)atoi(argv[++i]);
    else
    {
      (void)fprintf(stderr, "botflow-core: invalid argument '%s'\n", pcA);
      return -1;
    }
  }
  return 0;
}

int main(int argc, char **argv)
{
  bf_main_cfg_st stCfg = {
      .pcDataDir = "./botflow_data", .pcBindHost = "0.0.0.0", .u32RoleTier = BF_ROLE_TIER_DESKTOP};
  int iArgcU8 = 0, iArg = 0;
  char **ppcArgvU8 = NULL, acUvTp[16];
  size_t uUvTpLen = sizeof(acUvTp);
  if (0 != dm_os_getenv("UV_THREADPOOL_SIZE", acUvTp, &uUvTpLen))
    (void)dm_os_setenv("UV_THREADPOOL_SIZE", "16");
  dm_mem_tag_init();
  bf_mem_tags_init();
  if (DM_OK != dm_os_argv_utf8(argc, argv, &iArgcU8, &ppcArgvU8))
    return BF_CLI_EXIT_BAD_ARG;
  iArg = bf__core_parse_args(iArgcU8, ppcArgvU8, &stCfg);
  if ((0 != iArg) || (DM_TRUE == stCfg.bVersion))
  {
    if ((0 == iArg) && (DM_TRUE == stCfg.bVersion))
      (void)fprintf(stdout, "botflow-core %s (proto=%u, dm=%s)\n", BF_CORE_VERSION,
                    (unsigned)BF_WIRE_CURRENT_PROTO_VER, dm_version_string());
    dm_os_argv_free(iArgcU8, ppcArgvU8);
    return (iArg < 0) ? BF_CLI_EXIT_BAD_ARG : BF_CLI_EXIT_OK;
  }
  if ((NULL == stCfg.pcIpcPath) && (0u == stCfg.u16TcpPort) && (0u == stCfg.u16HttpPort))
  {
    int iHeadlessRc = BF_CLI_EXIT_INTERNAL;
    dm_set_loop_thread();
    dm_set_init_phase(DM_TRUE);
    if (DM_OK == dm_link_init())
    {
      dm_set_init_phase(DM_FALSE);
      BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "CORE_HEADLESS_READY"}), "ver=%s proto=%u rpcs=%u",
                  BF_CORE_VERSION, (unsigned)BF_WIRE_CURRENT_PROTO_VER, (unsigned)BF_RPC_COUNT);
      dm_link_fini();
      (void)dm_loop_close(dm_default_loop());
      iHeadlessRc = BF_CLI_EXIT_OK;
    }
    dm_os_argv_free(iArgcU8, ppcArgvU8);
    return iHeadlessRc;
  }
  if ((0u != stCfg.u16TcpPort) && (0u == stCfg.u16HttpPort))
    stCfg.u16HttpPort = ((uint16)(stCfg.u16TcpPort + 1u) == (uint16)BF_CHAN_PORT_SYNC)
                            ? (uint16)(stCfg.u16TcpPort + 2u)
                            : (uint16)(stCfg.u16TcpPort + 1u);
  return bf__core_run_daemon(&stCfg, iArgcU8, ppcArgvU8);
}
