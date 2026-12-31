/**
 ******************************************************************************
 * @file    test_bf1135_continue_failover.c
 * @brief   BF-1135 Slice 1 unit tests:
 *          1. Cross-Primary failover 5913 with synced chat_msg (0 chat_turn rows on new Primary);
 *          2. Cross-Primary failover 5913 with UNSYNCED chat_msg + Follower PEER-attested
 *             target_turn_started_ms (plus non-PEER spoof & unknown-device rejection);
 *          3. BF-685 RC5 regression guards (63B clipped prefix, tu_x, same-Primary bogus UUID);
 *          4. Follower proxy end-to-end target_turn_started_ms attachment & missing-DB fallback;
 *          5. Crashed remote-exec-host orphan active chat_turn reap vs live remote turn protection
 *             & truncation fail-safe.
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/chat/bf_biz_chat_uid.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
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
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void bf_svc_push_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern int sync_peer_register(dm_in const char *pcPeerID, dm_in const uint8 *pu8Ed25519PubOpt,
                              dm_in bool_t bAllowlisted, dm_in bf_sync_peer_tx_fn pfTx,
                              dm_io void *pvUser);
extern void sync_peer_set_authed(dm_in const char *pcPeerID, dm_in bool_t bAuthed);

#define T_CHECK(expr)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(expr))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define DEV_MAC "dev_mrzdemac-mini_8b3f11e1"
#define DEV_WIN "dev_powerpc_win11_00056"
#define UID_SYNCED "dev_mrzdemac-mini_8b3f11e1:43430:98343:324b86ab-fe49-4b93-98b4-329ceda11b80"
#define UID_UNSYNCED "dev_mrzdemac-mini_8b3f11e1:43430:98344:aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee"
#define UID_UNSYNCED_MISS                                                                          \
  "dev_mrzdemac-mini_8b3f11e1:43430:98344:99999999-8888-4777-8666-555555555555"
#define UID_SAME_PRIMARY "dev_powerpc_win11_00056:43430:98344:00000000-0000-4000-8000-000000000000"
#define UID_UNKNOWN_DEV "dev_unknown_rogue_999:43430:98344:11111111-2222-4333-8444-555555555555"

typedef struct wait_db
{
  int iPending;
  int iRc;
  char acStatus[32];
  char acErr[128];
} wait_db_st;

typedef struct wait_id
{
  int iPending;
  int iRc;
  int64 i64ID;
} wait_id_st;

typedef struct wait_rpc
{
  int iPending;
  int iRc;
  char acJson[4096];
} wait_rpc_st;

static uint32 g_u32DispatchCnt = 0u;
static int64 g_i64LastTurnID = 0;
static char g_acLastTurnUID[128];
static uint32 g_u32PeerTxCnt = 0u;
static uint32 g_u32LastPeerLinkID = 0u;
static char g_acLastPeerJson[2048];
static int64 g_ai64MockRemoteLive[4];
static uint32 g_u32MockRemoteLiveCnt = 0u;
static uint32 g_u32MockRemoteLiveRet = 0u;

static void pump(dm_in const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void on_db_done(dm_in int iRc, dm_io void *pvU)
{
  wait_db_st *pstW = (wait_db_st *)pvU;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static void on_id(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvU)
{
  wait_id_st *pstW = (wait_id_st *)pvU;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending--;
}

static void on_rpc(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  wait_rpc_st *pstW = (wait_rpc_st *)pvU;
  size_t uC = (uLen < (sizeof(pstW->acJson) - 1u)) ? uLen : (sizeof(pstW->acJson) - 1u);
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uC > 0u))
  {
    memcpy(pstW->acJson, pcJson, uC);
  }
  pstW->acJson[uC] = '\0';
  pstW->iPending--;
}

static void hook_on_dispatch(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvU)
{
  (void)pvU;
  g_u32DispatchCnt++;
  if (NULL != pstOut)
  {
    g_i64LastTurnID = pstOut->i64TurnID;
    bf_str_copy(g_acLastTurnUID, sizeof(g_acLastTurnUID), pstOut->acTurnUID);
  }
}

static bool_t hook_dev_online(dm_in const char *pcDevID, dm_io void *pvU)
{
  (void)pcDevID;
  (void)pvU;
  return DM_TRUE;
}

static uint32 hook_list_remote_live(dm_out int64 *pi64TurnIDs, dm_in uint32 u32Cap, dm_io void *pvU)
{
  uint32 u32I = 0u;
  (void)pvU;
  for (u32I = 0u; (u32I < g_u32MockRemoteLiveCnt) && (u32I < u32Cap); u32I++)
  {
    if (NULL != pi64TurnIDs)
    {
      pi64TurnIDs[u32I] = g_ai64MockRemoteLive[u32I];
    }
  }
  return g_u32MockRemoteLiveRet;
}

static uint32 rd_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static int mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvU)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  uint32 u32Off = 0u;

  (void)pcPeerID;
  (void)pvU;
  if ((BF_CHAN_ID_RPC != u8ChanID) || (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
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
  g_u32PeerTxCnt++;
  g_u32LastPeerLinkID = rd_u32_be(pu8Pay + 4u);
  {
    uint32 u32JLen = u32PayLen - u32Off;
    if (u32JLen >= sizeof(g_acLastPeerJson))
    {
      u32JLen = (uint32)(sizeof(g_acLastPeerJson) - 1u);
    }
    memcpy(g_acLastPeerJson, pu8Pay + u32Off, u32JLen);
    g_acLastPeerJson[u32JLen] = '\0';
  }
  return DM_OK;
}

static uint32 count_substr(dm_in const char *pcHay, dm_in const char *pcNeedle)
{
  uint32 u32Cnt = 0u;
  size_t uNLen = strlen(pcNeedle);
  const char *pcP = pcHay;
  if (0u == uNLen)
  {
    return 0u;
  }
  while (NULL != (pcP = strstr(pcP, pcNeedle)))
  {
    u32Cnt++;
    pcP += uNLen;
  }
  return u32Cnt;
}

static void make_tmp_db(dm_out char *pcDir, dm_in size_t uDirCap, dm_out char *pcDb,
                        dm_in size_t uDbCap, dm_in const char *pcTag)
{
  static uint32 s_u32Seq = 0u;
  const char *pcBase = getenv("TMPDIR");
  if ((NULL == pcBase) || ('\0' == pcBase[0]))
  {
    pcBase = "/tmp";
  }
  (void)snprintf(pcDir, uDirCap, "%s/bf1135_%s_%u_%llu", pcBase, pcTag, ++s_u32Seq,
                 (unsigned long long)dm_hrtime());
  T_CHECK(DM_OK == dm_fs_mkdir_p(pcDir, 0755));
  (void)snprintf(pcDb, uDbCap, "%s/bf1135.db", pcDir);
}

static int seed_primary_db_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  (void)pvU;
  return dm_db_exec(
      pstDb,
      "INSERT INTO chat_proj (id, proj_uid, name, stage, description, stages_json, created_ms, "
      "                       updated_ms) "
      "VALUES (43430, 'proj_bf1135', 'BF1135', 'S4', '', '[]', 1700000000000, 1700000000000);"
      "INSERT INTO chat_bot (id, bot_uid, proj_id, name, exec_device_id, bind_epoch, created_ms, "
      "                      updated_ms) "
      "VALUES (86884, 'bot_bf1135_mac', 43430, 'Foreman', '" DEV_MAC "', 1, "
      "        1700000000000, 1700000000000),"
      "       (56, 'bot_bf1135_win', 43430, 'WinBot', '" DEV_WIN "', 1, "
      "        1700000000000, 1700000000000);"
      "INSERT INTO chat_bot_device_binding (bot_id, device_id, vendor, updated_ms) "
      "VALUES (86884, '" DEV_MAC "', 'agy', 1700000000000),"
      "       (56, '" DEV_WIN "', 'agy', 1700000000000);"
      "INSERT INTO chat_conv (id, conv_uid, proj_id, kind, title, created_ms, updated_ms) "
      "VALUES (98343, 'conv_bf1135_synced', 43430, 'dm_human', 'SyncedFailover', "
      "        1700000000000, 1700000000000),"
      "       (98344, 'conv_bf1135_unsynced', 43430, 'dm_human', 'UnsyncedFailover', "
      "        1700000000000, 1700000000000),"
      "       (98345, 'conv_bf1135_remote', 43430, 'dm_human', 'RemoteOrphan', "
      "        1700000000000, 1700000000000);"
      "INSERT INTO chat_conv_member (conv_id, bot_id, joined_ms) "
      "VALUES (98343, 86884, 1700000000000), (98344, 56, 1700000000000), "
      "       (98345, 86884, 1700000000000);"
      /* Case 1: synced chat_msg with turn_uid, ZERO rows in chat_turn on new Primary */
      "INSERT INTO chat_msg (conv_id, conv_seq, msg_uid, sender_type, sender_bot_id, "
      "                      body_text, status, created_ms, updated_ms, turn_uid) "
      "VALUES (98343, 1, 'msg_s1', 'human', 0, 'hello synced', 'sent', 1700000090000, "
      "        1700000090000, ''),"
      "       (98343, 2, 'msg_s2', 'bot', 86884, 'partial before crash', 'interrupted', "
      "        1700000100000, 1700000100000, '" UID_SYNCED "');"
      /* Case 2: Primary has an OLDER chat_turn (07:03 = 1700000050000), 0 rows for 10:46 MacPC */
      "INSERT INTO chat_turn (id, turn_uid, proj_id, conv_id, bot_id, exec_device_id, "
      "                       bind_epoch, trigger_by, status, started_ms, finished_ms) "
      "VALUES (100, 'dev_powerpc_win11_00056:43430:98344:12345678-1234-4123-8123-123456789abc', "
      "        43430, 98344, 56, '" DEV_WIN "', 1, 'human', 'done', 1700000050000, 1700000060000);"
      /* Case 5: Active remote chat_turn (>20s old) on remote exec host DEV_MAC */
      "INSERT INTO chat_turn (id, turn_uid, proj_id, conv_id, bot_id, exec_device_id, "
      "                       bind_epoch, trigger_by, status, started_ms) "
      "VALUES (200, 'dev_powerpc_win11_00056:43430:98345:fedcba98-7654-4321-8765-fedcba987654', "
      "        43430, 98345, 86884, '" DEV_MAC "', 1, 'human', 'streaming', 1700000010000);");
}

static int probe_turn200_db_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  wait_db_st *pstW = (wait_db_st *)pvU;
  dm_stmt_st *pstS = NULL;
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT status, COALESCE(error_msg,'') FROM chat_turn WHERE id=200;",
                          &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bf_str_copy(pstW->acStatus, sizeof(pstW->acStatus), dm_db_col_text(pstS, 0));
      bf_str_copy(pstW->acErr, sizeof(pstW->acErr), dm_db_col_text(pstS, 1));
    }
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static void test_primary_failover_and_remote_orphan(void)
{
  char acDir[256], acDb[320], acReq[512], acClip63[64];
  bf_svc_sync_opt_st stSyncOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_biz_chat_hooks_st stChatHooks;
  wait_db_st stDb;
  wait_id_st stId;
  wait_rpc_st stRpc;
  int64 i64NewTurn = 0;

  make_tmp_db(acDir, sizeof(acDir), acDb, sizeof(acDb), "pri");
  g_u32DispatchCnt = 0u;
  g_i64LastTurnID = 0;
  g_acLastTurnUID[0] = '\0';
  g_u32MockRemoteLiveCnt = 1u;
  g_u32MockRemoteLiveRet = 1u;
  g_ai64MockRemoteLive[0] = 200;

  dm_set_init_phase(DM_TRUE);
  T_CHECK(DM_OK == dm_db_open(acDb));
  bf_svc_push_set_mono_ms(1000000u);
  T_CHECK(DM_OK == bf_svc_push_init(NULL));
  T_CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = DEV_WIN;
  stSyncOpt.u32DebounceMs = 50u;
  T_CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  T_CHECK(DM_OK == bf_svc_sync_transport_start(0u, NULL));
  T_CHECK(DM_OK == bf_biz_workspace_init(NULL));
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = DEV_WIN;
  stChatHooks.pfIsDeviceOnline = hook_dev_online;
  stChatHooks.pfOnDispatch = hook_on_dispatch;
  stChatHooks.pfListRemoteLiveTurns = hook_list_remote_live;
  T_CHECK(DM_OK == bf_biz_chat_init(&stChatHooks));
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = DEV_WIN;
  stRpcOpt.pcAuthToken = "tok_bf1135";
  T_CHECK(DM_OK == bf_api_local_rpc_init(&stRpcOpt));
  dm_set_init_phase(DM_FALSE);

  memset(&stDb, 0, sizeof(stDb));
  stDb.iPending = 1;
  T_CHECK(DM_OK == dm_db_submit(seed_primary_db_job, on_db_done, &stDb));
  pump(&stDb.iPending);
  T_CHECK(DM_OK == stDb.iRc);
  bf_chat__cache_upsert(86884, "bot_bf1135_mac", 43430, DEV_MAC, 1, "agy");
  bf_chat__cache_upsert(56, "bot_bf1135_win", 43430, DEV_WIN, 1, "agy");
  bf_chat__conv_cache_upsert(98343, "conv_bf1135_synced");
  bf_chat__conv_cache_upsert(98344, "conv_bf1135_unsynced");
  bf_chat__conv_cache_upsert(98345, "conv_bf1135_remote");

  /* === Case 5a: Live remote turn (in pfListRemoteLiveTurns) MUST stay DM_BUSY === */
  (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":98345,\"bot_id\":86884}");
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_BUSY == stRpc.iRc);

  /* === Case 5c: Truncated remote snap (u32Cnt > u32Cap=32) MUST NOT reap (fail-safe DM_BUSY) ===
   */
  g_u32MockRemoteLiveCnt = 0u;
  g_u32MockRemoteLiveRet = 33u;
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_BUSY == stRpc.iRc);

  /* === Case 5b: Crashed remote-exec-host orphan (>5s old, NOT in live remote snap) -> REAPED ===
   */
  g_u32MockRemoteLiveCnt = 0u;
  g_u32MockRemoteLiveRet = 0u;
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_OK == stRpc.iRc);
  i64NewTurn = g_i64LastTurnID;
  T_CHECK(i64NewTurn > 200);

  memset(&stDb, 0, sizeof(stDb));
  stDb.iPending = 1;
  T_CHECK(DM_OK == dm_db_submit(probe_turn200_db_job, on_db_done, &stDb));
  pump(&stDb.iPending);
  T_CHECK(0 == strcmp(stDb.acStatus, "interrupted"));
  T_CHECK(0 == strcmp(stDb.acErr, "orphan remote turn recovered"));

  /* Finish new turn on bot 86884 so bot 86884 is IDLE for Case 1 */
  memset(&stId, 0, sizeof(stId));
  stId.iPending = 1;
  T_CHECK(DM_OK == bf_chat_turn_finish(i64NewTurn, 98345, 86884, "recovered ok", "{}", "done",
                                       on_id, &stId));
  pump(&stId.iPending);
  T_CHECK(DM_OK == stId.iRc);

  /* === Case 1: Cross-Primary failover with synced chat_msg (0 chat_turn rows) -> DM_OK === */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_uid\":\"conv_bf1135_synced\",\"bot_uid\":\"bot_bf1135_mac\","
                 "\"target_turn_uid\":\"%s\"}",
                 UID_SYNCED);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_MSG_CONTINUE,
                                                   acReq, strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_OK == stRpc.iRc);
  i64NewTurn = g_i64LastTurnID;
  T_CHECK(i64NewTurn > 0);
  memset(&stId, 0, sizeof(stId));
  stId.iPending = 1;
  T_CHECK(DM_OK == bf_chat_turn_finish(i64NewTurn, 98343, 86884, "synced continue done", "{}",
                                       "done", on_id, &stId));
  pump(&stId.iPending);
  T_CHECK(DM_OK == stId.iRc);

  /* Case 1b: Once superseded by newer chat_turn on Primary, old UID_SYNCED MUST return DM_BUSY */
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_MSG_CONTINUE,
                                                   acReq, strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_BUSY == stRpc.iRc);

  /* === Case 2a: Non-PEER spoofed target_turn_started_ms MUST be ignored -> DM_BUSY === */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":98344,\"bot_id\":56,\"target_turn_uid\":\"%s\","
                 "\"target_turn_started_ms\":1700000100000}",
                 UID_UNSYNCED);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_BUSY == stRpc.iRc);

  /* === Case 3: BF-685 RC5 regression guards (clipped 63B, tu_x, same-Primary, unknown dev) === */
  memcpy(acClip63, UID_UNSYNCED, 63u);
  acClip63[63] = '\0';
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_uid\":\"conv_bf1135_unsynced\",\"bot_uid\":\"bot_bf1135_win\","
                 "\"target_turn_uid\":\"%s\",\"target_turn_started_ms\":1700000100000}",
                 acClip63);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_MSG_CONTINUE,
                                                   acReq, strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_BUSY == stRpc.iRc);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_uid\":\"conv_bf1135_unsynced\",\"bot_uid\":\"bot_bf1135_win\","
                 "\"target_turn_uid\":\"tu_x\",\"target_turn_started_ms\":1700000100000}");
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_MSG_CONTINUE,
                                                   acReq, strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_BUSY == stRpc.iRc);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_uid\":\"conv_bf1135_unsynced\",\"bot_uid\":\"bot_bf1135_win\","
                 "\"target_turn_uid\":\"%s\",\"target_turn_started_ms\":1700000100000}",
                 UID_SAME_PRIMARY);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_MSG_CONTINUE,
                                                   acReq, strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_BUSY == stRpc.iRc);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_uid\":\"conv_bf1135_unsynced\",\"bot_uid\":\"bot_bf1135_win\","
                 "\"target_turn_uid\":\"%s\",\"target_turn_started_ms\":1700000100000}",
                 UID_UNKNOWN_DEV);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_MSG_CONTINUE,
                                                   acReq, strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_BUSY == stRpc.iRc);

  /* === Case 2b: PEER-attested unsynced failover (Primary turn 1700000050000 < 1700000100000) ->
   * DM_OK === */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_uid\":\"conv_bf1135_unsynced\",\"bot_uid\":\"bot_bf1135_win\","
                 "\"target_turn_uid\":\"%s\",\"target_turn_started_ms\":1700000100000}",
                 UID_UNSYNCED);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_MSG_CONTINUE,
                                                   acReq, strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_OK == stRpc.iRc);
  i64NewTurn = g_i64LastTurnID;
  T_CHECK(i64NewTurn > 100);
  memset(&stId, 0, sizeof(stId));
  stId.iPending = 1;
  T_CHECK(DM_OK == bf_chat_turn_finish(i64NewTurn, 98344, 56, "unsynced continue done", "{}",
                                       "done", on_id, &stId));
  pump(&stId.iPending);
  T_CHECK(DM_OK == stId.iRc);

  /* === Case 2c: Superseded by newer Primary chat_turn (now > 1700000100000) -> DM_BUSY === */
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_MSG_CONTINUE,
                                                   acReq, strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_BUSY == stRpc.iRc);

  bf_svc_sync_transport_stop();
  bf_api_local_rpc_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  memset(&g_stCluster, 0, sizeof(g_stCluster));
  (void)dm_fs_rm_rf(acDir);
  (void)printf("[PASS] Cases 1,2,3,5: cross-Primary synced/unsynced failover, RC5 guards & remote "
               "orphan reap\n");
}

static int seed_follower_db_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  (void)pvU;
  return dm_db_exec(
      pstDb,
      "INSERT INTO chat_proj (id, proj_uid, name, stage, description, stages_json, created_ms, "
      "                       updated_ms) "
      "VALUES (43430, 'proj_bf1135', 'BF1135', 'S4', '', '[]', 1700000000000, 1700000000000);"
      "INSERT INTO chat_bot (id, bot_uid, proj_id, name, exec_device_id, bind_epoch, created_ms, "
      "                      updated_ms) "
      "VALUES (56, 'bot_bf1135_win', 43430, 'WinBot', '" DEV_WIN "', 1, "
      "        1700000000000, 1700000000000);"
      "INSERT INTO chat_bot_device_binding (bot_id, device_id, vendor, updated_ms) "
      "VALUES (56, '" DEV_WIN "', 'agy', 1700000000000);"
      "INSERT INTO chat_conv (id, conv_uid, proj_id, kind, title, created_ms, updated_ms) "
      "VALUES (98344, 'conv_bf1135_unsynced', 43430, 'dm_human', 'UnsyncedFailover', "
      "        1700000000000, 1700000000000);"
      "INSERT INTO chat_conv_member (conv_id, bot_id, joined_ms) "
      "VALUES (98344, 56, 1700000000000);"
      "INSERT INTO chat_turn (id, turn_uid, proj_id, conv_id, bot_id, exec_device_id, "
      "                       bind_epoch, trigger_by, status, started_ms) "
      "VALUES (777, '" UID_UNSYNCED "', 43430, 98344, 56, '" DEV_MAC "', 1, 'human', "
      "        'interrupted', 1700000100000);");
}

static void test_follower_proxy_continue_attaches_started_ms(void)
{
  char acDir[256], acDb[320], acReq[512];
  bf_svc_sync_opt_st stSyncOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_biz_chat_hooks_st stChatHooks;
  wait_db_st stDb;
  wait_rpc_st stRpc;

  make_tmp_db(acDir, sizeof(acDir), acDb, sizeof(acDb), "fol");
  dm_set_init_phase(DM_TRUE);
  T_CHECK(DM_OK == dm_db_open(acDb));
  bf_svc_push_set_mono_ms(1100000u);
  T_CHECK(DM_OK == bf_svc_push_init(NULL));
  T_CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = DEV_MAC;
  stSyncOpt.u32DebounceMs = 50u;
  T_CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  T_CHECK(DM_OK == bf_svc_sync_transport_start(0u, NULL));
  T_CHECK(DM_OK == bf_biz_workspace_init(NULL));
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = DEV_MAC;
  stChatHooks.pfIsDeviceOnline = hook_dev_online;
  stChatHooks.pfOnDispatch = hook_on_dispatch;
  T_CHECK(DM_OK == bf_biz_chat_init(&stChatHooks));
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = DEV_MAC;
  stRpcOpt.pcAuthToken = "tok_bf1135_fol";
  T_CHECK(DM_OK == bf_api_local_rpc_init(&stRpcOpt));
  dm_set_init_phase(DM_FALSE);

  memset(&stDb, 0, sizeof(stDb));
  stDb.iPending = 1;
  T_CHECK(DM_OK == dm_db_submit(seed_follower_db_job, on_db_done, &stDb));
  pump(&stDb.iPending);
  T_CHECK(DM_OK == stDb.iRc);
  bf_chat__cache_upsert(56, "bot_bf1135_win", 43430, DEV_WIN, 1, "agy");
  bf_chat__conv_cache_upsert(98344, "conv_bf1135_unsynced");

  /* Configure Follower -> Primary (DEV_WIN) */
  memset(&g_stCluster, 0, sizeof(g_stCluster));
  g_stCluster.bInited = DM_TRUE;
  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  bf_str_copy(g_stCluster.stStatus.acLocalDeviceID, sizeof(g_stCluster.stStatus.acLocalDeviceID),
              DEV_MAC);
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), DEV_WIN);
  bf_svc_sync_set_epoch(2u, DM_FALSE);
  bf_svc_sync_set_primary(DEV_WIN);
  T_CHECK(DM_OK == sync_peer_register(DEV_WIN, NULL, DM_TRUE, mock_peer_tx, NULL));
  sync_peer_set_authed(DEV_WIN, DM_TRUE);

  /* Case 4a: Local chat_turn exists -> Follower attaches real 1700000100000 (stripping UI spoof) */
  g_u32PeerTxCnt = 0u;
  g_acLastPeerJson[0] = '\0';
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":98344,\"bot_id\":56,\"target_turn_uid\":\"%s\","
                 "\"target_turn_started_ms\":9999999999999}",
                 UID_UNSYNCED);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  while ((0u == g_u32PeerTxCnt) && (stRpc.iPending > 0))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  T_CHECK(1u == g_u32PeerTxCnt);
  T_CHECK(BF_RPC_CHAT_MSG_CONTINUE == g_u32LastPeerLinkID);
  T_CHECK(NULL == strstr(g_acLastPeerJson, "\"conv_id\""));
  T_CHECK(NULL == strstr(g_acLastPeerJson, "\"bot_id\""));
  T_CHECK(NULL == strstr(g_acLastPeerJson, "9999999999999"));
  T_CHECK(1u == count_substr(g_acLastPeerJson, "\"target_turn_started_ms\":1700000100000"));
  T_CHECK(1u == count_substr(g_acLastPeerJson, "\"target_turn_started_ms\""));

  /* Case 4b: Ruling 2 fallback — canonical UID absent in Follower DB -> STILL forwards without ts
   */
  g_u32PeerTxCnt = 0u;
  g_acLastPeerJson[0] = '\0';
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":98344,\"bot_id\":56,\"target_turn_uid\":\"%s\"}", UID_UNSYNCED_MISS);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  while ((0u == g_u32PeerTxCnt) && (stRpc.iPending > 0))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  T_CHECK(1u == g_u32PeerTxCnt);
  T_CHECK(BF_RPC_CHAT_MSG_CONTINUE == g_u32LastPeerLinkID);
  T_CHECK(NULL == strstr(g_acLastPeerJson, "\"target_turn_started_ms\""));
  T_CHECK(NULL != strstr(g_acLastPeerJson, UID_UNSYNCED_MISS));

  bf_svc_sync_transport_stop();
  bf_api_local_rpc_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  memset(&g_stCluster, 0, sizeof(g_stCluster));
  (void)dm_fs_rm_rf(acDir);
  (void)printf(
      "[PASS] Case 4: Follower proxy attaches target_turn_started_ms & missing-DB fallback\n");
}

int main(void)
{
  dm_set_loop_thread();
  dm_mem_tag_init();
  test_primary_failover_and_remote_orphan();
  test_follower_proxy_continue_attaches_started_ms();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  T_CHECK(0 == dm_loop_close(dm_default_loop()));
  dm_mem_dump();
  T_CHECK(0u == dm_mem_leaked_bytes());
  (void)printf("[ALL PASS] test_bf1135_continue_failover (leaked_bytes=0)\n");
  return 0;
}
