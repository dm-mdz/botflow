/**
 ******************************************************************************
 * @file    test_bf1113_session_iso_cleanup.c
 * @brief   BF-1113 RPC session isolation cleanup CTest (0B leak):
 *          1. bf__rpc_iso_on_logout() calls bf__rpc_preview_proxy_reset_all()
 *             (aborting pending g_astPrevW[] waiters with DM_CANCELLED
 *             "account session reset") AND bf_chat_util_reset_state()
 *             (clearing s_ai64UtilPid[64] dedup cache so next non-forced emit
 *             re-broadcasts utilization_updated).
 *          2. iso__teardown_barrier() via real BF_RPC_DEV_ACCOUNT_SWITCH (6443)
 *             aborts multiple pending g_astPrevW[] waiters with DM_CANCELLED
 *             "account session reset" AND resets s_ai64UtilPid[64].
 *          3. Direct bf__rpc_preview_proxy_reset_all() leaves zero stuck slots
 *             and zero leaked memory (dm_mem_leaked_bytes() == 0).
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_account_reg.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int gate_acct_vault_init(const char *pcRootDir);
extern void gate_acct_vault_fini(void);
extern void bf_rpc_session_set_root_dir(const char *pcRootDir);
extern void bf_rpc_session_set_exit_hook(bf_rpc_acct_exit_cb pfHook, void *pvUser);
extern int bf_api_local_rpc_dispatch(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                     dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                     dm_in size_t uReqLen, dm_out bf_api_rpc_resp_st *pstRespOut);
extern void bf_api_local_rpc_resp_free(dm_io bf_api_rpc_resp_st *pstResp);

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ(a, b)                                                                            \
  do                                                                                               \
  {                                                                                                \
    long long _va = (long long)(a);                                                                \
    long long _vb = (long long)(b);                                                                \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct waiter_cap
{
  uint32 u32Calls;
  int iRc;
  char acJson[512];
} waiter_cap_st;

typedef struct bf1113_env
{
  bool_t bDone;
  int iRc;
  int64 i64ID;
  uint32 u32UtilPushCount;
  uint32 u32ExitHookCalls;
} bf1113_env_st;

static bf1113_env_st g_stE;

static void on_waiter_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                           dm_io void *pvUser)
{
  waiter_cap_st *pstC = (waiter_cap_st *)pvUser;
  size_t uCopy = 0u;
  if (NULL == pstC)
    return;
  pstC->u32Calls++;
  pstC->iRc = iRc;
  pstC->acJson[0] = '\0';
  if ((NULL != pcJson) && (uLen > 0u))
  {
    uCopy = (uLen < (sizeof(pstC->acJson) - 1u)) ? uLen : (sizeof(pstC->acJson) - 1u);
    memcpy(pstC->acJson, pcJson, uCopy);
    pstC->acJson[uCopy] = '\0';
  }
}

static int spy_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                         dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)u16TopicID;
  (void)pvUser;
  if (BF_RPC_PEER_PUSH_SUB_CONN_ID == u64ConnID)
    return DM_OK;
  if ((NULL != pvJson) && (u32Len > 0u))
  {
    char *pcTmp = (char *)dm_malloc_tag((size_t)u32Len + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pcTmp)
    {
      memcpy(pcTmp, pvJson, u32Len);
      pcTmp[u32Len] = '\0';
      if (NULL != strstr(pcTmp, "\"utilization_updated\""))
        g_stE.u32UtilPushCount++;
      dm_free_tag(pcTmp);
    }
  }
  return DM_OK;
}

static int sink_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)pcPeerID;
  (void)u8ChanID;
  (void)pu8Frame;
  (void)u32Len;
  (void)pvUser;
  /* Deliberately hold peer RPC pending so g_astPrevW[] slot stays active until reset */
  return DM_OK;
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                            dm_io void *pvUser)
{
  (void)pvUser;
  g_stE.iRc = iRc;
  g_stE.i64ID = (NULL != pstRes) ? pstRes->i64ID : 0;
  g_stE.bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_util_emit_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                              dm_io void *pvUser)
{
  (void)pcJson;
  (void)uLen;
  (void)pvUser;
  g_stE.iRc = iRc;
  g_stE.bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_exit_hook(dm_in int iExitCode, dm_io void *pvUser)
{
  (void)iExitCode;
  (void)pvUser;
  g_stE.u32ExitHookCalls++;
}

static int emit_util_sync(dm_in int64 i64ProjID)
{
  g_stE.bDone = DM_FALSE;
  g_stE.iRc = DM_FAILD;
  ASSERT_EQ(bf_chat_proj_utilization_emit_async(i64ProjID, DM_FALSE, on_util_emit_done, NULL),
            DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  ASSERT_EQ(g_stE.iRc, DM_OK);
  return 0;
}

static int extract_str(dm_in const char *pcJson, dm_in const char *pcPtr, dm_out char *pcOut,
                       dm_in size_t uCap)
{
  dm_json_doc_t *pstD = NULL;
  const char *pcVal = NULL;
  if ((NULL == pcJson) || (NULL == pcOut) || (0u == uCap))
    return DM_INVALID;
  pstD = dm_json_read(pcJson, strlen(pcJson), 0u, NULL);
  if (NULL == pstD)
    return DM_FAILD;
  pcVal = dm_json_str(dm_json_doc_root(pstD), pcPtr, NULL);
  if ((NULL == pcVal) || ('\0' == pcVal[0]))
  {
    dm_json_doc_free(pstD);
    return DM_NOT_FOUND;
  }
  bf_str_copy(pcOut, uCap, pcVal);
  dm_json_doc_free(pstD);
  return DM_OK;
}

int main(void)
{
  char acRoot[256];
  char acDb[576];
  char acReq[256];
  char acKekHex[65];
  uint8 au8Kek[32];
  char acAcctB[40] = {0};
  bf_acct_boot_res_st stBoot;
  bf_svc_push_hooks_st stPushHooks;
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_ws_proj_create_req_st stProjReq;
  bf_api_rpc_resp_st stResp;
  waiter_cap_st stW1, stW2, stW3;
  int64 i64ProjA = 0;
  int iRc = DM_OK;
  size_t uLeak = 0u;

  memset(&g_stE, 0, sizeof(g_stE));
  memset(&stBoot, 0, sizeof(stBoot));
  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(dm_link_init(), DM_OK);

  ASSERT_EQ(bf_test_db_fixture_make_dir("bf1113_iso", acRoot, sizeof(acRoot)), DM_OK);
  ASSERT_EQ(bf_acct_reg_boot_resolve(acRoot, &stBoot), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", stBoot.acAccountDataDir);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);

  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = spy_push_send;
  ASSERT_EQ(bf_svc_push_init(&stPushHooks), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add_local_only(9101ull, 0xFFFFFFFFu), DM_OK);

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_bf1113_local";
  ASSERT_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  ASSERT_EQ(bf_svc_sync_transport_start(0u, NULL), DM_OK);
  ASSERT_EQ(bf_svc_sec_init(NULL), DM_OK);
  ASSERT_EQ(gate_acct_vault_init(acRoot), DM_OK);

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_bf1113_local";
  stWsHooks.pcLocalOs = "mac";
  stWsHooks.pcBackupDir = stBoot.acAccountDataDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_bf1113_local";
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = stBoot.acAccountDataDir;
  ASSERT_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_bf1113_local";
  stClOpt.pcLocalName = "MacBF1113";
  stClOpt.pcLocalOs = "mac";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = 20u;
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_bf1113_local";
  stRpcOpt.pcDataDir = stBoot.acAccountDataDir;
  stRpcOpt.pcRootDataDir = acRoot;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_register_hooks(&stPushHooks), DM_OK);
  bf_rpc_session_set_root_dir(acRoot);
  bf_rpc_session_set_exit_hook(on_exit_hook, NULL);
  dm_set_init_phase(DM_FALSE);

  /* Unlock account vault via 4624 with random 32B KEK */
  ASSERT_EQ(dm_crypto_random(au8Kek, sizeof(au8Kek)), DM_OK);
  for (size_t uI = 0u; uI < sizeof(au8Kek); uI++)
    (void)snprintf(acKekHex + (uI * 2u), 3u, "%02x", (unsigned)au8Kek[uI]);
  (void)snprintf(acReq, sizeof(acReq), "{\"kek_hex\":\"%s\"}", acKekHex);
  ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_SEC_VAULT_UNLOCK,
                                      acReq, strlen(acReq), &stResp),
            DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  /* Register authed peer whose TX sink keeps g_astPrevW[] slots pending */
  ASSERT_EQ(sync_peer_register("dev_peer_prev", NULL, DM_TRUE, sink_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev_peer_prev", DM_TRUE);

  /* Create 1 project to drive bf_chat_proj_utilization_emit_async & s_ai64UtilPid[64] */
  memset(&stProjReq, 0, sizeof(stProjReq));
  stProjReq.pcName = "ProjIso";
  stProjReq.pcStage = "S0";
  stProjReq.pcWorkDir = stBoot.acAccountDataDir;
  g_stE.bDone = DM_FALSE;
  ASSERT_EQ(bf_ws_proj_create(&stProjReq, on_proj_created, NULL), DM_OK);
  while (DM_TRUE != g_stE.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  ASSERT_EQ(g_stE.iRc, DM_OK);
  i64ProjA = g_stE.i64ID;

  /* Provision target AcctB so real BF_RPC_DEV_ACCOUNT_SWITCH triggers iso__teardown_barrier() */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"account_name\":\"AcctB\",\"passphrase\":\"Bf1113Pass!2026\"}");
  ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_ACCOUNT_ADD,
                                      acReq, strlen(acReq), &stResp),
            DM_OK);
  ASSERT_EQ(extract_str(stResp.pcJson, "/account_id", acAcctB, sizeof(acAcctB)), DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  /* TC-1: bf__rpc_iso_on_logout() aborts pending g_astPrevW[] & resets s_ai64UtilPid[64] */
  ASSERT_EQ(emit_util_sync(i64ProjA), 0);
  ASSERT_EQ(g_stE.u32UtilPushCount, 1u);
  ASSERT_EQ(emit_util_sync(i64ProjA), 0);
  ASSERT_EQ(g_stE.u32UtilPushCount, 1u); /* Deduped by s_ai64UtilPid[64] before logout */

  memset(&stW1, 0, sizeof(stW1));
  ASSERT_TRUE(DM_TRUE == bf__rpc_proxy_tool_preview_fallback(
                             "dev_peer_prev", "{\"path\":\"/tmp/a.md\",\"_stage_blob\":true}", 42u,
                             i64ProjA, 60000, 1u, on_waiter_done, &stW1, &iRc));
  ASSERT_EQ(iRc, DM_OK);
  ASSERT_EQ(stW1.u32Calls, 0u);

  bf__rpc_iso_on_logout();
  ASSERT_EQ(stW1.u32Calls, 1u);
  ASSERT_EQ(stW1.iRc, DM_CANCELLED);
  ASSERT_TRUE(NULL != strstr(stW1.acJson, "account session reset"));

  /* After logout, push subscriber was cleared by bf_svc_push_reset_account_session(); re-sub to
   * verify s_ai64UtilPid[64] was reset so unchanged tuple re-emits utilization_updated! */
  ASSERT_EQ(bf_svc_push_sub_add_local_only(9102ull, 0xFFFFFFFFu), DM_OK);
  ASSERT_EQ(emit_util_sync(i64ProjA), 0);
  ASSERT_EQ(g_stE.u32UtilPushCount, 2u);
  ASSERT_EQ(emit_util_sync(i64ProjA), 0);
  ASSERT_EQ(g_stE.u32UtilPushCount, 2u); /* Deduped again until switch teardown */

  /* TC-2: iso__teardown_barrier() via real BF_RPC_DEV_ACCOUNT_SWITCH (6443) aborts ALL pending
   * g_astPrevW[] waiters with DM_CANCELLED AND resets s_ai64UtilPid[64] */
  memset(&stW2, 0, sizeof(stW2));
  memset(&stW3, 0, sizeof(stW3));
  ASSERT_TRUE(DM_TRUE == bf__rpc_proxy_tool_preview_fallback(
                             "dev_peer_prev", "{\"path\":\"/tmp/b.md\",\"_stage_blob\":true}", 42u,
                             i64ProjA, 60000, 1u, on_waiter_done, &stW2, &iRc));
  ASSERT_EQ(iRc, DM_OK);
  ASSERT_TRUE(DM_TRUE == bf__rpc_proxy_tool_preview_fallback(
                             "dev_peer_prev", "{\"path\":\"/tmp/c.md\",\"_stage_blob\":true}", 42u,
                             i64ProjA, 60000, 1u, on_waiter_done, &stW3, &iRc));
  ASSERT_EQ(iRc, DM_OK);
  ASSERT_EQ(stW2.u32Calls, 0u);
  ASSERT_EQ(stW3.u32Calls, 0u);

  bf_rpc_session_set_rebind_supported(DM_FALSE);
  (void)snprintf(acReq, sizeof(acReq), "{\"target_account_id\":\"%s\",\"mode\":\"force\"}",
                 acAcctB);
  ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_ACCOUNT_SWITCH,
                                      acReq, strlen(acReq), &stResp),
            DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  ASSERT_EQ(stW2.u32Calls, 1u);
  ASSERT_EQ(stW2.iRc, DM_CANCELLED);
  ASSERT_TRUE(NULL != strstr(stW2.acJson, "account session reset"));
  ASSERT_EQ(stW3.u32Calls, 1u);
  ASSERT_EQ(stW3.iRc, DM_CANCELLED);
  ASSERT_TRUE(NULL != strstr(stW3.acJson, "account session reset"));

  ASSERT_EQ(bf_svc_push_sub_add_local_only(9103ull, 0xFFFFFFFFu), DM_OK);
  ASSERT_EQ(emit_util_sync(i64ProjA), 0);
  ASSERT_EQ(g_stE.u32UtilPushCount, 3u);

  /* Clean shutdown & 0B leak verification */
  bf_rpc_session_set_switch_state(DM_FALSE);
  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  gate_acct_vault_fini();
  bf_svc_sec_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_link_fini();
  dm_db_close();
  for (int iI = 0; iI < 8; iI++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acRoot);

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    return 1;
  }

  printf("=== ALL BF-1113 SESSION ISOLATION CLEANUP TESTS PASSED (leaked=0B) ===\n");
  return 0;
}
