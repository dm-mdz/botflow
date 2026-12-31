/**
 * @file bf_rpc_plugin.c
 * @brief BF-693 插件薄 RPC 适配层（业务逻辑在 biz/tool/bf_biz_tool_plugin.c）。
 */
#define DM_LOG_MOD "api.rpc.plugin"

#include "bf_rpc_priv.h"
#include "biz/tool/bf_biz_tool_plugin.h"
#include "svc/sched/bf_svc_sched.h"

#include <string.h>

static bool_t g_bPlugPollArmed = DM_FALSE;

static void bf__plug_on_sched_tick(dm_in const bf_sched_fire_ctx_st *pstC, dm_io void *pvU)
{
  (void)pstC, (void)pvU, bf_biz_tool_plugin_poll_tick();
}

static void bf__plug_poll_sync(dm_in bool_t bNeed)
{
  if (!bNeed)
  {
    if (g_bPlugPollArmed)
      g_bPlugPollArmed = DM_FALSE, (void)sched_cancel_key("rpc.plugin.poll");
    return;
  }
  if (!g_bPlugPollArmed)
  {
    bf_sched_job_req_st stR = {0};
    stR.pcKey = "rpc.plugin.poll";
    stR.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stR.u32DelayMs = stR.u32RepeatMs = BF_TOOL_PLUGIN_POLL_MS;
    stR.pfCb = bf__plug_on_sched_tick;
    if (DM_OK == sched_schedule(&stR, NULL))
      g_bPlugPollArmed = DM_TRUE;
  }
}

static int bf__plug_build_env_cb(dm_in uint16 u16P, dm_out bf_tool_plugin_env_st *pstO)
{
  bf__rpc_plugin_env_st stE;
  int iRc = bf__rpc_plugin_build_env(u16P, &stE);
  if (DM_OK == iRc)
    memcpy(pstO->apcEntries, stE.apcEntries, sizeof(pstO->apcEntries)),
        pstO->u32Count = stE.u32Count;
  return iRc;
}

static void bf__plug_free_env_cb(dm_io bf_tool_plugin_env_st *pstE)
{
  bf__rpc_plugin_env_st stR;
  memcpy(stR.apcEntries, pstE->apcEntries, sizeof(stR.apcEntries));
  stR.u32Count = pstE->u32Count;
  bf__rpc_plugin_free_env(&stR);
  memset(pstE, 0, sizeof(*pstE));
}

static bool_t bf__plug_resolve_wrap(dm_in const char *pcTik, dm_in const char *pcID,
                                    dm_out bf__rpc_plugin_proxy_target_st *pstO)
{
  bf_tool_plugin_proxy_target_st stT;
  if (NULL == pstO)
    return DM_FALSE;
  bf_biz_tool_plugin_set_runtime(g_stLocalRpc.acDataDir, g_stLocalRpc.stOpt.u16HttpPort);
  if (!(pcTik ? bf_biz_tool_plugin_resolve_ticket(pcTik, pcID, &stT)
              : bf_biz_tool_plugin_resolve_direct(pcID, &stT)))
    return DM_FALSE;
  memset(pstO, 0, sizeof(*pstO));
  bf_str_copy(pstO->acPluginID, sizeof(pstO->acPluginID), stT.acPluginID);
  bf_str_copy(pstO->acMode, sizeof(pstO->acMode), stT.acMode);
  bf_str_copy(pstO->acRootDir, sizeof(pstO->acRootDir), stT.acRootDir);
  bf_str_copy(pstO->acEntry, sizeof(pstO->acEntry), stT.acEntry);
  pstO->u16Port = stT.u16Port;
  bf_str_copy(pstO->acDaoToken, sizeof(pstO->acDaoToken), stT.acDaoToken);
  return dm_crypto_zero(&stT, sizeof(stT)), DM_TRUE;
}

void bf__rpc_plugin_init(void)
{
  bf_tool_plugin_opt_st stO = {g_stLocalRpc.acDataDir,     g_stLocalRpc.stOpt.u16HttpPort,
                               bf__plug_poll_sync,         bf__rpc_emit_err,
                               bf__rpc_plugin_resolve_exe, bf__plug_build_env_cb,
                               bf__plug_free_env_cb};
  g_bPlugPollArmed = DM_FALSE;
  bf_biz_tool_plugin_init(&stO);
}
void bf__rpc_plugin_reset_all(void)
{
  bf_biz_tool_plugin_reset_all();
}
void bf__rpc_plugin_fini(void)
{
  bf__rpc_plugin_http_fini(), bf_biz_tool_plugin_fini();
}
bool_t bf__rpc_plugin_resolve_exe(dm_in const char *pcCmd, dm_out char *pcOut, dm_in size_t uCap)
{
  return bf_biz_tool_plugin_resolve_exe(pcCmd, pcOut, uCap);
}
int bf__rpc_plugin_build_env(dm_in uint16 u16P, dm_out bf__rpc_plugin_env_st *pstO)
{
  bf_tool_plugin_env_st stT = {0};
  int iRc = pstO ? bf_biz_tool_plugin_build_env(u16P, &stT) : DM_INVALID;
  if (DM_OK == iRc)
    memcpy(pstO->apcEntries, stT.apcEntries, sizeof(pstO->apcEntries)),
        pstO->u32Count = stT.u32Count;
  return iRc;
}
void bf__rpc_plugin_free_env(dm_io bf__rpc_plugin_env_st *pstE)
{
  bf_tool_plugin_env_st stT;
  if (NULL == pstE)
    return;
  memcpy(stT.apcEntries, pstE->apcEntries, sizeof(stT.apcEntries));
  stT.u32Count = pstE->u32Count;
  bf_biz_tool_plugin_free_env(&stT);
  memset(pstE, 0, sizeof(*pstE));
}
bool_t bf__rpc_plugin_resolve_direct(dm_in const char *pcID,
                                     dm_out bf__rpc_plugin_proxy_target_st *pstO)
{
  return bf__plug_resolve_wrap(NULL, pcID, pstO);
}
bool_t bf__rpc_plugin_resolve_ticket(dm_in const char *pcTik, dm_in const char *pcID,
                                     dm_out bf__rpc_plugin_proxy_target_st *pstO)
{
  return bf__plug_resolve_wrap(pcTik, pcID, pstO);
}
int bf__rpc_dispatch_plugin(dm_in uint32 u32R, dm_in uint8 u8F, dm_in uint32 u32ID,
                            dm_in const char *pcReq, dm_in size_t uLen,
                            dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvU)
{
  int iE = DM_OK, iRc = DM_OK;
  dm_json_doc_t *pstD = bf__rpc_parse_json(pcReq, uLen, &iE);
  const dm_json_val_t *pstR = pstD ? dm_json_doc_root(pstD) : NULL;
  (void)u32R, (void)u8F;
  if (NULL == pstD)
    return bf__rpc_emit_err(pfDone, pvU, iE, "invalid json"), iE;
  bf_biz_tool_plugin_set_runtime(g_stLocalRpc.acDataDir, g_stLocalRpc.stOpt.u16HttpPort);
  if (BF_RPC_TOOL_PLUGIN_LIST == u32ID)
    iRc = bf_biz_tool_plugin_list(dm_json_bool(pstR, "/refresh", DM_FALSE), pfDone, pvU);
  else if (BF_RPC_TOOL_PLUGIN_ENABLE == u32ID)
    iRc = bf_biz_tool_plugin_enable(dm_json_str(pstR, "/plugin_id", dm_json_str(pstR, "/id", "")),
                                    dm_json_bool(pstR, "/enabled", DM_TRUE), pfDone, pvU);
  else
    iRc = bf_biz_tool_plugin_launch(dm_json_str(pstR, "/plugin_id", dm_json_str(pstR, "/id", "")),
                                    pfDone, pvU);
  return dm_json_doc_free(pstD), iRc;
}
