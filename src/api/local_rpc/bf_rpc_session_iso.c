/* BF-836 T3-B2b: 会话隔离屏障、6441..6444 账号编排与 7 阶段切换清理 */

#define DM_LOG_MOD "api.rpc.iso"

#include "api/agent_acp/bf_api_acp.h"
#include "bf_rpc_priv.h"
#include "biz/cluster/bf_biz_account_reg.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/push/bf_svc_push.h"
#include "svc/remote/bf_svc_remote.h"

#include <dm/crypto.h>

#include <stdio.h>
#include <string.h>

typedef int (*gate_acct_vault_keep_fn)(const char *, void *);
extern int gate_acct_vault_unlock_passphrase(const char *, uint32);
extern bool_t gate_acct_vault_is_unlocked(void);
extern int gate_acct_vault_add(const char *, const uint8[32], const char *, const char *);
extern int gate_acct_vault_activate(const char *, const char *, uint8[32], char *, size_t);
extern int gate_acct_vault_activate_or_provision(const char *, const char *);
extern int gate_acct_vault_begin_remove(const char *);
extern int gate_acct_vault_abort_remove(const char *);
extern int gate_acct_vault_finalize_remove(const char *, const char *);
extern int gate_acct_vault_reconcile_deleting_ex(gate_acct_vault_keep_fn, void *, uint32 *);
extern void gate_acct_vault_revoke_all_on_switch(const char *);
extern uint32 bf_api_mcp_drop_all_sessions(void);
extern void bf_biz_tool_reset_account_state(void);
extern void bf_chat_util_reset_state(void);

#define ISO_ROOT()                                                                                 \
  (('\0' != g_stLocalRpc.acRootDataDir[0]) ? g_stLocalRpc.acRootDataDir : g_stLocalRpc.acDataDir)

static uint64 g_u64IsoAuthEpochSeq = 1u;
static bool_t g_bIsoRebindSupported = DM_FALSE;
static bool_t g_bIsoRebindReq = DM_FALSE;
static bool_t g_bIsoSupExit42 = DM_FALSE;
static bool_t g_bIsoSwitchInFlight = DM_FALSE;

static void iso__bump_epoch(void)
{
  g_stLocalRpc.u64AuthEpoch++;
  if (g_stLocalRpc.u64AuthEpoch <= g_u64IsoAuthEpochSeq)
    g_stLocalRpc.u64AuthEpoch = g_u64IsoAuthEpochSeq + 1u;
  g_u64IsoAuthEpochSeq = g_stLocalRpc.u64AuthEpoch;
}

static bool_t iso__is_supervised(void)
{
  char acSup[16] = {0};
  size_t uSz = sizeof(acSup);
  (void)dm_os_getenv("BOTFLOW_SUPERVISED", acSup, &uSz);
  return ((0 == strcmp(acSup, "1")) || (NULL != g_stLocalRpc.pfAcctExitHook)) ? DM_TRUE : DM_FALSE;
}

static int iso__emit_busy(bf_api_rpc_done_cb pfDone, void *pvUser, uint32 uAct)
{
  bf_jbuf_st stB;
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "code", (int64)BF_CLUSTER_E_BOT_BUSY);
  bf__jbuf_kv_str(&stB, DM_TRUE, "name", "BF_CLUSTER_E_BOT_BUSY");
  bf__jbuf_kv_str(&stB, DM_TRUE, "message", "active turns running");
  bf__jbuf_kv_u64(&stB, DM_TRUE, "active_turn_count", (uint64)uAct);
  bf__jbuf_append_n(&stB, "}", 1u);
  bf__rpc_emit_jbuf(pfDone, pvUser, BF_CLUSTER_E_BOT_BUSY, &stB);
  return BF_CLUSTER_E_BOT_BUSY;
}

static uint32 iso__active_turn_count(void)
{
  int64 ai64T[16];
  return bf_acp_list_active_turns(ai64T, 16u, NULL) + (bf_cluster_rturn_has_active() ? 1u : 0u);
}

static int iso__fail(bf_api_rpc_done_cb pfD, void *pvU, int iRc, const char *pcM)
{
  bf__rpc_emit_err(pfD, pvU, iRc, pcM);
  return iRc;
}

#define iso__emit_close(b, f, u)                                                                   \
  (bf__jbuf_append_n((b), "}", 1u), bf__rpc_emit_jbuf((f), (u), DM_OK, (b)), DM_OK)

static const char *iso__effective_active_id(const bf_acct_reg_snapshot_st *pstS)
{
  if ((BF_ACCT_TXN_SWITCHING == pstS->eSwitchTxnState) && ('\0' != pstS->acPreviousAccountID[0]))
    return pstS->acPreviousAccountID;
  return pstS->acActiveAccountID;
}

static const bf_acct_reg_entry_st *iso__find_entry(const bf_acct_reg_snapshot_st *pstS,
                                                   const char *pcID)
{
  uint32 uI = 0u;
  for (uI = 0u; uI < pstS->u32AccountCount; uI++)
    if (0 == strcmp(pstS->astAccounts[uI].acAccountID, pcID))
      return &pstS->astAccounts[uI];
  return NULL;
}

static const bf_acct_reg_entry_st *iso__load_active(bf_acct_reg_snapshot_st *pstS)
{
  const char *pcRoot = ISO_ROOT();
  memset(pstS, 0, sizeof(*pstS));
  if ('\0' != pcRoot[0])
    (void)bf_acct_reg_load(pcRoot, pstS);
  return iso__find_entry(pstS, pstS->acActiveAccountID);
}

static void iso__append_tail_ex(bf_jbuf_st *pstB, const bf_acct_reg_snapshot_st *pstS, bool_t bErr,
                                const char *pcExtraPendingOpt)
{
  uint32 uI = 0u, uOut = 0u;
  bool_t bSawExtra = DM_FALSE;
  bf__jbuf_append(pstB, ",\"pending_cleanup_account_ids\":[");
  for (uI = 0u; uI < pstS->u32PendingCleanupCount; uI++)
  {
    if ((NULL != pcExtraPendingOpt) &&
        (0 == strcmp(pstS->aacPendingCleanupIDs[uI], pcExtraPendingOpt)))
      bSawExtra = DM_TRUE;
    if (uOut++ > 0u)
      bf__jbuf_append_n(pstB, ",", 1u);
    bf__jbuf_append_jstr(pstB, pstS->aacPendingCleanupIDs[uI]);
  }
  if ((NULL != pcExtraPendingOpt) && ('\0' != pcExtraPendingOpt[0]) && (DM_FALSE == bSawExtra))
  {
    if (uOut++ > 0u)
      bf__jbuf_append_n(pstB, ",", 1u);
    bf__jbuf_append_jstr(pstB, pcExtraPendingOpt);
  }
  bf__jbuf_append_n(pstB, "]", 1u);
  if (DM_FALSE == bErr)
    return;
  if (DM_FALSE == pstS->stLastSwitchErr.bHasError)
    bf__jbuf_append(pstB, ",\"last_switch_error\":null");
  else
  {
    const bf_acct_switch_err_st *pstE = &pstS->stLastSwitchErr;
    bf__jbuf_append(pstB, ",\"last_switch_error\":{");
    bf__jbuf_kv_str(pstB, DM_FALSE, "target_account_id", pstE->acTargetAccountID);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "error_code", (int64)pstE->i32ErrCode);
    bf__jbuf_kv_str(pstB, DM_TRUE, "stage", pstE->acStage);
    bf__jbuf_kv_str(pstB, DM_TRUE, "detail", pstE->acDetail);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "ts_ms", pstE->i64TsMs);
    bf__jbuf_append_n(pstB, "}", 1u);
  }
}

static void iso__append_tail(bf_jbuf_st *pstB, const bf_acct_reg_snapshot_st *pstS, bool_t bErr)
{
  iso__append_tail_ex(pstB, pstS, bErr, NULL);
}

static void iso__kick_ws(bool_t bExtOnly)
{
  static const char s_acKick[] =
      "{\"ok\":false,\"close_code\":4401,\"reason\":\"Account Switched\"}";
  uint32 uI = 0u;
  for (uI = 0u; uI < BF_RPC_WS_CONN_CAP; uI++)
  {
    bf__rpc_ws_conn_st stW = g_stLocalRpc.astWsConns[uI];
    bool_t bExt = (0u != (stW.u32Role & (DM_ROLE_MOBILE | DM_ROLE_PEER))) ? DM_TRUE : DM_FALSE;
    if ((DM_FALSE == stW.bUsed) || ((DM_TRUE == bExtOnly) && (DM_FALSE == bExt)) ||
        ((DM_FALSE == bExt) && (stW.u64AuthEpoch == g_stLocalRpc.u64AuthEpoch)))
      continue;
    bf__rpc_ws_mark_closing(stW.u64ConnID);
    bf__rpc_handle_ws_close(stW.u64ConnID);
    if (NULL != stW.pfSend)
      stW.pfSend(stW.u64ConnID, s_acKick, sizeof(s_acKick) - 1u, DM_TRUE, stW.pvSendUser);
    else
    {
      (void)bf__ws_send_checked("acct_kick_4401", stW.u64ConnID, s_acKick, sizeof(s_acKick) - 1u);
      (void)dm_link_close(stW.u64ConnID);
    }
  }
}

static void iso__teardown_barrier(const char *pcReason, uint32 u32DrainMs)
{
  g_bIsoSwitchInFlight = DM_TRUE;
  g_stLocalRpc.eAcctSwitchState = BF_RPC_ACCT_SWITCHING;
  iso__bump_epoch();
  iso__kick_ws(DM_TRUE);
  bf__rpc_conn_auth_clear_all();
  bf_svc_push_reset_account_session();
  bf__rpc_preview_proxy_reset_all();
  bf_cluster_sync_quiesce_for_switch();
  blob_peer_reset_all();
  bf_acp_switch_quiesce();
  (void)bf_acp_switch_drain_and_cancel(u32DrainMs);
  bf_acp_agy_probe_cache_reset();
  bf_acp_extradirs_reset_cache();
  gate_acct_vault_revoke_all_on_switch(pcReason);
  (void)bf_api_mcp_drop_all_sessions();
  bf_biz_tool_reset_account_state();
  (void)bf__rpc_browser_abort_all_pending();
  bf__rpc_peer_browser_abort_all();
  (void)bf_svc_remote_disconnect_all(pcReason);
  bf__rpc_voice_fini();
  bf__rpc_plugin_reset_all();
  bf_chat_util_reset_state();
  dm_crypto_zero(&g_stLocalRpc.stOutboundProxy, sizeof(g_stLocalRpc.stOutboundProxy));
  bf_cluster_cooldown_reset_all();
}

void bf__rpc_iso_on_logout(void)
{
  iso__bump_epoch();
  iso__kick_ws(DM_TRUE);
  bf__rpc_conn_auth_clear_all();
  bf_svc_push_reset_account_session();
  gate_acct_vault_revoke_all_on_switch("account_logout");
  (void)bf_api_mcp_drop_all_sessions();
  bf_biz_tool_reset_account_state();
  (void)bf__rpc_browser_abort_all_pending();
  bf__rpc_peer_browser_abort_all();
  bf__rpc_voice_fini();
  bf__rpc_plugin_reset_all();
  bf__rpc_preview_proxy_reset_all();
  bf_chat_util_reset_state();
  dm_crypto_zero(&g_stLocalRpc.stOutboundProxy, sizeof(g_stLocalRpc.stOutboundProxy));
  bf_cluster_cooldown_reset_all();
}

int bf__rpc_iso_mount_active_after_unlock(void)
{
  bf_acct_reg_snapshot_st stS;
  const char *pcRoot = ISO_ROOT();
  char acDir[BF_ACCT_PATH_CAP] = {0};
  int iRc = DM_OK;
  if (DM_FALSE == gate_acct_vault_is_unlocked())
    return BF_SEC_E_VAULT_LOCKED;
  iRc = gate_acct_vault_reconcile_deleting_ex(bf_acct_reg_vault_keep_cb, (void *)pcRoot, NULL);
  if (DM_OK != iRc)
    return iRc;
  if ('\0' == pcRoot[0])
    return DM_IO;
  memset(&stS, 0, sizeof(stS));
  iRc = bf_acct_reg_load(pcRoot, &stS);
  if (DM_OK != iRc)
    return (iRc < 0) ? iRc : DM_IO;
  if ('\0' == stS.acActiveAccountID[0])
    return DM_IO;
  if (DM_OK != bf_acct_reg_resolve_account_dir(pcRoot, stS.acActiveAccountID, acDir, sizeof(acDir)))
    bf_str_copy(acDir, sizeof(acDir), g_stLocalRpc.acDataDir);
  iRc = gate_acct_vault_activate_or_provision(stS.acActiveAccountID, acDir);
  if (DM_OK == iRc)
    (void)bf_cluster_account_vault_sync_on_unlock();
  return iRc;
}

void bf__rpc_session_iso_init(void)
{
  g_stLocalRpc.eAcctSwitchState =
      (DM_TRUE == g_bIsoSwitchInFlight) ? BF_RPC_ACCT_SWITCHING : BF_RPC_ACCT_READY;
  g_stLocalRpc.u64AuthEpoch = (g_u64IsoAuthEpochSeq > 0u) ? g_u64IsoAuthEpochSeq : 1u;
  g_u64IsoAuthEpochSeq = g_stLocalRpc.u64AuthEpoch;
}
void bf_rpc_session_set_rebind_supported(dm_in bool_t bSupported)
{
  g_bIsoRebindSupported = bSupported;
  if (DM_FALSE == bSupported)
    g_bIsoRebindReq = DM_FALSE;
}
bool_t bf_rpc_session_take_rebind_req(void)
{
  bool_t bReq = g_bIsoRebindReq;
  g_bIsoRebindReq = DM_FALSE;
  return bReq;
}
bool_t bf_rpc_session_take_sup_exit42(void)
{
  bool_t bEx = g_bIsoSupExit42;
  g_bIsoSupExit42 = DM_FALSE;
  return bEx;
}
bool_t bf__rpc_session_is_switching(void)
{
  return ((BF_RPC_ACCT_SWITCHING == g_stLocalRpc.eAcctSwitchState) ||
          (DM_TRUE == g_bIsoSwitchInFlight))
             ? DM_TRUE
             : DM_FALSE;
}
uint64 bf__rpc_session_auth_epoch(void)
{
  uint64 u64E = (g_stLocalRpc.u64AuthEpoch > g_u64IsoAuthEpochSeq) ? g_stLocalRpc.u64AuthEpoch
                                                                   : g_u64IsoAuthEpochSeq;
  return (u64E > 0u) ? u64E : 1u;
}
bool_t bf__rpc_session_stream_fenced(dm_in uint64 u64StartEpoch, dm_out int *piErrCodeOut,
                                     dm_out const char **ppcMsgOut)
{
  if ((DM_TRUE == bf__rpc_session_is_switching()) ||
      ((u64StartEpoch > 0u) && (bf__rpc_session_auth_epoch() != u64StartEpoch)))
  {
    if (NULL != piErrCodeOut)
      *piErrCodeOut = BF_SEC_E_ACCOUNT_SWITCHING;
    if (NULL != ppcMsgOut)
      *ppcMsgOut = "account switching in progress";
    return DM_TRUE;
  }
  if (DM_FALSE == g_stLocalRpc.bInited)
  {
    if (NULL != piErrCodeOut)
      *piErrCodeOut = DM_LINK_ERR_STATE;
    if (NULL != ppcMsgOut)
      *ppcMsgOut = "rpc server not initialized";
    return DM_TRUE;
  }
  return DM_FALSE;
}
void bf_rpc_session_set_root_dir(const char *pcRoot)
{
  if ((NULL != pcRoot) && ('\0' != pcRoot[0]))
    bf_str_copy(g_stLocalRpc.acRootDataDir, sizeof(g_stLocalRpc.acRootDataDir), pcRoot);
}
void bf_rpc_session_set_exit_hook(bf_rpc_acct_exit_cb pfHook, void *pvUser)
{
  g_stLocalRpc.pfAcctExitHook = pfHook;
  g_stLocalRpc.pvAcctExitUser = pvUser;
}
void bf_rpc_session_set_switch_state(dm_in bool_t bSw)
{
  g_bIsoSwitchInFlight = bSw;
  g_stLocalRpc.eAcctSwitchState = (DM_TRUE == bSw) ? BF_RPC_ACCT_SWITCHING : BF_RPC_ACCT_READY;
}

int bf__rpc_iso_account_list(uint32 u32Role, bf_api_rpc_done_cb pfDone, void *pvUser)
{
  bf_acct_reg_snapshot_st stS;
  const char *pcEffAct = NULL, *pcPending = "";
  const bf_acct_reg_entry_st *pstAct = NULL;
  bool_t bTxSw = DM_FALSE;
  bf_jbuf_st stB;
  uint32 uI = 0u, uOut = 0u;
  (void)iso__load_active(&stS);
  bTxSw = (bf__rpc_session_is_switching() || (BF_ACCT_TXN_SWITCHING == stS.eSwitchTxnState))
              ? DM_TRUE
              : DM_FALSE;
  pcEffAct = iso__effective_active_id(&stS);
  pstAct = iso__find_entry(&stS, pcEffAct);
  if ((DM_TRUE == bTxSw) && (BF_ACCT_TXN_SWITCHING == stS.eSwitchTxnState))
    pcPending = stS.acActiveAccountID;
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append_n(&stB, "{", 1u);
  bf__jbuf_kv_str(&stB, DM_FALSE, "active_account_id", pcEffAct);
  bf__jbuf_kv_str(&stB, DM_TRUE, "active_account_name", pstAct ? pstAct->acAccountName : "");
  bf__jbuf_kv_bool(&stB, DM_TRUE, "enrolled", pstAct ? pstAct->bEnrolled : DM_FALSE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "locked", !gate_acct_vault_is_unlocked());
  bf__jbuf_kv_bool(&stB, DM_TRUE, "switching", bTxSw);
  bf__jbuf_kv_str(&stB, DM_TRUE, "pending_target_account_id", pcPending);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "auth_epoch", bf__rpc_session_auth_epoch());
  bf__jbuf_append(&stB, ",\"accounts\":[");
  for (uI = 0u; uI < stS.u32AccountCount; uI++)
  {
    const bf_acct_reg_entry_st *pstE = &stS.astAccounts[uI];
    bool_t bAct = (0 == strcmp(pstE->acAccountID, pcEffAct)) ? DM_TRUE : DM_FALSE;
    if ((0u != (u32Role & DM_ROLE_MOBILE)) && (DM_FALSE == bAct))
      continue;
    bf__jbuf_append(&stB, (uOut++ > 0u) ? ",{" : "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "account_id", pstE->acAccountID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "account_name", pstE->acAccountName);
    bf__jbuf_kv_str(&stB, DM_TRUE, "avatar_summary", pstE->acAvatarSummary);
    bf__jbuf_kv_str(&stB, DM_TRUE, "group_tag_prefix", pstE->acGroupTagPrefix);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "enrolled", pstE->bEnrolled);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "active", bAct);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "last_active_ms", pstE->i64LastActiveMs);
    bf__jbuf_kv_str(&stB, DM_TRUE, "state",
                    pstE->eState == BF_ACCT_ST_DELETING ? "DELETING" : "ACTIVE");
    bf__jbuf_append_n(&stB, "}", 1u);
  }
  bf__jbuf_append_n(&stB, "]", 1u);
  iso__append_tail(&stB, &stS, DM_TRUE);
  return iso__emit_close(&stB, pfDone, pvUser);
}

int bf__rpc_iso_account_add(const dm_json_val_t *pstR, bf_api_rpc_done_cb pfDone, void *pvUser)
{
  const char *pcName = dm_json_str(pstR, "/account_name", "");
  const char *pcPass = dm_json_str(pstR, "/passphrase", "");
  const char *pcRef = dm_json_str(pstR, "/refresh_key", "");
  const char *pcRoot = ISO_ROOT();
  uint8 au8Grp[32];
  char acPfx[12];
  bf_acct_reg_entry_st stEnt;
  bf_jbuf_st stB;
  int iRc = DM_OK;
  if (('\0' == pcRoot[0]) || ('\0' == pcName[0]))
    return iso__fail(pfDone, pvUser, DM_INVALID, "account_name required");
  if (DM_FALSE == gate_acct_vault_is_unlocked())
    return iso__fail(pfDone, pvUser, BF_SEC_E_VAULT_LOCKED, "vault locked");
  memset(&stEnt, 0, sizeof(stEnt));
  iRc = dm_crypto_random(au8Grp, sizeof(au8Grp));
  (void)snprintf(acPfx, sizeof(acPfx), "%02x%02x%02x%02x", au8Grp[0], au8Grp[1], au8Grp[2],
                 au8Grp[3]);
  if (DM_OK == iRc)
    iRc = bf_acct_reg_create(pcRoot, pcName, acPfx, '\0' != pcPass[0], &stEnt);
  if (DM_OK == iRc)
    iRc = gate_acct_vault_add(stEnt.acAccountID, au8Grp, pcRef[0] ? pcRef : NULL,
                              pcPass[0] ? pcPass : NULL);
  dm_crypto_zero(au8Grp, sizeof(au8Grp));
  if (DM_OK != iRc)
    return iso__fail(pfDone, pvUser, iRc, "account add failed");
  bf__jbuf_init(&stB, 192u);
  bf__jbuf_append(&stB, "{\"ok\":true");
  bf__jbuf_kv_str(&stB, DM_TRUE, "account_id", stEnt.acAccountID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "group_tag_prefix", stEnt.acGroupTagPrefix);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "switched", DM_FALSE);
  return iso__emit_close(&stB, pfDone, pvUser);
}

static bool_t iso__mode_valid(const char *pcM)
{
  return ((NULL != pcM) && ((0 == strcmp(pcM, "drain")) || (0 == strcmp(pcM, "reject")) ||
                            (0 == strcmp(pcM, "force")) || (0 == strcmp(pcM, "stop_now")) ||
                            (0 == strcmp(pcM, "cancel"))))
             ? DM_TRUE
             : DM_FALSE;
}

int bf__rpc_iso_account_switch(const dm_json_val_t *pstR, bf_api_rpc_done_cb pfDone, void *pvUser)
{
  const char *pcTgt = dm_json_str(pstR, "/target_account_id", "");
  const char *pcMode = dm_json_str(pstR, "/mode", "drain");
  const char *pcPass = dm_json_str(pstR, "/passphrase", "");
  const char *pcRoot = ISO_ROOT();
  char acFrom[BF_ACCT_ID_CAP] = {0}, acDir[BF_ACCT_PATH_CAP] = {0};
  uint32 uAct = 0u;
  bool_t bSup = DM_FALSE, bRebind = DM_FALSE;
  bf_jbuf_st stB;
  int iRc = DM_OK;
  if (('\0' == pcRoot[0]) || (DM_FALSE == bf_acct_id_valid(pcTgt)))
    return iso__fail(pfDone, pvUser, DM_INVALID, "valid target_account_id required");
  if (DM_FALSE == iso__mode_valid(pcMode))
    return iso__fail(pfDone, pvUser, DM_INVALID, "invalid switch mode");
  uAct = iso__active_turn_count();
  if ((0 == strcmp(pcMode, "reject")) && (uAct > 0u))
    return iso__emit_busy(pfDone, pvUser, uAct);
  if ((DM_FALSE == gate_acct_vault_is_unlocked()) && ('\0' != pcPass[0]))
    (void)gate_acct_vault_unlock_passphrase(pcPass, 0u);
  if (DM_OK != (iRc = bf_acct_reg_prepare_switch(pcRoot, pcTgt, acFrom, sizeof(acFrom))))
    return iso__fail(pfDone, pvUser, iRc, "prepare switch failed");
  iso__teardown_barrier("account_switch", (0 == strcmp(pcMode, "drain")) ? 3000u : 0u);
  bSup = iso__is_supervised();
  bRebind = ((DM_FALSE == bSup) && (DM_TRUE == g_bIsoRebindSupported) &&
             (NULL != g_stLocalRpc.stOpt.pfOnShutdown))
                ? DM_TRUE
                : DM_FALSE;
  if ((DM_FALSE == bSup) && (DM_FALSE == bRebind))
  {
    (void)bf_acct_reg_resolve_account_dir(pcRoot, pcTgt, acDir, sizeof(acDir));
    iRc = gate_acct_vault_activate(pcTgt, acDir, NULL, NULL, 0u);
    if (DM_OK == iRc)
      iRc = bf_acct_reg_commit_switch(pcRoot);
    else
      (void)bf_acct_reg_rollback_switch(pcRoot, iRc, "vault_activate", "activate failed", NULL, 0u);
    bf_rpc_session_set_switch_state(DM_FALSE);
    iso__bump_epoch();
    bf_acp_switch_resume();
    if (DM_OK != iRc)
      return iso__fail(pfDone, pvUser, iRc, "switch rolled back");
  }
  else if (DM_TRUE == bRebind)
    g_bIsoRebindReq = DM_TRUE;
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{\"ok\":true");
  bf__jbuf_kv_str(&stB, DM_TRUE, "from_account_id", acFrom);
  bf__jbuf_kv_str(&stB, DM_TRUE, "to_account_id", pcTgt);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "auth_epoch", bf__rpc_session_auth_epoch());
  bf__jbuf_kv_str(&stB, DM_TRUE, "state",
                  bSup ? "restarting" : (bRebind ? "rebinding" : "committed"));
  bf__jbuf_kv_bool(&stB, DM_TRUE, "restart_required", bSup);
  (void)iso__emit_close(&stB, pfDone, pvUser);
  iso__kick_ws(DM_FALSE);
  if ((DM_TRUE == bSup) && (NULL != g_stLocalRpc.pfAcctExitHook))
    g_stLocalRpc.pfAcctExitHook(BF_CLI_EXIT_ACCOUNT_SWITCH, g_stLocalRpc.pvAcctExitUser);
  else if (((DM_TRUE == bSup) || (DM_TRUE == bRebind)) && (NULL != g_stLocalRpc.stOpt.pfOnShutdown))
  {
    if (DM_TRUE == bSup)
      g_bIsoSupExit42 = DM_TRUE;
    g_stLocalRpc.stOpt.pfOnShutdown(g_stLocalRpc.stOpt.pvShutdownUser);
  }
  return DM_OK;
}

int bf__rpc_iso_account_remove(const dm_json_val_t *pstR, bf_api_rpc_done_cb pfDone, void *pvUser)
{
  const char *pcAct = dm_json_str(pstR, "/action", "");
  const char *pcAcct = dm_json_str(pstR, "/account_id", "");
  const char *pcConf = dm_json_str(pstR, "/confirm_account_name", "");
  const char *pcMode = dm_json_str(pstR, "/mode", "force");
  const char *pcFb = dm_json_str(pstR, "/fallback_account_id", "");
  const char *pcRoot = ISO_ROOT();
  char acDir[BF_ACCT_PATH_CAP] = {0};
  bf_acct_reg_snapshot_st stS;
  bf_jbuf_st stB;
  bool_t bWasActive = DM_FALSE, bAlreadyDel = DM_FALSE, bHasVaultRec = DM_FALSE;
  bool_t bSup = DM_FALSE, bRebind = DM_FALSE;
  int iRc = DM_OK;
  if (('\0' == pcRoot[0]) || (DM_FALSE == bf_acct_id_valid(pcAcct)))
    return iso__fail(pfDone, pvUser, DM_INVALID, "valid account_id required");
  if (0 == strcmp(pcAct, "ack_cleanup"))
  {
    if (DM_OK != (iRc = bf_acct_reg_ack_cleanup(pcRoot, pcAcct)))
      return iso__fail(pfDone, pvUser, iRc, "ack cleanup failed");
    (void)iso__load_active(&stS);
    bf__jbuf_init(&stB, 256u);
    bf__jbuf_append(&stB, "{\"ok\":true");
    bf__jbuf_kv_str(&stB, DM_TRUE, "account_id", pcAcct);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "auth_epoch", bf__rpc_session_auth_epoch());
    iso__append_tail(&stB, &stS, DM_FALSE);
    return iso__emit_close(&stB, pfDone, pvUser);
  }
  if (DM_FALSE == iso__mode_valid(pcMode))
    return iso__fail(pfDone, pvUser, DM_INVALID, "invalid remove mode");
  if (DM_OK != (iRc = bf_acct_reg_load(pcRoot, &stS)))
    return iso__fail(pfDone, pvUser, iRc, "account registry load failed");
  {
    const bf_acct_reg_entry_st *pstT = NULL, *pstFbE = NULL;
    uint32 uI = 0u;
    for (uI = 0u; uI < stS.u32AccountCount; uI++)
    {
      if (0 == strcmp(stS.astAccounts[uI].acAccountID, pcAcct))
        pstT = &stS.astAccounts[uI];
      if (('\0' != pcFb[0]) && (0 == strcmp(stS.astAccounts[uI].acAccountID, pcFb)))
        pstFbE = &stS.astAccounts[uI];
    }
    if (NULL == pstT)
      return iso__fail(pfDone, pvUser, DM_NOT_FOUND, "account not found");
    if (('\0' != pstT->acAccountName[0]) && (0 != strcmp(pstT->acAccountName, pcConf)))
      return iso__fail(pfDone, pvUser, DM_PERM, "confirm_account_name mismatch");
    if ('\0' != pcFb[0])
    {
      if ((DM_FALSE == bf_acct_id_valid(pcFb)) || (0 == strcmp(pcFb, pcAcct)))
        return iso__fail(pfDone, pvUser, DM_INVALID, "invalid fallback_account_id");
      if ((NULL == pstFbE) || (BF_ACCT_ST_ACTIVE != pstFbE->eState))
        return iso__fail(pfDone, pvUser, DM_NOT_FOUND, "fallback account not found");
    }
    bWasActive = (0 == strcmp(stS.acActiveAccountID, pcAcct)) ? DM_TRUE : DM_FALSE;
    bAlreadyDel = (BF_ACCT_ST_DELETING == pstT->eState) ? DM_TRUE : DM_FALSE;
    if ((DM_TRUE == bWasActive) && (0 == strcmp(pcMode, "reject")))
    {
      uint32 uAct = iso__active_turn_count();
      if (uAct > 0u)
        return iso__emit_busy(pfDone, pvUser, uAct);
    }
  }
  if (DM_FALSE == gate_acct_vault_is_unlocked())
    return iso__fail(pfDone, pvUser, BF_SEC_E_VAULT_LOCKED, "vault locked");
  (void)bf_acct_reg_resolve_account_dir(pcRoot, pcAcct, acDir, sizeof(acDir));
  iRc = gate_acct_vault_begin_remove(pcAcct);
  if (DM_OK == iRc)
    bHasVaultRec = DM_TRUE;
  else if (DM_NOT_FOUND != iRc)
    return iso__fail(pfDone, pvUser, iRc, "account vault remove failed");
  iRc = ('\0' != pcFb[0]) ? bf_acct_reg_mark_deleting_ex(pcRoot, pcAcct, pcConf, pcFb)
                          : bf_acct_reg_mark_deleting(pcRoot, pcAcct, pcConf);
  if (DM_OK != iRc)
  {
    if ((DM_TRUE == bHasVaultRec) && (DM_FALSE == bAlreadyDel))
      (void)gate_acct_vault_abort_remove(pcAcct);
    return iso__fail(pfDone, pvUser, iRc, "account mark deleting failed");
  }
  if ((DM_TRUE == bHasVaultRec) &&
      (DM_OK != (iRc = gate_acct_vault_finalize_remove(pcAcct, acDir))))
    return iso__fail(pfDone, pvUser, iRc, "account vault remove failed");
  if (DM_FALSE == bWasActive)
  {
    if (DM_OK != (iRc = bf_acct_reg_execute_deleting_wipe(pcRoot, pcAcct)))
      return iso__fail(pfDone, pvUser, iRc, "account remove failed");
    (void)iso__load_active(&stS);
    bf__jbuf_init(&stB, 256u);
    bf__jbuf_append(&stB, "{\"ok\":true");
    bf__jbuf_kv_str(&stB, DM_TRUE, "account_id", pcAcct);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "auth_epoch", bf__rpc_session_auth_epoch());
    bf__jbuf_kv_bool(&stB, DM_TRUE, "restart_required", DM_FALSE);
    iso__append_tail(&stB, &stS, DM_FALSE);
    return iso__emit_close(&stB, pfDone, pvUser);
  }
  iso__teardown_barrier("account_remove", (0 == strcmp(pcMode, "drain")) ? 3000u : 0u);
  bSup = iso__is_supervised();
  bRebind = ((DM_FALSE == bSup) && (DM_TRUE == g_bIsoRebindSupported) &&
             (NULL != g_stLocalRpc.stOpt.pfOnShutdown))
                ? DM_TRUE
                : DM_FALSE;
  if ((DM_FALSE == bSup) && (DM_FALSE == bRebind))
  {
    iRc = bf_acct_reg_execute_deleting_wipe(pcRoot, pcAcct);
    bf_rpc_session_set_switch_state(DM_FALSE);
    bf_acp_switch_resume();
    if (DM_OK != iRc)
      return iso__fail(pfDone, pvUser, iRc, "account remove failed");
  }
  else if (DM_TRUE == bRebind)
    g_bIsoRebindReq = DM_TRUE;
  (void)iso__load_active(&stS);
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{\"ok\":true");
  bf__jbuf_kv_str(&stB, DM_TRUE, "account_id", pcAcct);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "auth_epoch", bf__rpc_session_auth_epoch());
  bf__jbuf_kv_str(&stB, DM_TRUE, "state",
                  bSup ? "restarting" : (bRebind ? "rebinding" : "committed"));
  bf__jbuf_kv_bool(&stB, DM_TRUE, "restart_required", bSup);
  iso__append_tail_ex(&stB, &stS, DM_FALSE, pcAcct);
  (void)iso__emit_close(&stB, pfDone, pvUser);
  iso__kick_ws(DM_FALSE);
  if ((DM_TRUE == bSup) && (NULL != g_stLocalRpc.pfAcctExitHook))
    g_stLocalRpc.pfAcctExitHook(BF_CLI_EXIT_ACCOUNT_SWITCH, g_stLocalRpc.pvAcctExitUser);
  else if (((DM_TRUE == bSup) || (DM_TRUE == bRebind)) && (NULL != g_stLocalRpc.stOpt.pfOnShutdown))
  {
    if (DM_TRUE == bSup)
      g_bIsoSupExit42 = DM_TRUE;
    g_stLocalRpc.stOpt.pfOnShutdown(g_stLocalRpc.stOpt.pvShutdownUser);
  }
  return DM_OK;
}

void bf__rpc_append_acct_fields(bf_jbuf_st *pstB, bool_t bFull)
{
  bf_acct_reg_snapshot_st stS;
  const char *pcEffAct = NULL;
  const bf_acct_reg_entry_st *pstAct = NULL;
  (void)iso__load_active(&stS);
  pcEffAct = iso__effective_active_id(&stS);
  pstAct = iso__find_entry(&stS, pcEffAct);
  bf__jbuf_kv_str(pstB, DM_TRUE, "account_id", pcEffAct);
  bf__jbuf_kv_str(pstB, DM_TRUE, "group_tag_prefix", pstAct ? pstAct->acGroupTagPrefix : "");
  if (DM_FALSE == bFull)
    return;
  bf__jbuf_kv_u64(pstB, DM_TRUE, "account_count", stS.u32AccountCount);
  bf__jbuf_kv_u64(pstB, DM_TRUE, "auth_epoch", bf__rpc_session_auth_epoch());
  bf__jbuf_kv_bool(pstB, DM_TRUE, "locked", !gate_acct_vault_is_unlocked());
  iso__append_tail(pstB, &stS, DM_TRUE);
}

int bf__rpc_dispatch_account_sens(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                                  dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                  dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  int iRc = DM_LINK_ERR_NOT_FOUND;
  dm_json_doc_t *pstDoc = NULL;

  if (0u != (u32Role & DM_ROLE_MOBILE))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "mobile role forbidden for account mutation");
    return DM_PERM;
  }
  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "sensitive flag required");
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  pstDoc = dm_json_read_sensitive((NULL != pcReqJson && uReqLen > 0u) ? pcReqJson : "{}",
                                  (NULL != pcReqJson && uReqLen > 0u) ? uReqLen : 2u, 8192u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  if (BF_RPC_DEV_ACCOUNT_ADD == u32LinkID)
    iRc = bf__rpc_iso_account_add(dm_json_doc_root(pstDoc), pfDone, pvUser);
  else if (BF_RPC_DEV_ACCOUNT_SWITCH == u32LinkID)
    iRc = bf__rpc_iso_account_switch(dm_json_doc_root(pstDoc), pfDone, pvUser);
  else if (BF_RPC_DEV_ACCOUNT_REMOVE == u32LinkID)
    iRc = bf__rpc_iso_account_remove(dm_json_doc_root(pstDoc), pfDone, pvUser);
  else
    bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, NULL);
  dm_json_doc_free(pstDoc);
  return iRc;
}
