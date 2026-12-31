/**
 ******************************************************************************
 * @file    test_bf847_exec_switch_immediate_route.c
 * @brief   Prod P1 S4-3 real-wiring CTest: BF-847 Pillars 1-4 + F2 wait_idle
 *          bAllowAutoDispatch Step D gate + direct-6427 ERROR suppression +
 *          F1 6410 stale-epoch (-209004) fence (0B leak).
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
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
extern uint32 sched_active_count(dm_in bf_sched_scope_et eScope);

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

typedef struct bot_row_job
{
  int iPending;
  int iRc;
  int64 i64BotID;
  char acExecDev[64];
  int64 i64Epoch;
  char acName[128];
} bot_row_job_st;

typedef struct wait_rpc
{
  int iPending;
  int iRc;
  char acJson[8192];
} wait_rpc_st;

typedef struct idle_wait
{
  int iPending;
  int iRc;
  bool_t bSwitchedAndWoke;
} idle_wait_st;

typedef struct peer_tx_cap
{
  uint32 u32Count;
  char acLastDst[64];
  uint32 u32LastLinkID;
  char acLastJson[2048];
} peer_tx_cap_st;

static peer_tx_cap_st g_stPeerTx;
static uint32 g_u32DiscardCnt = 0u;
static char g_acDiscardOldDev[64];
static int64 g_i64DiscardEpoch = 0;
static uint32 g_u32WakeCnt = 0u;
static bool_t g_bForceRunning = DM_FALSE;
static uint32 g_u32ForceQueued = 0u;
static uint32 g_u32DispatchCnt = 0u;
static int64 g_i64DispatchTurnID = 0;
static char g_acDispatchExecDev[64];
static int64 g_i64DispatchEpoch = 0;
static bf_cluster_bot_get_fn g_pfProdBotGet = NULL;
static bf_cluster_bot_wake_queued_fn g_pfProdBotWake = NULL;
static bf_cluster_sync_flush_all_fn g_pfProdFlushSync = NULL;
static int g_iFlushTestMode = 0; /* 0=prod, 1=async_15ms_first, 2=defer_after_tmo */
static bf_cluster_sync_flush_done_fn g_pfDeferredFlushDone = NULL;
static void *g_pvDeferredFlushUser = NULL;
static bool_t g_bAutoReply6427 = DM_FALSE;
static char g_acAutoReply6427Json[512];

static void send_sync_rpc_resp(dm_in const char *pcPeerID, dm_in uint32 u32ReqID, dm_in int iRc,
                               dm_in const char *pcJson)
{
  uint8 au8Resp[768];
  size_t uSrcL = strlen(pcPeerID);
  size_t uDstL = strlen(g_stSync.acLocalDevID);
  size_t uRLen = (NULL != pcJson) ? strlen(pcJson) : 0u;
  int32 i32Rc = (int32)iRc;

  au8Resp[0] = (uint8)((u32ReqID >> 24) & 0xFFu);
  au8Resp[1] = (uint8)((u32ReqID >> 16) & 0xFFu);
  au8Resp[2] = (uint8)((u32ReqID >> 8) & 0xFFu);
  au8Resp[3] = (uint8)(u32ReqID & 0xFFu);
  au8Resp[4] = (uint8)(((uint32)i32Rc >> 24) & 0xFFu);
  au8Resp[5] = (uint8)(((uint32)i32Rc >> 16) & 0xFFu);
  au8Resp[6] = (uint8)(((uint32)i32Rc >> 8) & 0xFFu);
  au8Resp[7] = (uint8)((uint32)i32Rc & 0xFFu);
  au8Resp[8] = (uint8)uSrcL;
  au8Resp[9] = (uint8)uDstL;
  memcpy(au8Resp + 10u, pcPeerID, uSrcL);
  memcpy(au8Resp + 10u + uSrcL, g_stSync.acLocalDevID, uDstL);
  if (uRLen > 0u)
    memcpy(au8Resp + 10u + uSrcL + uDstL, pcJson, uRLen);
  sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, au8Resp,
                     (uint32)(10u + uSrcL + uDstL + uRLen));
}

static void evict_bot_cache_entry(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    if (g_stBfChatMgr.astExecCache[u32I].bUsed &&
        (g_stBfChatMgr.astExecCache[u32I].i64BotID == i64BotID))
    {
      memset(&g_stBfChatMgr.astExecCache[u32I], 0, sizeof(g_stBfChatMgr.astExecCache[u32I]));
    }
  }
}

typedef struct mirror_wait
{
  int iPending;
  int iRc;
  int64 i64NewEpoch;
  char acSnapExec[64];
  int64 i64SnapEpoch;
  int iSnapGetRc;
  int64 i64BotID;
} mirror_wait_st;

static void on_mirror_done(dm_in int iRc, dm_in int64 i64NewEpoch, dm_io void *pvU)
{
  mirror_wait_st *pstW = (mirror_wait_st *)pvU;
  pstW->iRc = iRc;
  pstW->i64NewEpoch = i64NewEpoch;
  pstW->iSnapGetRc = bf_chat_bot_get_exec_info(
      pstW->i64BotID, pstW->acSnapExec, sizeof(pstW->acSnapExec), &pstW->i64SnapEpoch, NULL, 0u);
  pstW->iPending = 0;
}

static void on_fast_flush_tmo(dm_in const bf_sched_fire_ctx_st *pstFire, dm_io void *pvU)
{
  bf_cluster_sync_flush_done_fn pfDone = g_pfDeferredFlushDone;
  void *pvUser = g_pvDeferredFlushUser;
  (void)pstFire;
  (void)pvU;
  g_pfDeferredFlushDone = NULL;
  g_pvDeferredFlushUser = NULL;
  if (NULL != pfDone)
    pfDone(DM_OK, pvUser);
}

static int wrap_flush_sync_all(dm_in bf_cluster_sync_flush_done_fn pfDone, dm_io void *pvDoneUser,
                               dm_io void *pvUser)
{
  if (1 == g_iFlushTestMode)
  {
    bf_sched_job_req_st stJ;
    memset(&stJ, 0, sizeof(stJ));
    stJ.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stJ.u32DelayMs = 15u;
    stJ.pfCb = on_fast_flush_tmo;
    g_pfDeferredFlushDone = pfDone;
    g_pvDeferredFlushUser = pvDoneUser;
    return sched_schedule(&stJ, NULL);
  }
  if (2 == g_iFlushTestMode)
  {
    g_pfDeferredFlushDone = pfDone;
    g_pvDeferredFlushUser = pvDoneUser;
    return DM_OK;
  }
  return g_pfProdFlushSync(pfDone, pvDoneUser, pvUser);
}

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
  uint32 u32PayLen = 0u, u32Off = 0u, u32JLen = 0u;
  (void)pvUser;
  if ((BF_CHAN_ID_RPC != u8ChanID) || (u32Len < DM_FRAME_HEAD))
    return DM_OK;
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
    return DM_OK;
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  if ((u32PayLen < 10u) || (DM_FRAME_HEAD + u32PayLen > u32Len))
    return DM_OK;
  u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
  if (u32Off > u32PayLen)
    return DM_OK;
  g_stPeerTx.u32Count++;
  bf_str_copy(g_stPeerTx.acLastDst, sizeof(g_stPeerTx.acLastDst), pcPeerID);
  g_stPeerTx.u32LastLinkID = rd_u32_be(pu8Pay + 4u);
  u32JLen = u32PayLen - u32Off;
  if (u32JLen >= sizeof(g_stPeerTx.acLastJson))
    u32JLen = (uint32)(sizeof(g_stPeerTx.acLastJson) - 1u);
  memcpy(g_stPeerTx.acLastJson, pu8Pay + u32Off, u32JLen);
  g_stPeerTx.acLastJson[u32JLen] = '\0';
  if ((DM_TRUE == g_bAutoReply6427) && (BF_RPC_BOT_EXEC_DEVICE_SWITCH == g_stPeerTx.u32LastLinkID))
  {
    uint32 u32ReqID = rd_u32_be(pu8Pay);
    send_sync_rpc_resp(pcPeerID, u32ReqID, DM_OK, g_acAutoReply6427Json);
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
    return DM_IO;
  pump_until(&stJ.iPending, 4000u);
  return stJ.iRc;
}

static int read_bot_row_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  bot_row_job_st *pstJ = (bot_row_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "SELECT exec_device_id, bind_epoch, name FROM chat_bot WHERE id=?1;",
                       &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, pstJ->i64BotID);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    bf_str_copy(pstJ->acExecDev, sizeof(pstJ->acExecDev), dm_db_col_text(pstS, 0));
    pstJ->i64Epoch = dm_db_col_int64(pstS, 1);
    bf_str_copy(pstJ->acName, sizeof(pstJ->acName), dm_db_col_text(pstS, 2));
  }
  else
    iRc = DM_NOT_FOUND;
  dm_db_finalize(pstS);
  return iRc;
}
static void read_bot_row_done(dm_in int iRc, dm_io void *pvU)
{
  bot_row_job_st *pstJ = (bot_row_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}
static int read_bot_row(dm_in int64 i64BotID, dm_out bot_row_job_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->iPending = 1;
  pstOut->i64BotID = i64BotID;
  if (DM_OK != dm_db_submit(read_bot_row_fn, read_bot_row_done, pstOut))
    return DM_IO;
  pump_until(&pstOut->iPending, 4000u);
  return pstOut->iRc;
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  wait_rpc_st *pstW = (wait_rpc_st *)pvU;
  size_t uCopy = (uLen < sizeof(pstW->acJson)) ? uLen : (sizeof(pstW->acJson) - 1u);
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
    memcpy(pstW->acJson, pcJson, uCopy);
  pstW->acJson[uCopy] = '\0';
  pstW->iPending = 0;
}

static int rpc_call_sync(dm_in uint32 u32Role, dm_in uint32 u32LinkID, dm_in const char *pcReq,
                         dm_out wait_rpc_st *pstOut)
{
  int iRc = DM_OK;
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->iPending = 1;
  iRc = bf_api_local_rpc_dispatch_async(u32Role, 0u, u32LinkID, pcReq, strlen(pcReq), on_rpc_done,
                                        pstOut);
  if (DM_OK != iRc)
    return iRc;
  pump_until(&pstOut->iPending, 4000u);
  return pstOut->iRc;
}

static void on_idle_done(dm_in int iRc, dm_in bool_t bSwitchedAndWoke, dm_io void *pvU)
{
  idle_wait_st *pstW = (idle_wait_st *)pvU;
  pstW->iRc = iRc;
  pstW->bSwitchedAndWoke = bSwitchedAndWoke;
  pstW->iPending = 0;
}

static int wrap_bot_get(dm_in int64 i64BotID, dm_out bf_cluster_bot_info_st *pstOut,
                        dm_io void *pvUser)
{
  int iRc = g_pfProdBotGet(i64BotID, pstOut, pvUser);
  if (DM_OK == iRc)
  {
    if (DM_TRUE == g_bForceRunning)
      pstOut->bTurnRunning = DM_TRUE;
    if (g_u32ForceQueued > 0u)
      pstOut->u32QueuedCount = g_u32ForceQueued;
  }
  return iRc;
}

static int wrap_bot_wake(dm_in int64 i64BotID, dm_out uint32 *pu32Disp, dm_io void *pvUser)
{
  g_u32WakeCnt++;
  return g_pfProdBotWake(i64BotID, pu32Disp, pvUser);
}

static void on_discard_slot(dm_in int64 i64BotID, dm_in const char *pcOldDev,
                            dm_in int64 i64NewEpoch, dm_io void *pvUser)
{
  (void)i64BotID;
  (void)pvUser;
  g_u32DiscardCnt++;
  bf_str_copy(g_acDiscardOldDev, sizeof(g_acDiscardOldDev), pcOldDev ? pcOldDev : "");
  g_i64DiscardEpoch = i64NewEpoch;
}

static void on_chat_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL == pstDisp)
    return;
  g_u32DispatchCnt++;
  g_i64DispatchTurnID = pstDisp->i64TurnID;
  bf_str_copy(g_acDispatchExecDev, sizeof(g_acDispatchExecDev), pstDisp->acExecDeviceID);
  g_i64DispatchEpoch = pstDisp->i64BindEpoch;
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
  bf_str_copy(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson),
              "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"agy\"}]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  memset(&stNode, 0, sizeof(stNode));
  bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev-win-follower");
  bf_str_copy(stNode.acName, sizeof(stNode.acName), "PowerPC");
  bf_str_copy(stNode.acOs, sizeof(stNode.acOs), "windows");
  bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stNode.bOnline = DM_TRUE;
  bf_str_copy(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson),
              "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"agy.exe\"}]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
      "VALUES(1,'proj-847','Proj847',%lld,%lld);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,bind_epoch,created_ms,"
      "updated_ms) VALUES(847,'bot-bf847',1,'Director124','dev-mac-primary',1,%lld,%lld);"
      "INSERT INTO chat_bot_device_binding(bot_id,device_id,vendor,model,enabled,updated_ms) "
      "VALUES(847,'dev-mac-primary','agy','gemini',1,%lld);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
      "VALUES(201,'conv-bf847',1,'dm_human','BF847Conv',%lld,%lld);"
      "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES(201,847,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  bf_chat__cache_upsert(847, "bot-bf847", 1, "dev-mac-primary", 1, "agy");
  return 0;
}

static int case_t1_atomic_commit_and_immediate_route(void)
{
  wait_rpc_st stR;
  bot_row_job_st stRow;
  char acExec[64] = "";
  int64 i64Ep = 0;

  g_u32DiscardCnt = 0u;
  g_u32DispatchCnt = 0u;
  ASSERT_EQ(rpc_call_sync(DM_ROLE_UI, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                          "{\"bot_id\":847,\"target_device_id\":\"dev-win-follower\","
                          "\"expected_bind_epoch\":1,\"mode\":\"reject\"}",
                          &stR),
            DM_OK);
  ASSERT_TRUE(NULL != strstr(stR.acJson, "\"state\":\"committed\""));
  ASSERT_TRUE(NULL != strstr(stR.acJson, "\"bind_epoch\":2"));
  ASSERT_EQ(g_u32DiscardCnt, 1u);
  ASSERT_TRUE(0 == strcmp(g_acDiscardOldDev, "dev-mac-primary"));
  ASSERT_EQ(g_i64DiscardEpoch, 2);

  /* Immediately upon reply: both RAM cache & SQLite MUST reflect new target */
  ASSERT_EQ(bf_chat_bot_get_exec_info(847, acExec, sizeof(acExec), &i64Ep, NULL, 0u), DM_OK);
  ASSERT_TRUE(0 == strcmp(acExec, "dev-win-follower"));
  ASSERT_EQ(i64Ep, 2);
  ASSERT_EQ(read_bot_row(847, &stRow), DM_OK);
  ASSERT_TRUE(0 == strcmp(stRow.acExecDev, "dev-win-follower"));
  ASSERT_EQ(stRow.i64Epoch, 2);

  /* Immediate 5910 routes straight to dev-win-follower (bind_epoch=2) */
  ASSERT_EQ(rpc_call_sync(DM_ROLE_UI, BF_RPC_CHAT_MSG_SEND,
                          "{\"conv_id\":201,\"body_text\":\"hello after switch\"}", &stR),
            DM_OK);
  pump_until(NULL, 80u);
  ASSERT_EQ(g_u32DispatchCnt, 1u);
  ASSERT_TRUE(0 == strcmp(g_acDispatchExecDev, "dev-win-follower"));
  ASSERT_EQ(g_i64DispatchEpoch, 2);
  if (g_i64DispatchTurnID > 0)
  {
    ASSERT_EQ(bf_chat_turn_finish(g_i64DispatchTurnID, 201, 847, "ok", "{}", "done", NULL, NULL),
              DM_OK);
    pump_until(NULL, 80u);
  }
  printf(
      "  [PASS] T1: Primary 6427 atomic commit-before-reply + pfDiscardSlot + immediate route\n");
  return 0;
}

static int case_t2_follower_monotonic_mirror(void)
{
  bot_row_job_st stRow;
  mirror_wait_st stMW;
  char acExec[64] = "";
  int64 i64Ep = 0;
  uint64 u64T0 = 0u, u64ElapsedMs = 0u;

  /* 1) Winning mirror commit: BOTH RAM cache & SQLite MUST reflect winner BEFORE cb returns */
  memset(&stMW, 0, sizeof(stMW));
  stMW.iPending = 1;
  stMW.i64BotID = 847;
  u64T0 = (uint64)bf_now_mono_ms();
  ASSERT_EQ(bf_cluster_bot_apply_remote_commit(847, "dev-mac-primary", 3, on_mirror_done, &stMW),
            DM_OK);
  pump_until(&stMW.iPending, 2000u);
  u64ElapsedMs = (uint64)bf_now_mono_ms() - u64T0;
  ASSERT_EQ(stMW.iPending, 0);
  ASSERT_EQ(stMW.iRc, DM_OK);
  ASSERT_EQ(stMW.iSnapGetRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stMW.acSnapExec, "dev-mac-primary"));
  ASSERT_EQ(stMW.i64SnapEpoch, 3);
  /* 0ms post-reply wait: SQLite row is ALREADY durable! */
  ASSERT_EQ(read_bot_row(847, &stRow), DM_OK);
  ASSERT_TRUE(0 == strcmp(stRow.acExecDev, "dev-mac-primary"));
  ASSERT_EQ(stRow.i64Epoch, 3);

  /* 2) Stale mirror commit (epoch=2) must NOT regress RAM or SQLite (0ms post-reply wait) */
  memset(&stMW, 0, sizeof(stMW));
  stMW.iPending = 1;
  stMW.i64BotID = 847;
  ASSERT_EQ(bf_cluster_bot_apply_remote_commit(847, "dev-win-follower", 2, on_mirror_done, &stMW),
            DM_OK);
  pump_until(&stMW.iPending, 2000u);
  ASSERT_EQ(stMW.iPending, 0);
  ASSERT_EQ(stMW.iRc, DM_OK);
  ASSERT_EQ(stMW.iSnapGetRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stMW.acSnapExec, "dev-mac-primary"));
  ASSERT_EQ(stMW.i64SnapEpoch, 3);
  ASSERT_EQ(read_bot_row(847, &stRow), DM_OK);
  ASSERT_TRUE(0 == strcmp(stRow.acExecDev, "dev-mac-primary"));
  ASSERT_EQ(stRow.i64Epoch, 3);

  /* 3) Cold cache + stale mirror populates RAM cache with WINNING DB tuple (dev-mac-primary, 3) */
  evict_bot_cache_entry(847);
  ASSERT_EQ(bf_chat_bot_get_exec_info(847, acExec, sizeof(acExec), &i64Ep, NULL, 0u), DM_NOT_FOUND);
  memset(&stMW, 0, sizeof(stMW));
  stMW.iPending = 1;
  stMW.i64BotID = 847;
  ASSERT_EQ(bf_cluster_bot_apply_remote_commit(847, "dev-win-follower", 2, on_mirror_done, &stMW),
            DM_OK);
  pump_until(&stMW.iPending, 2000u);
  ASSERT_EQ(stMW.iPending, 0);
  ASSERT_EQ(stMW.iRc, DM_OK);
  ASSERT_EQ(stMW.iSnapGetRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stMW.acSnapExec, "dev-mac-primary"));
  ASSERT_EQ(stMW.i64SnapEpoch, 3);
  printf(
      "  [PASS] T2: Follower sync-DB monotonic mirror (%llu ms, 0ms post-cb wait, cold-cache OK)\n",
      (unsigned long long)u64ElapsedMs);
  return 0;
}

typedef struct apply_delta_job
{
  int iPending;
  int iRc;
  char acPayload[1024];
} apply_delta_job_st;

static uint64 g_u64DeltaSeq = 1u;

static int apply_delta_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  apply_delta_job_st *pstJ = (apply_delta_job_st *)pvU;
  char acFrame[1536];
  int iLen = snprintf(acFrame, sizeof(acFrame),
                      "{\"epoch\":1,\"seq\":%llu,\"items\":[{\"entity_type\":\"bot\","
                      "\"uid\":\"bot-bf847\",\"op\":\"put\",\"payload\":%s}]}",
                      (unsigned long long)(g_u64DeltaSeq++), pstJ->acPayload);
  if ((iLen <= 0) || ((size_t)iLen >= sizeof(acFrame)))
    return DM_OVERFLOW;
  return sync_apply_delta_frame(pstDb, "dev-win-follower", acFrame, (size_t)iLen);
}
static void apply_delta_done(dm_in int iRc, dm_io void *pvU)
{
  apply_delta_job_st *pstJ = (apply_delta_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}
static int inject_bot_delta(dm_in const char *pcExecDev, dm_in int64 i64Epoch,
                            dm_in int64 i64UpdatedMs)
{
  apply_delta_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  (void)snprintf(stJ.acPayload, sizeof(stJ.acPayload),
                 "{\"proj_uid\":\"proj-847\",\"name\":\"Director124\","
                 "\"exec_device_id\":\"%s\",\"bind_epoch\":%lld,\"updated_ms\":%lld,"
                 "\"bindings_json\":\"[]\"}",
                 pcExecDev, (long long)i64Epoch, (long long)i64UpdatedMs);
  if (DM_OK != dm_db_submit(apply_delta_fn, apply_delta_done, &stJ))
    return DM_IO;
  pump_until(&stJ.iPending, 4000u);
  {
    bf__sync_entity_st *pstEnt = sync__find_entity("bot");
    if ((NULL != pstEnt) && (NULL != pstEnt->stReg.pfAfterCommit))
      pstEnt->stReg.pfAfterCommit(1u, pstEnt->stReg.pvCtx);
  }
  bf_cluster_on_sync_applied("bot", 1u, NULL);
  return stJ.iRc;
}

static int case_t3_zero_lww_stale_delta_revert(void)
{
  bot_row_job_st stRow;
  char acExec[64] = "";
  int64 i64Ep = 0;
  int64 i64Now = bf_now_utc_ms();

  /* Advance to (dev-win-follower, epoch=4) first */
  ASSERT_EQ(inject_bot_delta("dev-win-follower", 4, i64Now), DM_OK);
  ASSERT_EQ(bf_chat_bot_get_exec_info(847, acExec, sizeof(acExec), &i64Ep, NULL, 0u), DM_OK);
  ASSERT_TRUE(0 == strcmp(acExec, "dev-win-follower"));
  ASSERT_EQ(i64Ep, 4);

  /* Stale epoch=3 with future updated_ms MUST be rejected */
  ASSERT_EQ(inject_bot_delta("dev-mac-primary", 3, i64Now + 60000LL), DM_OK);
  ASSERT_EQ(bf_chat_bot_get_exec_info(847, acExec, sizeof(acExec), &i64Ep, NULL, 0u), DM_OK);
  ASSERT_TRUE(0 == strcmp(acExec, "dev-win-follower"));
  ASSERT_EQ(i64Ep, 4);
  ASSERT_EQ(read_bot_row(847, &stRow), DM_OK);
  ASSERT_TRUE(0 == strcmp(stRow.acExecDev, "dev-win-follower"));
  ASSERT_EQ(stRow.i64Epoch, 4);

  /* Equal epoch=4 with future updated_ms MUST ALSO NOT overwrite winner */
  ASSERT_EQ(inject_bot_delta("dev-mac-primary", 4, i64Now + 120000LL), DM_OK);
  ASSERT_EQ(bf_chat_bot_get_exec_info(847, acExec, sizeof(acExec), &i64Ep, NULL, 0u), DM_OK);
  ASSERT_TRUE(0 == strcmp(acExec, "dev-win-follower"));
  ASSERT_EQ(i64Ep, 4);
  ASSERT_EQ(read_bot_row(847, &stRow), DM_OK);
  ASSERT_TRUE(0 == strcmp(stRow.acExecDev, "dev-win-follower"));
  ASSERT_EQ(stRow.i64Epoch, 4);

  /* Higher epoch=5 cleanly advances both DB & RAM cache */
  ASSERT_EQ(inject_bot_delta("dev-mac-primary", 5, i64Now + 1000LL), DM_OK);
  ASSERT_EQ(bf_chat_bot_get_exec_info(847, acExec, sizeof(acExec), &i64Ep, NULL, 0u), DM_OK);
  ASSERT_TRUE(0 == strcmp(acExec, "dev-mac-primary"));
  ASSERT_EQ(i64Ep, 5);
  printf("  [PASS] T3: chat_sync__bot_apply_db strict bind_epoch monotonicity (0 LWW revert)\n");
  return 0;
}

static int case_t4_follower_5900_5902_proxy_and_fail_closed(void)
{
  wait_rpc_st stR;
  bot_row_job_st stRow;
  bf_cluster_role_et eSavedRole = g_stCluster.stStatus.eRole;
  char acSavedPrim[64];
  bf_str_copy(acSavedPrim, sizeof(acSavedPrim), g_stCluster.stStatus.acPrimaryDeviceID);

  /* Simulate Follower with Primary OFFLINE -> fail closed -209007, 0 local mutation */
  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev-win-follower");
  g_stSync.bIsPrimary = DM_FALSE;
  bf_str_copy(g_stSync.acPrimaryDevID, sizeof(g_stSync.acPrimaryDevID), "dev-win-follower");
  sync_peer_set_authed("dev-win-follower", DM_FALSE);

  ASSERT_EQ(rpc_call_sync(DM_ROLE_UI, BF_RPC_CHAT_BOT_UPDATE,
                          "{\"id\":847,\"name\":\"OfflineMut\"}", &stR),
            BF_CLUSTER_E_DEVICE_OFFLINE);
  ASSERT_EQ(rpc_call_sync(DM_ROLE_UI, BF_RPC_CHAT_BOT_BIND_DEVICE,
                          "{\"bot_id\":847,\"device_id\":\"dev-mac-primary\",\"vendor\":\"agy\"}",
                          &stR),
            BF_CLUSTER_E_DEVICE_OFFLINE);
  ASSERT_EQ(read_bot_row(847, &stRow), DM_OK);
  ASSERT_TRUE(0 == strcmp(stRow.acName, "Director124"));

  /* Simulate Follower with Primary ONLINE -> proxies with bot_uid & strips local id/bot_id */
  memset(&g_stPeerTx, 0, sizeof(g_stPeerTx));
  ASSERT_EQ(sync_peer_register("dev-win-follower", NULL, DM_TRUE, peer_tx_hook, NULL), DM_OK);
  sync_peer_set_authed("dev-win-follower", DM_TRUE);
  {
    const char *pcU = "{\"id\":847,\"name\":\"ProxiedName\"}";
    const char *pcB = "{\"bot_id\":847,\"device_id\":\"dev-mac-primary\",\"model\":\"gemini-2\"}";
    wait_rpc_st stW1, stW2;
    memset(&stW1, 0, sizeof(stW1));
    stW1.iPending = 1;
    ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_UPDATE, pcU,
                                              strlen(pcU), on_rpc_done, &stW1),
              DM_OK);
    ASSERT_EQ(g_stPeerTx.u32Count, 1u);
    ASSERT_EQ(g_stPeerTx.u32LastLinkID, BF_RPC_CHAT_BOT_UPDATE);
    ASSERT_TRUE(NULL != strstr(g_stPeerTx.acLastJson, "\"bot_uid\":\"bot-bf847\""));
    ASSERT_TRUE(NULL == strstr(g_stPeerTx.acLastJson, "\"id\":"));

    memset(&stW2, 0, sizeof(stW2));
    stW2.iPending = 1;
    ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_BIND_DEVICE, pcB,
                                              strlen(pcB), on_rpc_done, &stW2),
              DM_OK);
    ASSERT_EQ(g_stPeerTx.u32Count, 2u);
    ASSERT_EQ(g_stPeerTx.u32LastLinkID, BF_RPC_CHAT_BOT_BIND_DEVICE);
    ASSERT_TRUE(NULL != strstr(g_stPeerTx.acLastJson, "\"bot_uid\":\"bot-bf847\""));
    ASSERT_TRUE(NULL == strstr(g_stPeerTx.acLastJson, "\"bot_id\":"));
    sync_peer_disconnect("dev-win-follower");
    pump_until(NULL, 20u);
  }

  /* Restore Primary & verify proxied bot_uid-only 5900/5902 resolves local id cleanly */
  g_stCluster.stStatus.eRole = eSavedRole;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), acSavedPrim);
  g_stSync.bIsPrimary = DM_TRUE;
  bf_str_copy(g_stSync.acPrimaryDevID, sizeof(g_stSync.acPrimaryDevID), "dev-mac-primary");
  ASSERT_EQ(rpc_call_sync(DM_ROLE_UI, BF_RPC_CHAT_BOT_UPDATE,
                          "{\"bot_uid\":\"bot-bf847\",\"name\":\"PeerUpdated\"}", &stR),
            DM_OK);
  ASSERT_EQ(read_bot_row(847, &stRow), DM_OK);
  ASSERT_TRUE(0 == strcmp(stRow.acName, "PeerUpdated"));
  ASSERT_EQ(stRow.i64Epoch, 5);
  ASSERT_EQ(rpc_call_sync(
                DM_ROLE_UI, BF_RPC_CHAT_BOT_BIND_DEVICE,
                "{\"bot_uid\":\"bot-bf847\",\"device_id\":\"dev-mac-primary\",\"model\":\"m2\"}",
                &stR),
            DM_OK);
  ASSERT_EQ(rpc_call_sync(DM_ROLE_UI, BF_RPC_CHAT_BOT_UPDATE,
                          "{\"bot_uid\":\"bot-unknown-uid\",\"name\":\"NoOp\"}", &stR),
            DM_NOT_FOUND);
  printf("  [PASS] T4: Follower 5900/5902 proxy (-209007 offline, bot_uid forward + peer apply)\n");
  return 0;
}

static int case_t5_stale_epoch_never_swallowed(void)
{
  wait_rpc_st stR;
  ASSERT_EQ(exec_sql_sync("UPDATE chat_bot SET bind_epoch=9 WHERE id=847;"), DM_OK);
  /* RAM cache still holds bind_epoch=5 -> SQLite WHERE bind_epoch=5 updates 0 rows! */
  g_u32DiscardCnt = 0u;
  g_u32WakeCnt = 0u;
  ASSERT_EQ(rpc_call_sync(DM_ROLE_UI, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                          "{\"bot_id\":847,\"target_device_id\":\"dev-win-follower\","
                          "\"expected_bind_epoch\":5,\"mode\":\"reject\"}",
                          &stR),
            BF_CLUSTER_E_STALE_EPOCH);
  ASSERT_EQ(g_u32DiscardCnt, 0u);
  ASSERT_EQ(g_u32WakeCnt, 0u);
  /* Realign cache to DB epoch=9 for T6 */
  bf_chat__cache_upsert(847, "bot-bf847", 1, "dev-mac-primary", 9, "agy");
  printf("  [PASS] T5: STALE_EPOCH (-209004) propagated (0 swallowed commit, 0 discard/wake)\n");
  return 0;
}

static int case_t6_wait_idle_and_f2_allow_auto_dispatch_gate(void)
{
  wait_rpc_st stR;
  idle_wait_st stIW;
  bf_push_presence_set_st stPres;

  /* T6a: wait_idle + bAllowAutoDispatch=DM_FALSE (status=error) -> commits switch, 0 wake! */
  g_bForceRunning = DM_TRUE;
  g_u32ForceQueued = 1u;
  ASSERT_EQ(rpc_call_sync(DM_ROLE_UI, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                          "{\"bot_id\":847,\"target_device_id\":\"dev-win-follower\","
                          "\"mode\":\"wait_idle\"}",
                          &stR),
            DM_OK);
  ASSERT_TRUE(NULL != strstr(stR.acJson, "\"state\":\"pending\""));

  g_bForceRunning = DM_FALSE;
  g_u32DiscardCnt = 0u;
  g_u32WakeCnt = 0u;
  memset(&stIW, 0, sizeof(stIW));
  stIW.iPending = 1;
  ASSERT_EQ(bf_cluster_on_bot_turn_idle_async(847, DM_FALSE, on_idle_done, &stIW), DM_OK);
  pump_until(&stIW.iPending, 4000u);
  ASSERT_EQ(stIW.iRc, DM_OK);
  ASSERT_EQ(stIW.bSwitchedAndWoke, DM_FALSE);
  ASSERT_EQ(g_u32DiscardCnt, 1u);
  ASSERT_EQ(g_u32WakeCnt, 0u);

  /* T6b: wait_idle + bAllowAutoDispatch=DM_TRUE (normal done) -> commits switch + 1 wake! */
  g_bForceRunning = DM_TRUE;
  ASSERT_EQ(rpc_call_sync(DM_ROLE_UI, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                          "{\"bot_id\":847,\"target_device_id\":\"dev-mac-primary\","
                          "\"mode\":\"wait_idle\"}",
                          &stR),
            DM_OK);
  ASSERT_TRUE(NULL != strstr(stR.acJson, "\"state\":\"pending\""));

  g_bForceRunning = DM_FALSE;
  g_u32DiscardCnt = 0u;
  g_u32WakeCnt = 0u;
  memset(&stIW, 0, sizeof(stIW));
  stIW.iPending = 1;
  ASSERT_EQ(bf_cluster_on_bot_turn_idle_async(847, DM_TRUE, on_idle_done, &stIW), DM_OK);
  pump_until(&stIW.iPending, 4000u);
  ASSERT_EQ(stIW.iRc, DM_OK);
  ASSERT_EQ(stIW.bSwitchedAndWoke, DM_TRUE);
  ASSERT_EQ(g_u32DiscardCnt, 1u);
  ASSERT_EQ(g_u32WakeCnt, 1u);

  /* T6c: Direct 6427 while bot presence == BF_BOT_ST_ERROR -> commits switch, 0 wake! */
  memset(&stPres, 0, sizeof(stPres));
  stPres.i64BotID = 847;
  stPres.eState = BF_BOT_ST_ERROR;
  ASSERT_EQ(push_presence_set(&stPres), DM_OK);
  g_u32WakeCnt = 0u;
  ASSERT_EQ(rpc_call_sync(DM_ROLE_UI, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                          "{\"bot_id\":847,\"target_device_id\":\"dev-win-follower\","
                          "\"mode\":\"reject\"}",
                          &stR),
            DM_OK);
  ASSERT_TRUE(NULL != strstr(stR.acJson, "\"state\":\"committed\""));
  ASSERT_EQ(g_u32WakeCnt, 0u);
  stPres.eState = BF_BOT_ST_IDLE;
  ASSERT_EQ(push_presence_set(&stPres), DM_OK);
  g_u32ForceQueued = 0u;
  printf("  [PASS] T6: F2 wait_idle bAllowAutoDispatch (FALSE=0 wake, TRUE=1 wake) + ERROR 6427\n");
  return 0;
}

typedef struct dig_test_job
{
  int iPending;
  int iRc;
  bf_sync_digest_st stDig1;
  bf_sync_digest_st stDig2;
  uint32 u32MissingDiff;
  uint32 u32DeletedDiff;
  uint32 u32MissingSame;
} dig_test_job_st;

static int dig_test_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  dig_test_job_st *pstJ = (dig_test_job_st *)pvU;
  bf__sync_entity_st *pstEnt = sync__find_entity("bot");
  int iRc = DM_OK;
  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfDigest))
    return DM_NOT_FOUND;
  iRc = pstEnt->stReg.pfDigest(pstDb, &pstJ->stDig1, pstEnt->stReg.pvCtx);
  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_exec(
      pstDb, "UPDATE chat_bot SET exec_device_id='dev-mac-primary', bind_epoch=99 WHERE id=847;");
  if (DM_OK != iRc)
    return iRc;
  iRc = pstEnt->stReg.pfDigest(pstDb, &pstJ->stDig2, pstEnt->stReg.pvCtx);
  if (DM_OK != iRc)
    return iRc;
  pstJ->stDig1.u64Epoch = 1u;
  pstJ->stDig2.u64Epoch = 1u;
  iRc = sync_reconcile_apply_digest_db(pstDb, "dev-mac-primary", &pstJ->stDig1,
                                       &pstJ->u32MissingDiff, &pstJ->u32DeletedDiff, NULL);
  if (DM_OK != iRc)
    return iRc;
  return sync_reconcile_apply_digest_db(pstDb, "dev-mac-primary", &pstJ->stDig2,
                                        &pstJ->u32MissingSame, NULL, NULL);
}
static void dig_test_done(dm_in int iRc, dm_io void *pvU)
{
  dig_test_job_st *pstJ = (dig_test_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int case_t7_state_aware_digest_and_t8_f1_stale_6410(void)
{
  dig_test_job_st stJ;
  wait_rpc_st stR;

  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  g_stSync.bIsPrimary = DM_FALSE;
  ASSERT_EQ(dm_db_submit(dig_test_fn, dig_test_done, &stJ), DM_OK);
  pump_until(&stJ.iPending, 4000u);
  g_stSync.bIsPrimary = DM_TRUE;
  ASSERT_EQ(stJ.iRc, DM_OK);
  ASSERT_EQ(stJ.stDig1.u32LiveCount, stJ.stDig2.u32LiveCount);
  ASSERT_TRUE(0 == strcmp(stJ.stDig1.pcLiveUidsJson, stJ.stDig2.pcLiveUidsJson));
  ASSERT_TRUE(0 != strcmp(stJ.stDig1.acSha256Hex, stJ.stDig2.acSha256Hex));
  ASSERT_EQ(stJ.u32MissingDiff, 1u);
  ASSERT_EQ(stJ.u32DeletedDiff, 0u);
  ASSERT_EQ(stJ.u32MissingSame, 0u);
  if (NULL != stJ.stDig1.pcLiveUidsJson)
    dm_free_tag(stJ.stDig1.pcLiveUidsJson);
  if (NULL != stJ.stDig2.pcLiveUidsJson)
    dm_free_tag(stJ.stDig2.pcLiveUidsJson);

  /* T8 (F1 cross-check): 6410 carrying stale bind_epoch (< current 12) returns -209004 */
  ASSERT_EQ(rpc_call_sync(DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE,
                          "{\"turn_id\":9001,\"conv_id\":201,\"bot_id\":847,"
                          "\"bind_epoch\":1,\"status\":\"done\",\"reply_text\":\"stale\"}",
                          &stR),
            BF_CLUSTER_E_STALE_EPOCH);
  printf("  [PASS] T7+T8: state-aware bot digest (u32Missing=1 on drift) + 6410 STALE_EPOCH\n");
  return 0;
}

typedef struct c1_sw_wait
{
  int iPending;
  uint32 u32ReplyCnt;
  int iRc;
  bf_bot_exec_switch_resp_st stResp;
} c1_sw_wait_st;

static void on_c1_sw_done(dm_in int iRc, dm_in const bf_bot_exec_switch_resp_st *pstResp,
                          dm_io void *pvU)
{
  c1_sw_wait_st *pstW = (c1_sw_wait_st *)pvU;
  pstW->u32ReplyCnt++;
  pstW->iRc = iRc;
  if (NULL != pstResp)
    pstW->stResp = *pstResp;
  pstW->iPending = 0;
}

static int case_t9_c1_flush_completion_lifetime_both_orders(void)
{
  bf_bot_exec_switch_req_st stReq;
  c1_sw_wait_st stW;
  bf_push_presence_set_st stPres;
  uint32 u32BaseTimers = 0u;
  size_t uMemBefore = 0u;
  char acCur[64] = "";
  int64 i64CurEp = 0;

  /* Align cache to T7 DB state (epoch=99, dev-mac-primary) & clear ERROR presence */
  bf_chat__cache_upsert(847, "bot-bf847", 1, "dev-mac-primary", 99, "agy");
  memset(&stPres, 0, sizeof(stPres));
  stPres.i64BotID = 847;
  stPres.eState = BF_BOT_ST_IDLE;
  ASSERT_EQ(push_presence_set(&stPres), DM_OK);
  g_bForceRunning = DM_FALSE;
  g_u32ForceQueued = 1u;
  ASSERT_EQ(bf_chat_bot_get_exec_info(847, acCur, sizeof(acCur), &i64CurEp, NULL, 0u), DM_OK);

  /* (a) Order 1: Flush finishes BEFORE 2000ms timer (15ms async flush) */
  pump_until(NULL, 80u); /* let any prior 50ms sync debounce settle */
  /* Disarm unrelated 1s idle-self-cancelling remote.watchdog before snapshotting baseline */
  (void)sched_cancel_key("remote.watchdog");
  u32BaseTimers = sched_active_count(BF_SCHED_SCOPE_LOCAL_ONLY);
  uMemBefore = dm_mem_leaked_bytes();
  g_u32DiscardCnt = 0u;
  g_u32WakeCnt = 0u;
  g_iFlushTestMode = 1;
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64BotID = 847;
  bf_str_copy(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID),
              (0 == strcmp(acCur, "dev-mac-primary")) ? "dev-win-follower" : "dev-mac-primary");
  stReq.bHasExpectedBindEpoch = DM_TRUE;
  stReq.i64ExpectedBindEpoch = i64CurEp;
  stReq.eMode = BF_SWITCH_MODE_REJECT;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(bf_cluster_bot_exec_device_switch_async(&stReq, on_c1_sw_done, &stW), DM_OK);
  pump_until(&stW.iPending, 1000u);
  ASSERT_EQ(stW.iPending, 0);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_EQ(stW.u32ReplyCnt, 1u);
  ASSERT_EQ(stW.stResp.i64BindEpoch, i64CurEp + 1);
  ASSERT_EQ(g_u32DiscardCnt, 1u);
  ASSERT_EQ(g_u32WakeCnt, 1u);
  pump_until(NULL, 80u); /* drain 50ms sync debounce timer */
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_LOCAL_ONLY), u32BaseTimers);

  /* (b) Order 2 (P0 UAF trigger): 2000ms timer fires BEFORE delayed flush callback completes */
  g_u32DiscardCnt = 0u;
  g_u32WakeCnt = 0u;
  g_pfDeferredFlushDone = NULL;
  g_pvDeferredFlushUser = NULL;
  g_iFlushTestMode = 2;
  uMemBefore = dm_mem_leaked_bytes();
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64BotID = 847;
  bf_str_copy(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID), acCur);
  stReq.bHasExpectedBindEpoch = DM_TRUE;
  stReq.i64ExpectedBindEpoch = i64CurEp + 1;
  stReq.eMode = BF_SWITCH_MODE_REJECT;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(bf_cluster_bot_exec_device_switch_async(&stReq, on_c1_sw_done, &stW), DM_OK);
  pump_until(&stW.iPending, 3500u);
  ASSERT_EQ(stW.iPending, 0);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_EQ(stW.u32ReplyCnt, 1u);
  ASSERT_EQ(stW.stResp.i64BindEpoch, i64CurEp + 2);
  ASSERT_EQ(g_u32DiscardCnt, 1u);
  ASSERT_EQ(g_u32WakeCnt, 1u);
  /* Pending flush callback MUST still own a live ref to ctx (no premature free / UAF!) */
  ASSERT_TRUE(NULL != g_pfDeferredFlushDone);
  ASSERT_TRUE(dm_mem_leaked_bytes() > uMemBefore);

  /* Now deliver the delayed flush completion -> late duplicate discarded, ctx freed cleanly */
  {
    bf_cluster_sync_flush_done_fn pfLate = g_pfDeferredFlushDone;
    void *pvLate = g_pvDeferredFlushUser;
    g_pfDeferredFlushDone = NULL;
    g_pvDeferredFlushUser = NULL;
    pfLate(DM_OK, pvLate);
  }
  ASSERT_EQ(stW.u32ReplyCnt, 1u);
  ASSERT_EQ(g_u32DiscardCnt, 1u);
  ASSERT_EQ(g_u32WakeCnt, 1u);
  pump_until(NULL, 80u);
  ASSERT_EQ(sched_active_count(BF_SCHED_SCOPE_LOCAL_ONLY), u32BaseTimers);

  g_iFlushTestMode = 0;
  g_u32ForceQueued = 0u;
  printf("  [PASS] T9: C1 dual-owner refcount BOTH orders (flush-first & delayed-flush-after-tmo, "
         "0 UAF)\n");
  return 0;
}

typedef struct c4_rpc_wait
{
  int iPending;
  int iRc;
  int64 i64BotID;
  char acSnapExec[64];
  int64 i64SnapEpoch;
  int iSnapGetRc;
  char acJson[2048];
} c4_rpc_wait_st;

static void on_c4_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                           dm_io void *pvU)
{
  c4_rpc_wait_st *pstW = (c4_rpc_wait_st *)pvU;
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uLen > 0u))
  {
    size_t uCp = (uLen < sizeof(pstW->acJson) - 1u) ? uLen : (sizeof(pstW->acJson) - 1u);
    memcpy(pstW->acJson, pcJson, uCp);
    pstW->acJson[uCp] = '\0';
  }
  pstW->iSnapGetRc = bf_chat_bot_get_exec_info(
      pstW->i64BotID, pstW->acSnapExec, sizeof(pstW->acSnapExec), &pstW->i64SnapEpoch, NULL, 0u);
  pstW->iPending = 0;
}

static int case_t10_c4_follower_6427_sync_mirror_before_reply(void)
{
  bf_cluster_role_et eSavedRole = g_stCluster.stStatus.eRole;
  char acSavedPrim[64];
  c4_rpc_wait_st stW;
  bot_row_job_st stRow;
  char acCur[64] = "";
  int64 i64BaseEp = 0;
  uint64 u64T0 = 0u, u64LatMs = 0u;
  const char *pcReq =
      "{\"bot_id\":847,\"target_device_id\":\"dev-win-follower\",\"mode\":\"reject\"}";

  bf_str_copy(acSavedPrim, sizeof(acSavedPrim), g_stCluster.stStatus.acPrimaryDeviceID);
  ASSERT_EQ(bf_chat_bot_get_exec_info(847, acCur, sizeof(acCur), &i64BaseEp, NULL, 0u), DM_OK);

  /* Switch local node to Follower pointing at online Primary dev-win-follower */
  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev-win-follower");
  g_stSync.bIsPrimary = DM_FALSE;
  bf_str_copy(g_stSync.acPrimaryDevID, sizeof(g_stSync.acPrimaryDevID), "dev-win-follower");
  ASSERT_EQ(sync_peer_register("dev-win-follower", NULL, DM_TRUE, peer_tx_hook, NULL), DM_OK);
  sync_peer_set_authed("dev-win-follower", DM_TRUE);
  g_bAutoReply6427 = DM_TRUE;

  /* (a) Winning warm-cache Follower 6427: DB & RAM tuple MUST match BEFORE reply returns */
  (void)snprintf(g_acAutoReply6427Json, sizeof(g_acAutoReply6427Json),
                 "{\"ok\":true,\"bot_id\":847,\"exec_device_id\":\"dev-win-follower\","
                 "\"bind_epoch\":%lld,\"state\":\"committed\",\"dispatched_queued\":0}",
                 (long long)(i64BaseEp + 1));
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stW.i64BotID = 847;
  u64T0 = (uint64)bf_now_mono_ms();
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_BOT_EXEC_DEVICE_SWITCH, pcReq,
                                            strlen(pcReq), on_c4_rpc_done, &stW),
            DM_OK);
  pump_until(&stW.iPending, 2000u);
  u64LatMs = (uint64)bf_now_mono_ms() - u64T0;
  ASSERT_EQ(stW.iPending, 0);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_EQ(stW.iSnapGetRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stW.acSnapExec, "dev-win-follower"));
  ASSERT_EQ(stW.i64SnapEpoch, i64BaseEp + 1);
  ASSERT_EQ(read_bot_row(847, &stRow), DM_OK);
  ASSERT_TRUE(0 == strcmp(stRow.acExecDev, "dev-win-follower"));
  ASSERT_EQ(stRow.i64Epoch, i64BaseEp + 1);

  /* (b) Cold-cache Follower 6427: evict cache, reply populates cold RAM & DB BEFORE return */
  evict_bot_cache_entry(847);
  ASSERT_EQ(bf_chat_bot_get_exec_info(847, acCur, sizeof(acCur), NULL, NULL, 0u), DM_NOT_FOUND);
  (void)snprintf(g_acAutoReply6427Json, sizeof(g_acAutoReply6427Json),
                 "{\"ok\":true,\"bot_id\":847,\"exec_device_id\":\"dev-mac-primary\","
                 "\"bind_epoch\":%lld,\"state\":\"committed\",\"dispatched_queued\":0}",
                 (long long)(i64BaseEp + 2));
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stW.i64BotID = 847;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_BOT_EXEC_DEVICE_SWITCH, pcReq,
                                            strlen(pcReq), on_c4_rpc_done, &stW),
            DM_OK);
  pump_until(&stW.iPending, 2000u);
  ASSERT_EQ(stW.iPending, 0);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_EQ(stW.iSnapGetRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stW.acSnapExec, "dev-mac-primary"));
  ASSERT_EQ(stW.i64SnapEpoch, i64BaseEp + 2);
  ASSERT_EQ(read_bot_row(847, &stRow), DM_OK);
  ASSERT_TRUE(0 == strcmp(stRow.acExecDev, "dev-mac-primary"));
  ASSERT_EQ(stRow.i64Epoch, i64BaseEp + 2);

  /* (c) Stale-epoch Follower 6427 reply: MUST ignore stale epoch (0 regression) */
  (void)snprintf(g_acAutoReply6427Json, sizeof(g_acAutoReply6427Json),
                 "{\"ok\":true,\"bot_id\":847,\"exec_device_id\":\"dev-win-follower\","
                 "\"bind_epoch\":%lld,\"state\":\"committed\",\"dispatched_queued\":0}",
                 (long long)(i64BaseEp + 1));
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stW.i64BotID = 847;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_BOT_EXEC_DEVICE_SWITCH, pcReq,
                                            strlen(pcReq), on_c4_rpc_done, &stW),
            DM_OK);
  pump_until(&stW.iPending, 2000u);
  ASSERT_EQ(stW.iPending, 0);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stW.acSnapExec, "dev-mac-primary"));
  ASSERT_EQ(stW.i64SnapEpoch, i64BaseEp + 2);
  ASSERT_EQ(read_bot_row(847, &stRow), DM_OK);
  ASSERT_EQ(stRow.i64Epoch, i64BaseEp + 2);

  /* (d) Failed persistence: cached bot 848 missing in SQLite -> returns error & NO cache advance */
  bf_chat__cache_upsert(848, "bot-phantom-848", 1, "dev-mac-primary", 1, "agy");
  (void)snprintf(g_acAutoReply6427Json, sizeof(g_acAutoReply6427Json),
                 "{\"ok\":true,\"bot_id\":848,\"exec_device_id\":\"dev-win-follower\","
                 "\"bind_epoch\":5,\"state\":\"committed\",\"dispatched_queued\":0}");
  {
    const char *pcReq848 =
        "{\"bot_id\":848,\"target_device_id\":\"dev-win-follower\",\"mode\":\"reject\"}";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    stW.i64BotID = 848;
    ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                                              pcReq848, strlen(pcReq848), on_c4_rpc_done, &stW),
              DM_OK);
    pump_until(&stW.iPending, 2000u);
    ASSERT_EQ(stW.iPending, 0);
    ASSERT_EQ(stW.iRc, DM_NOT_FOUND);
    ASSERT_EQ(stW.iSnapGetRc, DM_OK);
    ASSERT_TRUE(0 == strcmp(stW.acSnapExec, "dev-mac-primary"));
    ASSERT_EQ(stW.i64SnapEpoch, 1);
  }
  evict_bot_cache_entry(848);

  g_bAutoReply6427 = DM_FALSE;
  sync_peer_disconnect("dev-win-follower");
  g_stCluster.stStatus.eRole = eSavedRole;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), acSavedPrim);
  g_stSync.bIsPrimary = DM_TRUE;
  bf_str_copy(g_stSync.acPrimaryDevID, sizeof(g_stSync.acPrimaryDevID), "dev-mac-primary");
  printf("  [PASS] T10: C4 Follower 6427 DB-backed mirror before reply (%llu ms, "
         "warm+cold+stale+fail-closed)\n",
         (unsigned long long)u64LatMs);
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[BF_TEST_DB_PATH_CAP + 64u];
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stChat;
  bf_biz_cluster_opt_st stCl;
  bf_api_local_rpc_opt_st stRpc;
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf847", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf847.db", acDir);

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
  stChat.pfOnDispatch = on_chat_dispatch;
  bf_chat_wire_default_hooks(&stChat);
  ASSERT_EQ(bf_biz_chat_init(&stChat), DM_OK);

  memset(&stCl, 0, sizeof(stCl));
  stCl.pcLocalDeviceID = "dev-mac-primary";
  stCl.pcLocalName = "MacMini";
  stCl.pcLocalOs = "macos";
  stCl.pcLocalFormFactor = "desktop";
  stCl.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stCl.eInitialRole = BF_CROLE_PRIMARY;
  bf_cluster_wire_default_opt(&stCl);
  g_pfProdBotGet = stCl.pfBotGetInfo;
  g_pfProdBotWake = stCl.pfBotWakeQueued;
  g_pfProdFlushSync = stCl.pfFlushSyncAll;
  stCl.pfBotGetInfo = wrap_bot_get;
  stCl.pfBotWakeQueued = wrap_bot_wake;
  stCl.pfFlushSyncAll = wrap_flush_sync_all;
  stCl.pfDiscardSlot = on_discard_slot;
  ASSERT_EQ(bf_biz_cluster_init(&stCl), DM_OK);

  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.pcLocalDeviceID = "dev-mac-primary";
  stRpc.pcDataDir = acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpc), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(seed_nodes_and_bot(), 0);
  ASSERT_EQ(case_t1_atomic_commit_and_immediate_route(), 0);
  ASSERT_EQ(case_t2_follower_monotonic_mirror(), 0);
  ASSERT_EQ(case_t3_zero_lww_stale_delta_revert(), 0);
  ASSERT_EQ(case_t4_follower_5900_5902_proxy_and_fail_closed(), 0);
  ASSERT_EQ(case_t5_stale_epoch_never_swallowed(), 0);
  ASSERT_EQ(case_t6_wait_idle_and_f2_allow_auto_dispatch_gate(), 0);
  ASSERT_EQ(case_t7_state_aware_digest_and_t8_f1_stale_6410(), 0);
  ASSERT_EQ(case_t9_c1_flush_completion_lifetime_both_orders(), 0);
  ASSERT_EQ(case_t10_c4_follower_6427_sync_mirror_before_reply(), 0);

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
    dm_mem_dump();
  ASSERT_EQ(uLeaked, 0u);
  printf("ALL BF-847 S4-3 PILLARS 1-4 + F2 STEP-D GATE TESTS PASSED (leaked=0B)\n");
  return 0;
}
