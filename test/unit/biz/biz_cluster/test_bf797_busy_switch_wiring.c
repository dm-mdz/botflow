/**
 ******************************************************************************
 * @file    test_bf797_busy_switch_wiring.c
 * @brief   P0 BF-797 R2 real-wiring CTest (0 spy): exercises production
 *          bf_acp_cluster_bot_get + bf_acp_cluster_turn_cancel + 6422
 *          dev.turn.reconcile auto-settling (D1) + 6427 stop_now local/remote
 *          cancellation, peer failure preservation & retry (D2) with 0B leaks.
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "api/agent_acp/bf_api_acp.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_rturn_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int sync_peer_register(dm_in const char *pcPeerID, dm_in const uint8 *pu8Ed25519PubOpt,
                              dm_in bool_t bAllowlisted, dm_in bf_sync_peer_tx_fn pfTx,
                              dm_io void *pvUser);
extern void sync_peer_set_authed(dm_in const char *pcPeerID, dm_in bool_t bAuthed);

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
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
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, \
                    #b, _vb);                                                                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct sql_job
{
  int iPending;
  int iRc;
  char acSql[2048];
} sql_job_st;

typedef struct wait_rpc
{
  int iPending;
  int iRc;
  char acJson[8192];
} wait_rpc_st;

typedef struct peer_tx_cap
{
  int iReturnRc;
  uint32 u32Count;
  char acLastDst[64];
  uint32 u32LastLinkID;
  char acLastJson[2048];
} peer_tx_cap_st;

static peer_tx_cap_st g_stPeerTx;

static uint32 rd_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static int peer_tx_hook(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  uint32 u32Off = 0u;

  (void)pvUser;
  if (DM_OK != g_stPeerTx.iReturnRc)
  {
    return g_stPeerTx.iReturnRc;
  }
  if ((BF_CHAN_ID_RPC != u8ChanID) || (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if ((DM_OK != dm_frame_get(pu8Frame, &stHead)) ||
      (BF_SYNC_RPC_OP_REQ != stHead.u.stNotify.u16TopicID))
  {
    return DM_OK;
  }
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  if ((u32PayLen < 10u) || (DM_FRAME_HEAD + u32PayLen > u32Len))
  {
    return DM_OK;
  }
  u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
  if (u32Off > u32PayLen)
  {
    return DM_OK;
  }
  g_stPeerTx.u32Count++;
  bf_str_copy(g_stPeerTx.acLastDst, sizeof(g_stPeerTx.acLastDst), pcPeerID);
  g_stPeerTx.u32LastLinkID = rd_u32_be(pu8Pay + 4u);
  {
    uint32 u32JLen = u32PayLen - u32Off;
    if (u32JLen >= sizeof(g_stPeerTx.acLastJson))
    {
      u32JLen = (uint32)(sizeof(g_stPeerTx.acLastJson) - 1u);
    }
    memcpy(g_stPeerTx.acLastJson, pu8Pay + u32Off, u32JLen);
    g_stPeerTx.acLastJson[u32JLen] = '\0';
  }
  return DM_OK;
}

static void pump_until(dm_in const int *piPending, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while (((NULL == piPending) || (0 != *piPending)) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int exec_sql_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->acSql);
}

static void exec_sql_done(dm_in int iRc, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int exec_sql_sync(dm_in const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK != dm_db_submit(exec_sql_fn, exec_sql_done, &stJ))
  {
    return DM_IO;
  }
  pump_until(&stJ.iPending, 4000u);
  return stJ.iRc;
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  wait_rpc_st *pstW = (wait_rpc_st *)pvU;
  size_t uCopy = (uLen < sizeof(pstW->acJson)) ? uLen : (sizeof(pstW->acJson) - 1u);
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
  {
    memcpy(pstW->acJson, pcJson, uCopy);
  }
  pstW->acJson[uCopy] = '\0';
  pstW->iPending = 0;
}

static int rpc_call_role_sync(dm_in uint32 u32Role, dm_in uint32 u32LinkID, dm_in const char *pcReq,
                              dm_out wait_rpc_st *pstOut)
{
  int iRc = DM_OK;
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->iPending = 1;
  iRc = bf_api_local_rpc_dispatch_async(u32Role, 0u, u32LinkID, pcReq, strlen(pcReq), on_rpc_done,
                                        pstOut);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pump_until(&pstOut->iPending, 4000u);
  return pstOut->iRc;
}

static int seed_nodes_and_bot(void)
{
  bf_cluster_node_st stNode;
  int64 i64Now = bf_now_utc_ms();
  char acSql[1536];

  memset(&stNode, 0, sizeof(stNode));
  bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev-mac-primary");
  bf_str_copy(stNode.acName, sizeof(stNode.acName), "MacMini");
  bf_str_copy(stNode.acOs, sizeof(stNode.acOs), "macos");
  bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stNode.bOnline = DM_TRUE;
  bf_str_copy(
      stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson),
      "[{\"vendor\":\"codex\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"/usr/bin/codex\"}]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  memset(&stNode, 0, sizeof(stNode));
  bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev-win-peer");
  bf_str_copy(stNode.acName, sizeof(stNode.acName), "WinPeer");
  bf_str_copy(stNode.acOs, sizeof(stNode.acOs), "windows");
  bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stNode.bOnline = DM_TRUE;
  bf_str_copy(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson),
              "[{\"vendor\":\"codex\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"codex.exe\"}]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
      "VALUES(797,'bot-bf797',1,'BF797Bot','dev-mac-primary',%lld,%lld);"
      "INSERT INTO chat_bot_device_binding(bot_id,device_id,vendor,model,enabled,updated_ms) "
      "VALUES(797,'dev-mac-primary','codex','gpt-5',1,%lld);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
      "VALUES(101,'conv-bf797',1,'dm_human','BF797Conv',%lld,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  bf_chat__cache_upsert(797, "bot-bf797", 1, "dev-mac-primary", 1, "codex");
  bf_chat__conv_cache_upsert(101, "conv-bf797");
  return 0;
}

static int seed_running_turn(dm_in int64 i64TurnID, dm_in const char *pcTurnUid,
                             dm_in const char *pcExecDev)
{
  int64 i64Now = bf_now_utc_ms();
  char acSql[512];

  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,exec_device_id,"
                 "started_ms) VALUES(%lld,'%s',1,101,797,'running','%s',%lld);",
                 (long long)i64TurnID, pcTurnUid, pcExecDev, (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  bf_chat_mailbox_mark_active(797, "bot-bf797", i64TurnID, pcTurnUid, 101, pcExecDev);
  return 0;
}

static void arm_out_rturn(dm_in int64 i64TurnID, dm_in const char *pcTurnUid,
                          dm_in const char *pcTargetDev)
{
  memset(&g_astOutRTurns[0], 0, sizeof(g_astOutRTurns[0]));
  g_astOutRTurns[0].bUsed = DM_TRUE;
  g_astOutRTurns[0].i64TurnID = i64TurnID;
  g_astOutRTurns[0].i64ConvID = 101;
  g_astOutRTurns[0].i64BotID = 797;
  g_astOutRTurns[0].i64ProjID = 1;
  bf_str_copy(g_astOutRTurns[0].acTargetDev, sizeof(g_astOutRTurns[0].acTargetDev), pcTargetDev);
  bf_str_copy(g_astOutRTurns[0].acVendor, sizeof(g_astOutRTurns[0].acVendor), "codex");
  bf_str_copy(g_astOutRTurns[0].acTurnUid, sizeof(g_astOutRTurns[0].acTurnUid), pcTurnUid);
  bf_str_copy(g_astOutRTurns[0].acBotUid, sizeof(g_astOutRTurns[0].acBotUid), "bot-bf797");
}

static int assert_binding(dm_in const char *pcExpDev, dm_in int64 i64ExpEpoch)
{
  char acExecDev[BF_CLUSTER_DEV_ID_CAP];
  char acVendor[32];
  int64 i64Epoch = 0;

  ASSERT_EQ(bf_chat_bot_get_exec_info(797, acExecDev, sizeof(acExecDev), &i64Epoch, acVendor,
                                      sizeof(acVendor)),
            DM_OK);
  ASSERT_EQ(strcmp(acExecDev, pcExpDev), 0);
  ASSERT_EQ(i64Epoch, i64ExpEpoch);
  return 0;
}

static int case_local_reject_and_stop_now(void)
{
  wait_rpc_st stRpc;
  bf_cluster_bot_info_st stInfo;

  ASSERT_EQ(bf_acp_cluster_bot_get(797, &stInfo, NULL), DM_OK);
  ASSERT_EQ(stInfo.bTurnRunning, DM_FALSE);

  /* Seed active local turn on dev-mac-primary (no remote runner owned) */
  ASSERT_EQ(seed_running_turn(9001, "tu-9001", "dev-mac-primary"), 0);
  ASSERT_EQ(bf_acp_cluster_bot_get(797, &stInfo, NULL), DM_OK);
  ASSERT_EQ(stInfo.bTurnRunning, DM_TRUE);

  /* reject -> -209022, turn & binding preserved */
  ASSERT_EQ(rpc_call_role_sync(DM_ROLE_UI, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                               "{\"bot_id\":797,\"target_device_id\":\"dev-win-peer\","
                               "\"mode\":\"reject\"}",
                               &stRpc),
            BF_CLUSTER_E_BOT_BUSY);
  ASSERT_EQ(assert_binding("dev-mac-primary", 1), 0);
  ASSERT_EQ(bf_chat_bot_has_active_turn(797), DM_TRUE);

  /* Local stop_now via REAL bf_acp_cluster_turn_cancel (non-owning remote absent = OK) */
  ASSERT_EQ(rpc_call_role_sync(DM_ROLE_UI, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                               "{\"bot_id\":797,\"target_device_id\":\"dev-win-peer\","
                               "\"mode\":\"stop_now\"}",
                               &stRpc),
            DM_OK);
  {
    dm_json_doc_t *pstD = dm_json_read(stRpc.acJson, strlen(stRpc.acJson), 8192u, NULL);
    const dm_json_val_t *pstR = dm_json_doc_root(pstD);
    ASSERT_TRUE(NULL != pstD);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/state", ""), "committed"), 0);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/exec_device_id", ""), "dev-win-peer"), 0);
    ASSERT_EQ(dm_json_int(pstR, "/bind_epoch", 0), 2);
    dm_json_doc_free(pstD);
  }
  pump_until(NULL, 100u);
  ASSERT_EQ(bf_chat_bot_has_active_turn(797), DM_FALSE);
  ASSERT_EQ(assert_binding("dev-win-peer", 2), 0);
  return 0;
}

static int case_d1_remote_wait_idle_auto_reconcile(void)
{
  wait_rpc_st stRpc;
  bf_bot_exec_switch_resp_st stResp;

  /* Running remote turn on dev-win-peer at bind_epoch=2 */
  ASSERT_EQ(seed_running_turn(9002, "tu-9002", "dev-win-peer"), 0);
  arm_out_rturn(9002, "tu-9002", "dev-win-peer");

  /* Queue wait_idle on primary -> pending */
  ASSERT_EQ(rpc_call_role_sync(DM_ROLE_UI, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                               "{\"bot_id\":797,\"target_device_id\":\"dev-mac-primary\","
                               "\"mode\":\"wait_idle\"}",
                               &stRpc),
            DM_OK);
  {
    dm_json_doc_t *pstD = dm_json_read(stRpc.acJson, strlen(stRpc.acJson), 8192u, NULL);
    const dm_json_val_t *pstR = dm_json_doc_root(pstD);
    ASSERT_TRUE(NULL != pstD);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/state", ""), "pending"), 0);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/exec_device_id", ""), "dev-win-peer"), 0);
    dm_json_doc_free(pstD);
  }

  /* Premature idle check while remote turn still active MUST return BUSY */
  memset(&stResp, 0, sizeof(stResp));
  ASSERT_EQ(bf_cluster_on_bot_turn_idle(797, &stResp), BF_CLUSTER_E_BOT_BUSY);

  /* Peer sends real 6422 dev.turn.reconcile -> primary MUST auto-settle ONCE (no manual idle!) */
  ASSERT_EQ(rpc_call_role_sync(
                DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE,
                "{\"turn_id\":9002,\"conv_id\":101,\"bot_id\":797,\"bind_epoch\":2,"
                "\"exec_device_id\":\"dev-win-peer\",\"vendor\":\"codex\","
                "\"status\":\"done\",\"reply_text\":\"remote turn done\",\"usage_json\":\"{}\"}",
                &stRpc),
            DM_OK);
  pump_until(NULL, 150u);

  ASSERT_EQ(bf_cluster_rturn_out_turn_for_bot(797, NULL), 0);
  ASSERT_EQ(bf_chat_bot_has_active_turn(797), DM_FALSE);
  ASSERT_EQ(assert_binding("dev-mac-primary", 3), 0);

  /* Extra idle notification MUST NOT double-commit (epoch remains 3) */
  memset(&stResp, 0, sizeof(stResp));
  ASSERT_EQ(bf_cluster_on_bot_turn_idle(797, &stResp), DM_OK);
  pump_until(NULL, 80u);
  ASSERT_EQ(assert_binding("dev-mac-primary", 3), 0);

  /* Stale bind_epoch reconcile rejected with -209004 */
  ASSERT_EQ(rpc_call_role_sync(DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE,
                               "{\"turn_id\":9002,\"conv_id\":101,\"bot_id\":797,\"bind_epoch\":2,"
                               "\"status\":\"done\",\"reply_text\":\"stale\"}",
                               &stRpc),
            BF_CLUSTER_E_STALE_EPOCH);
  return 0;
}

static int case_d2_remote_stop_now_fail_preserve_and_retry(void)
{
  wait_rpc_st stRpc;
  bf_cluster_bot_info_st stInfo;

  /* Switch idle bot to dev-win-peer (epoch 3 -> 4) */
  ASSERT_EQ(rpc_call_role_sync(DM_ROLE_UI, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                               "{\"bot_id\":797,\"target_device_id\":\"dev-win-peer\","
                               "\"mode\":\"reject\"}",
                               &stRpc),
            DM_OK);
  pump_until(NULL, 100u);
  ASSERT_EQ(assert_binding("dev-win-peer", 4), 0);

  /* Arm active remote turn 9003 on dev-win-peer */
  ASSERT_EQ(seed_running_turn(9003, "tu-9003", "dev-win-peer"), 0);
  arm_out_rturn(9003, "tu-9003", "dev-win-peer");

  /* Attempt 1: Peer NOT connected/authed -> stop_now MUST FAIL & preserve binding + out slot */
  ASSERT_EQ(rpc_call_role_sync(DM_ROLE_UI, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                               "{\"bot_id\":797,\"target_device_id\":\"dev-mac-primary\","
                               "\"mode\":\"stop_now\"}",
                               &stRpc),
            BF_CLUSTER_E_DEVICE_OFFLINE);
  pump_until(NULL, 80u);
  ASSERT_EQ(assert_binding("dev-win-peer", 4), 0);
  ASSERT_EQ(bf_cluster_rturn_out_turn_for_bot(797, "dev-win-peer"), 9003);
  ASSERT_EQ(bf_chat_bot_has_active_turn(797), DM_TRUE);
  ASSERT_EQ(bf_acp_cluster_bot_get(797, &stInfo, NULL), DM_OK);
  ASSERT_EQ(stInfo.bTurnRunning, DM_TRUE);

  /* Attempt 2: Peer connected but transport send returns DM_IO -> STILL preserves state */
  memset(&g_stPeerTx, 0, sizeof(g_stPeerTx));
  g_stPeerTx.iReturnRc = DM_IO;
  ASSERT_EQ(sync_peer_register("dev-win-peer", NULL, DM_TRUE, peer_tx_hook, NULL), DM_OK);
  sync_peer_set_authed("dev-win-peer", DM_TRUE);
  ASSERT_EQ(rpc_call_role_sync(DM_ROLE_UI, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                               "{\"bot_id\":797,\"target_device_id\":\"dev-mac-primary\","
                               "\"mode\":\"stop_now\"}",
                               &stRpc),
            DM_IO);
  pump_until(NULL, 80u);
  ASSERT_EQ(assert_binding("dev-win-peer", 4), 0);
  ASSERT_EQ(bf_cluster_rturn_out_turn_for_bot(797, "dev-win-peer"), 9003);
  ASSERT_EQ(bf_chat_bot_has_active_turn(797), DM_TRUE);

  /* Attempt 3: Peer transport healthy -> RETRY stop_now sends 6423, clears slot & commits */
  g_stPeerTx.iReturnRc = DM_OK;
  g_stPeerTx.u32Count = 0u;
  ASSERT_EQ(rpc_call_role_sync(DM_ROLE_UI, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                               "{\"bot_id\":797,\"target_device_id\":\"dev-mac-primary\","
                               "\"mode\":\"stop_now\"}",
                               &stRpc),
            DM_OK);
  ASSERT_EQ(g_stPeerTx.u32Count, 1u);
  ASSERT_EQ(strcmp(g_stPeerTx.acLastDst, "dev-win-peer"), 0);
  ASSERT_EQ(g_stPeerTx.u32LastLinkID, BF_RPC_DEV_TURN_CANCEL);
  ASSERT_TRUE(NULL != strstr(g_stPeerTx.acLastJson, "\"origin_turn_id\":9003"));
  ASSERT_EQ(bf_cluster_rturn_out_turn_for_bot(797, NULL), 0);
  {
    dm_json_doc_t *pstD = dm_json_read(stRpc.acJson, strlen(stRpc.acJson), 8192u, NULL);
    const dm_json_val_t *pstR = dm_json_doc_root(pstD);
    ASSERT_TRUE(NULL != pstD);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/state", ""), "committed"), 0);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/exec_device_id", ""), "dev-mac-primary"), 0);
    ASSERT_EQ(dm_json_int(pstR, "/bind_epoch", 0), 5);
    dm_json_doc_free(pstD);
  }
  pump_until(NULL, 120u);
  ASSERT_EQ(bf_chat_bot_has_active_turn(797), DM_FALSE);
  ASSERT_EQ(assert_binding("dev-mac-primary", 5), 0);
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[BF_TEST_DB_PATH_CAP + 64u];
  char acSeed[512];
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stChat;
  bf_biz_cluster_opt_st stCl;
  bf_api_local_rpc_opt_st stRpc;
  int64 i64Now = 0;
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf797", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf797.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(
                &(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-mac-primary", .u32DebounceMs = 50u}),
            DM_OK);
  ASSERT_EQ(bf_svc_sync_transport_start(0u, NULL), DM_OK);
  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev-mac-primary";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acDir;
  bf_ws_wire_default_hooks(&stWs);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);
  memset(&stChat, 0, sizeof(stChat));
  stChat.pcLocalDeviceID = "dev-mac-primary";
  bf_chat_wire_default_hooks(&stChat);
  ASSERT_EQ(bf_biz_chat_init(&stChat), DM_OK);

  /* Wire EXACT production main_hooks.c callbacks (ZERO spy!) */
  memset(&stCl, 0, sizeof(stCl));
  stCl.pcLocalDeviceID = "dev-mac-primary";
  stCl.pcLocalName = "MacMini";
  stCl.pcLocalOs = "macos";
  stCl.pcLocalFormFactor = "desktop";
  stCl.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stCl.eInitialRole = BF_CROLE_PRIMARY;
  stCl.pfBotGetInfo = bf_acp_cluster_bot_get;
  stCl.pfTurnCancel = bf_acp_cluster_turn_cancel;
  bf_cluster_wire_default_opt(&stCl);
  ASSERT_EQ(bf_biz_cluster_init(&stCl), DM_OK);

  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.pcLocalDeviceID = "dev-mac-primary";
  stRpc.pcDataDir = acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpc), DM_OK);
  dm_set_init_phase(DM_FALSE);

  i64Now = bf_now_utc_ms();
  (void)snprintf(acSeed, sizeof(acSeed),
                 "INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
                 "VALUES(1,'proj-797','Proj797',%lld,%lld);",
                 (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSeed), DM_OK);
  ASSERT_EQ(seed_nodes_and_bot(), 0);

  ASSERT_EQ(case_local_reject_and_stop_now(), 0);
  ASSERT_EQ(case_d1_remote_wait_idle_auto_reconcile(), 0);
  ASSERT_EQ(case_d2_remote_stop_now_fail_preserve_and_retry(), 0);

  bf_svc_sync_transport_stop();
  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
  }
  ASSERT_EQ(uLeaked, 0u);
  printf("ALL BF-797 R2 D1+D2 PRODUCTION WIRING TESTS PASSED (leaked=0B)\n");
  return 0;
}
