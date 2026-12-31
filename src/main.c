/* main.c - BotFlow 三期核心守护进程装配入口（<= 250 行；全模块有序拉起与优雅退出） */
#define DM_LOG_MOD "bf.main"
#include "main_hooks.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_CORE_VERSION "3.1.0"
#define BF_ARG_FLAG(k, d) else if (0 == strcmp(pcA, k)) d = DM_TRUE
#define BF_ARG_STR(k, d) else if (bN && (0 == strcmp(pcA, k))) d = argv[++i]
#define BF_ARG_U16(k, d) else if (bN && (0 == strcmp(pcA, k))) d = (uint16)atoi(argv[++i])

static dm_timer_st g_stStopTimer;
static dm_signal_st g_stSigInt, g_stSigTerm;
static bool_t g_bStopTimerInit = DM_FALSE, g_bShuttingDown = DM_FALSE, g_bSigStopped = DM_FALSE;
static void bf__on_boot_probe_done(dm_in int iRc, dm_io void *pvUser)
{
  if (DM_TRUE == g_bShuttingDown)
    return;
  bf_cluster_sync_local_harnesses();
  bf_acp_probe_vendor_models_on_catalog_ready(iRc, pvUser);
}
static void bf__on_stop_timer(dm_io dm_timer_st *pstT)
{
  ((void)pstT, g_bShuttingDown = DM_TRUE, dm_stop(dm_default_loop()));
}
static void bf__on_shutdown_req(dm_io void *pvU)
{
  ((void)pvU, g_bShuttingDown = DM_TRUE);
  if (DM_TRUE == g_bStopTimerInit)
    (void)dm_timer_start(&g_stStopTimer, bf__on_stop_timer, 40u, 0u);
  else
    dm_stop(dm_default_loop());
}
static void bf__on_signal(dm_io dm_signal_st *pstS, dm_in int iSig)
{
  ((void)pstS, (void)iSig, g_bSigStopped = DM_TRUE, g_bShuttingDown = DM_TRUE,
   dm_stop(dm_default_loop()));
}
static void bf__core_run_loop(dm_in const bf_main_cfg_st *pstCfg)
{
  bool_t bSkip = pstCfg->bNoBootProbe || bf_env_truthy("BOTFLOW_DISABLE_BOOT_PROBE");
  if (!bSkip)
    (void)catalog_probe_local_clis(bf__on_boot_probe_done, NULL);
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
  ((void)dm_signal_stop(&g_stSigInt), (void)dm_signal_stop(&g_stSigTerm));
  (dm_close((dm_handle_st *)&g_stSigInt, NULL), dm_close((dm_handle_st *)&g_stSigTerm, NULL));
  if (g_bStopTimerInit)
  {
    ((void)dm_timer_stop(&g_stStopTimer), dm_close((dm_handle_st *)&g_stStopTimer, NULL));
    g_bStopTimerInit = DM_FALSE;
  }
}
static int bf__core_run_daemon(dm_io bf_main_cfg_st *pstCfg, dm_in int iArgcU8,
                               dm_io char **ppcArgvU8)
{
  bf_acct_boot_res_st stBoot;
  char acLogDir[576], acLogFile[640];
  bool_t bRolledBack = DM_FALSE, bRebind = DM_FALSE;
  const char *pcRoot = pstCfg->pcDataDir;
  int iRc = DM_OK, iExit = BF_CLI_EXIT_OK;
  dm_set_loop_thread();
  (void)snprintf(acLogDir, sizeof(acLogDir), "%s/logs", pcRoot);
  (void)snprintf(acLogFile, sizeof(acLogFile), "%s/botflow-core.log", acLogDir);
  if (DM_OK != (iRc = dm_fs_mkdir_p(pcRoot, 0700)))
    goto out_free;
  if (DM_OK == dm_log_init(acLogDir, "botflow-core", DM_LOG_LEVEL_INFO, 10, 3))
    dm_log_set_console(0);
  pstCfg->pcRootDataDir = pcRoot;
  pstCfg->pcLogFilePath = acLogFile;
  pstCfg->pfOnShutdown = bf__on_shutdown_req;
  if (DM_OK == (iRc = bf_main_vault_kek_boot_init(pstCfg)))
  {
    bf_rpc_session_set_rebind_supported(DM_TRUE);
    do
    {
      bRebind = DM_FALSE;
      g_bShuttingDown = DM_FALSE;
      dm_set_init_phase(DM_TRUE);
      if ((DM_OK == (iRc = dm_link_init())) &&
          (DM_OK == (iRc = bf_main_boot_open_account(pstCfg, pcRoot, &stBoot, &bRolledBack))))
        (dm_set_init_phase(DM_FALSE), bf__core_run_loop(pstCfg));
      else
        dm_set_init_phase(DM_FALSE);
      (catalog_probe_drain_shutdown(), bf_main_modules_fini(), dm_db_close(), dm_link_fini());
      for (uint32 u32D = 0u; (u32D < 64u) && (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT));
           u32D++)
        continue;
      (void)bf_acct_reg_sweep_deleting(pcRoot);
      if ((DM_OK == iRc) && (DM_FALSE == g_bSigStopped))
        bRebind = bf_rpc_session_take_rebind_req();
    } while (DM_TRUE == bRebind);
    bf_rpc_session_set_rebind_supported(DM_FALSE);
    gate_acct_vault_fini();
  }
  ((void)dm_loop_close(dm_default_loop()), dm_log_close(), dm_library_shutdown());
out_free:
  iExit = bf_main_exit_code_get(pcRoot, iRc);
  dm_os_argv_free(iArgcU8, ppcArgvU8);
  if (0u != dm_mem_leaked_bytes())
    dm_mem_dump();
  (void)fprintf(stderr, "[botflow-core] stopped leaked_bytes=%llu exit=%d\n",
                (unsigned long long)dm_mem_leaked_bytes(), iExit);
  return iExit;
}
static int bf__core_parse_args(dm_in int argc, dm_in char **argv, dm_io bf_main_cfg_st *pstC)
{
  for (int i = 1; i < argc; i++)
  {
    const char *pcA = argv[i];
    bool_t bN = ((i + 1) < argc);
    if (0 == strcmp(pcA, "--version"))
      pstC->bVersion = DM_TRUE;
    BF_ARG_FLAG("--headless", pstC->bHeadless);
    BF_ARG_FLAG("--no-boot-probe", pstC->bNoBootProbe);
    BF_ARG_FLAG("--test-ephemeral-kek", pstC->bTestEphemeralKek);
    else if (0 == strncmp(pcA, "--vault-kek-env=", 16u)) pstC->pcVaultKekEnv = pcA + 16u;
    else if ((0 == strcmp(pcA, "--help")) || (0 == strcmp(pcA, "-h"))) return (
        (void)fputs("usage: botflow-core [--version|--headless|--no-boot-probe] "
                    "[--data-dir D] [--host A] [--ipc P] [--port N] [--http-port N] "
                    "[--role-tier N] [--device-id ID] [--auth-token-env E] "
                    "[--vault-kek-env V] [--test-ephemeral-kek]\n",
                    stderr),
        1);
    BF_ARG_STR("--data-dir", pstC->pcDataDir);
    BF_ARG_STR("--host", pstC->pcBindHost);
    BF_ARG_STR("--bind-host", pstC->pcBindHost);
    BF_ARG_STR("--ipc", pstC->pcIpcPath);
    BF_ARG_STR("--device-id", pstC->pcDeviceID);
    BF_ARG_STR("--auth-token-env", pstC->pcAuthEnv);
    BF_ARG_STR("--vault-kek-env", pstC->pcVaultKekEnv);
    BF_ARG_U16("--port", pstC->u16TcpPort);
    BF_ARG_U16("--http-port", pstC->u16HttpPort);
    else if (bN && (0 == strcmp(pcA, "--role-tier"))) pstC->u32RoleTier = (uint32)atoi(argv[++i]);
    else return ((void)fprintf(stderr, "botflow-core: invalid argument '%s'\n", pcA), -1);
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
  if ((0 != (iArg = bf__core_parse_args(iArgcU8, ppcArgvU8, &stCfg))) ||
      (DM_TRUE == stCfg.bVersion))
  {
    if ((0 == iArg) && (DM_TRUE == stCfg.bVersion))
      (void)fprintf(stdout, "botflow-core %s (proto=%u, dm=%s)\n", BF_CORE_VERSION,
                    (unsigned)BF_WIRE_CURRENT_PROTO_VER, dm_version_string());
    dm_os_argv_free(iArgcU8, ppcArgvU8);
    return (iArg < 0) ? BF_CLI_EXIT_BAD_ARG : BF_CLI_EXIT_OK;
  }
  if ((NULL == stCfg.pcIpcPath) && (0u == stCfg.u16TcpPort) && (0u == stCfg.u16HttpPort))
  {
    int iHRc = BF_CLI_EXIT_INTERNAL;
    dm_set_loop_thread();
    dm_set_init_phase(DM_TRUE);
    if (DM_OK == dm_link_init())
    {
      dm_set_init_phase(DM_FALSE);
      BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "CORE_HEADLESS_READY"}), "ver=%s proto=%u rpcs=%u",
                  BF_CORE_VERSION, (unsigned)BF_WIRE_CURRENT_PROTO_VER, (unsigned)BF_RPC_COUNT);
      dm_link_fini();
      (void)dm_loop_close(dm_default_loop());
      iHRc = BF_CLI_EXIT_OK;
    }
    dm_os_argv_free(iArgcU8, ppcArgvU8);
    return iHRc;
  }
  if ((0u != stCfg.u16TcpPort) && (0u == stCfg.u16HttpPort))
    stCfg.u16HttpPort = ((uint16)(stCfg.u16TcpPort + 1u) == (uint16)BF_CHAN_PORT_SYNC)
                            ? (uint16)(stCfg.u16TcpPort + 2u)
                            : (uint16)(stCfg.u16TcpPort + 1u);
  return bf__core_run_daemon(&stCfg, iArgcU8, ppcArgvU8);
}
