/**
 ******************************************************************************
 * @file    test_bf1148_cross_node_busy_requeue.c
 * @brief   BF-1148 P0 单元测试：
 *          1. 本地 dm_bot / group 与 M2 presence-busy 软重入队 + 活跃轮结束后自动排空（0丢0重）
 *          2. 跨机 Follower->Primary BOT_BUSY 带 requeue_busy 元数据（含 origin_conv_id）与
 *             Primary 原子重入队 + 竞态窗口（活跃轮先于 requeue RPC 完工时立即排空）
 *          3. 每 (bot_id, conv_id) 3次/60s 环路熔断触发与正常 done 轮后自动复位
 *          4. 非忙错误（ACP_POOL_FULL / PROCESS_CRASH）保持真实 error，绝不误吞重入队
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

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

#define ASSERT_STR_EQ(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s ('%s') != %s ('%s')\n", __FILE__, __LINE__, #a,            \
              _sa ? _sa : "(null)", #b, _sb ? _sb : "(null)");                                     \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct t1148_cap
{
  uint32 u32RemoteFinCnt;
  char acLastErrCode[64];
  char acLastUsageJson[512];
  uint32 u32DispCnt;
  int64 i64LastDispConvID;
  int64 i64LastDispBotID;
  int64 i64LastDispTurnID;
  uint32 u32LastDispFedCnt;
  int64 ai64LastDispFedIDs[8];
} t1148_cap_st;

static t1148_cap_st g_stCap;

static void t1148__on_remote_finish(dm_in const bf_cluster_rturn_finish_in_st *pstIn,
                                    dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL == pstIn)
    return;
  g_stCap.u32RemoteFinCnt++;
  bf_str_copy(g_stCap.acLastErrCode, sizeof(g_stCap.acLastErrCode),
              (NULL != pstIn->pcErrCode) ? pstIn->pcErrCode : "");
  bf_str_copy(g_stCap.acLastUsageJson, sizeof(g_stCap.acLastUsageJson),
              (NULL != pstIn->pcUsageJson) ? pstIn->pcUsageJson : "");
}

static void t1148__on_chat_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                    dm_io void *pvUser)
{
  uint32 u32I = 0u;
  (void)pvUser;
  if (NULL == pstDisp)
    return;
  g_stCap.u32DispCnt++;
  g_stCap.i64LastDispConvID = pstDisp->i64ConvID;
  g_stCap.i64LastDispBotID = pstDisp->i64BotID;
  g_stCap.i64LastDispTurnID = pstDisp->i64TurnID;
  g_stCap.u32LastDispFedCnt = pstDisp->u32FedCount;
  for (u32I = 0u; (u32I < pstDisp->u32FedCount) && (u32I < 8u); u32I++)
    g_stCap.ai64LastDispFedIDs[u32I] = pstDisp->ai64FedMsgIDs[u32I];
}

static void t1148__pump(uint32 u32N)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32N; u32I++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void t1148__wait_disp_at_least(uint32 u32Want, uint32 u32TimeoutMs)
{
  int64 i64Deadline = bf_now_mono_ms() + (int64)u32TimeoutMs;
  while ((g_stCap.u32DispCnt < u32Want) && (bf_now_mono_ms() < i64Deadline))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if (g_stCap.u32DispCnt >= u32Want)
      break;
    dm_sleep(2u);
  }
  t1148__pump(8u);
}

typedef struct t1148_sync_wrap
{
  int (*pfJob)(dm_in dm_db_st *, dm_io void *);
  void *pvUser;
  int iDone;
} t1148_sync_wrap_st;

static int t1148__sync_trampoline(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t1148_sync_wrap_st *pstW = (t1148_sync_wrap_st *)pvUser;
  return (NULL != pstW && NULL != pstW->pfJob) ? pstW->pfJob(pstDb, pstW->pvUser) : DM_OK;
}

static void t1148__db_done(dm_in int iRc, dm_io void *pvUser)
{
  t1148_sync_wrap_st *pstW = (t1148_sync_wrap_st *)pvUser;
  (void)iRc;
  if (NULL != pstW)
    pstW->iDone = 1;
}

static void t1148__db_exec(int (*pfJob)(dm_in dm_db_st *, dm_io void *), void *pvUser)
{
  t1148_sync_wrap_st stW = {pfJob, pvUser, 0};
  if (DM_OK == dm_db_submit(t1148__sync_trampoline, t1148__db_done, &stW))
  {
    int iGuard = 0;
    while ((0 == stW.iDone) && (iGuard++ < 400))
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

typedef struct t1148_seed_turn_msg
{
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  const char *pcTurnStatus;
  int64 i64MsgID;
  int64 i64MsgSeq;
  const char *pcMsgQueueState;
  int64 i64MsgFedTurnID;
} t1148_seed_turn_msg_st;

static int t1148__seed_base_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  int iRc = dm_db_begin(pstDb);
  (void)pvUser;
  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_exec(
      pstDb,
      "INSERT OR REPLACE INTO chat_bot(id, bot_uid, proj_id, name, exec_device_id, "
      " created_ms, updated_ms) "
      "VALUES(101, 'bot_uid_101', 1, 'Bot101', 'dev_primary', 1000, 1000);"
      "INSERT OR REPLACE INTO chat_bot(id, bot_uid, proj_id, name, exec_device_id, "
      " created_ms, updated_ms) "
      "VALUES(102, 'bot_uid_102', 1, 'Bot102', 'dev_follower', 1000, 1000);"
      "INSERT OR REPLACE INTO chat_bot_device_binding(bot_id, device_id, vendor, enabled, "
      " updated_ms) VALUES(101,'dev_primary','agy',1,1000),(102,'dev_follower','agy',1,1000);"
      "INSERT OR REPLACE INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, "
      "updated_ms) "
      "VALUES(1101, 'conv_dm_bot_1', 1, 'dm_bot', 'dm_bot', 1000, 1000);"
      "INSERT OR REPLACE INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, "
      "updated_ms) "
      "VALUES(1102, 'conv_group_1', 1, 'group', 'group', 1000, 1000);"
      "INSERT OR REPLACE INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, "
      "updated_ms) "
      "VALUES(2101, 'conv_remote_1', 1, 'dm_bot', 'remote_dm_bot', 1000, 1000);"
      "INSERT OR REPLACE INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, "
      "updated_ms) "
      "VALUES(2102, 'conv_remote_race', 1, 'dm_bot', 'remote_race', 1000, 1000);"
      "INSERT OR REPLACE INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, "
      "updated_ms) "
      "VALUES(2103, 'conv_remote_lb', 1, 'dm_bot', 'remote_lb', 1000, 1000);"
      "INSERT OR REPLACE INTO chat_conv_member(conv_id, bot_id, joined_ms) VALUES"
      "(1101,101,1000),(1102,101,1000),(2101,102,1000),(2102,102,1000),(2103,102,1000);");
  if (DM_OK == iRc)
    return dm_db_commit(pstDb);
  (void)dm_db_rollback(pstDb);
  return iRc;
}

static int t1148__seed_tm_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const t1148_seed_turn_msg_st *pstS = (const t1148_seed_turn_msg_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  char acTurnUid[64];
  char acMsgUid[64];
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  if (pstS->i64TurnID > 0)
  {
    (void)snprintf(acTurnUid, sizeof(acTurnUid), "t_uid_%lld", (long long)pstS->i64TurnID);
    iRc = dm_db_prep(pstDb,
                     "INSERT OR REPLACE INTO chat_turn "
                     "(id, turn_uid, proj_id, conv_id, bot_id, status, started_ms, finished_ms) "
                     "VALUES (?1, ?2, 1, ?3, ?4, ?5, 1000, ?6);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      int64 i64Fin = (0 == strcmp(pstS->pcTurnStatus, "done")) ? 2000 : 0;
      (void)dm_db_bind_int64(pstStmt, 1, pstS->i64TurnID);
      (void)dm_db_bind_text(pstStmt, 2, acTurnUid, -1);
      (void)dm_db_bind_int64(pstStmt, 3, pstS->i64ConvID);
      (void)dm_db_bind_int64(pstStmt, 4, pstS->i64BotID);
      (void)dm_db_bind_text(pstStmt, 5, pstS->pcTurnStatus, -1);
      (void)dm_db_bind_int64(pstStmt, 6, i64Fin);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  if ((DM_OK == iRc) && (pstS->i64MsgID > 0))
  {
    (void)snprintf(acMsgUid, sizeof(acMsgUid), "m_uid_%lld", (long long)pstS->i64MsgID);
    iRc = dm_db_prep(
        pstDb,
        "INSERT OR REPLACE INTO chat_msg "
        "(id, msg_uid, conv_id, conv_seq, sender_type, sender_bot_id, body_text, queue_state, "
        " fed_turn_id, card_json, created_ms, updated_ms) "
        "VALUES (?1, ?2, ?3, ?4, 'bot', 999, 'wake msg', ?5, ?6, '{}', 1000, 1000);",
        &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstS->i64MsgID);
      (void)dm_db_bind_text(pstStmt, 2, acMsgUid, -1);
      (void)dm_db_bind_int64(pstStmt, 3, pstS->i64ConvID);
      (void)dm_db_bind_int64(pstStmt, 4, pstS->i64MsgSeq);
      (void)dm_db_bind_text(pstStmt, 5, pstS->pcMsgQueueState, -1);
      (void)dm_db_bind_int64(pstStmt, 6, pstS->i64MsgFedTurnID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  if (DM_OK == iRc)
    return dm_db_commit(pstDb);
  (void)dm_db_rollback(pstDb);
  return iRc;
}

typedef struct t1148_inspect
{
  int64 i64ConvID;
  int64 i64TurnID;
  int64 i64MsgID;
  char acTurnStatus[32];
  char acMsgQueueState[32];
  int64 i64MsgFedTurnID;
  int64 i64BotReplyErrCnt;
} t1148_inspect_st;

static int t1148__inspect_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t1148_inspect_st *pstI = (t1148_inspect_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;

  pstI->acTurnStatus[0] = '\0';
  pstI->acMsgQueueState[0] = '\0';
  pstI->i64MsgFedTurnID = -1;
  pstI->i64BotReplyErrCnt = 0;

  if ((pstI->i64TurnID > 0) &&
      (DM_OK == dm_db_prep(pstDb, "SELECT status FROM chat_turn WHERE id=?1;", &pstStmt)))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstI->i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
      bf_str_copy(pstI->acTurnStatus, sizeof(pstI->acTurnStatus), dm_db_col_text(pstStmt, 0));
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if ((pstI->i64MsgID > 0) &&
      (DM_OK ==
       dm_db_prep(pstDb, "SELECT queue_state, fed_turn_id FROM chat_msg WHERE id=?1;", &pstStmt)))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstI->i64MsgID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_str_copy(pstI->acMsgQueueState, sizeof(pstI->acMsgQueueState), dm_db_col_text(pstStmt, 0));
      pstI->i64MsgFedTurnID = dm_db_col_int64(pstStmt, 1);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if ((pstI->i64ConvID > 0) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT COUNT(*) FROM chat_msg WHERE conv_id=?1 "
                           "AND sender_type='bot' AND sender_bot_id!=999;",
                           &pstStmt)))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstI->i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
      pstI->i64BotReplyErrCnt = dm_db_col_int64(pstStmt, 0);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  return DM_OK;
}

typedef struct t1148_rec_wait
{
  int iDone;
  int iRc;
  bool_t bDedup;
} t1148_rec_wait_st;

static void t1148__on_reconcile_done(dm_in int iRc, dm_in bool_t bDedup, dm_io void *pvUser)
{
  t1148_rec_wait_st *pstW = (t1148_rec_wait_st *)pvUser;
  if (NULL != pstW)
  {
    pstW->iRc = iRc;
    pstW->bDedup = bDedup;
    pstW->iDone = 1;
  }
}

static void t1148__wait_reconcile(t1148_rec_wait_st *pstW)
{
  int iGuard = 0;
  while ((0 == pstW->iDone) && (iGuard++ < 400))
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
}

static void t1148__wait_turn_status(int64 i64ConvID, int64 i64TurnID, int64 i64MsgID,
                                    const char *pcWantStatus, t1148_inspect_st *pstOut,
                                    uint32 u32TimeoutMs)
{
  int64 i64Deadline = bf_now_mono_ms() + (int64)u32TimeoutMs;
  for (;;)
  {
    t1148__pump(8u);
    *pstOut =
        (t1148_inspect_st){.i64ConvID = i64ConvID, .i64TurnID = i64TurnID, .i64MsgID = i64MsgID};
    t1148__db_exec(t1148__inspect_db, pstOut);
    if (0 == strcmp(pstOut->acTurnStatus, pcWantStatus))
      break;
    if (bf_now_mono_ms() >= i64Deadline)
      break;
    dm_sleep(2u);
  }
  t1148__pump(8u);
}

static void t1148__turn_fin_done(dm_in int iRc, dm_in int64 i64MsgID, dm_in const char *pcUid,
                                 dm_io void *pvUser)
{
  int *piDone = (int *)pvUser;
  (void)iRc;
  (void)i64MsgID;
  (void)pcUid;
  if (NULL != piDone)
    *piDone = 1;
}

static int tc_1148_01_local_dm_bot_and_presence_requeue(void)
{
  t1148_seed_turn_msg_st stS;
  bf_chat_dispatch_out_st stDisp;
  t1148_inspect_st stInsp;
  int64 i64MbTurn = 0;
  int iFinDone = 0;

  memset(&g_stCap, 0, sizeof(g_stCap));
  bf_chat_requeue_busy_reset(0, 0);
  bf_chat_mailbox_mark_idle(101, 0);
  bf_acp__presence_set(101, 0, 0, "", BF_BOT_ST_IDLE);

  /* Seed active turn 1001 + colliding dm_bot turn 1002 + group turn 1003 */
  stS = (t1148_seed_turn_msg_st){1101, 101, 1001, "running", 0, 0, NULL, 0};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  stS = (t1148_seed_turn_msg_st){1101, 101, 1002, "running", 50002, 1, "DISPATCHED", 1002};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  stS = (t1148_seed_turn_msg_st){1102, 101, 1003, "running", 50003, 1, "DISPATCHED", 1003};
  t1148__db_exec(t1148__seed_tm_db, &stS);

  /* Active local runner on turn 1001 with non-empty turn_uid */
  bf_acp__runner_clear(&g_astAcpRunners[0]);
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].ePhase = BF_ACP_RPHASE_STREAMING;
  g_astAcpRunners[0].i64BotID = 101;
  g_astAcpRunners[0].i64TurnID = 1001;
  g_astAcpRunners[0].i64ConvID = 1101;
  bf_str_copy(g_astAcpRunners[0].acTurnUID, sizeof(g_astAcpRunners[0].acTurnUID), "t_uid_1001");
  bf_str_copy(g_astAcpRunners[0].acBotUID, sizeof(g_astAcpRunners[0].acBotUID), "bot_uid_101");
  bf_str_copy(g_astAcpRunners[0].acDeviceID, sizeof(g_astAcpRunners[0].acDeviceID), "dev_primary");

  /* 1a. Local dm_bot dispatch collides with active runner -> MUST requeue (0 BOT_BUSY) */
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64ConvID = 1101;
  stDisp.i64BotID = 101;
  stDisp.i64TurnID = 1002;
  stDisp.u32FedCount = 1u;
  stDisp.ai64FedMsgIDs[0] = 50002;
  bf_str_copy(stDisp.acConvKind, sizeof(stDisp.acConvKind), "dm_bot");
  bf_str_copy(stDisp.acTurnUID, sizeof(stDisp.acTurnUID), "t_uid_1002");
  bf_str_copy(stDisp.acBotUID, sizeof(stDisp.acBotUID), "bot_uid_101");
  bf_acp_on_chat_dispatch(&stDisp, NULL);
  t1148__wait_turn_status(1101, 1002, 50002, "aborted", &stInsp, 2000u);
  ASSERT_STR_EQ(stInsp.acTurnStatus, "aborted");
  ASSERT_STR_EQ(stInsp.acMsgQueueState, "QUEUED");
  ASSERT_EQ(stInsp.i64MsgFedTurnID, 0);
  ASSERT_EQ(stInsp.i64BotReplyErrCnt, 0);
  ASSERT_TRUE(DM_TRUE == bf_chat_mailbox_is_bot_busy(101, &i64MbTurn, NULL));
  ASSERT_EQ(i64MbTurn, 1001);

  /* 1b. Local group dispatch collides -> ALSO requeues */
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64ConvID = 1102;
  stDisp.i64BotID = 101;
  stDisp.i64TurnID = 1003;
  stDisp.u32FedCount = 1u;
  stDisp.ai64FedMsgIDs[0] = 50003;
  bf_str_copy(stDisp.acConvKind, sizeof(stDisp.acConvKind), "group");
  bf_str_copy(stDisp.acTurnUID, sizeof(stDisp.acTurnUID), "t_uid_1003");
  bf_str_copy(stDisp.acBotUID, sizeof(stDisp.acBotUID), "bot_uid_101");
  bf_acp_on_chat_dispatch(&stDisp, NULL);
  t1148__wait_turn_status(1102, 1003, 50003, "aborted", &stInsp, 2000u);
  ASSERT_STR_EQ(stInsp.acTurnStatus, "aborted");
  ASSERT_STR_EQ(stInsp.acMsgQueueState, "QUEUED");
  ASSERT_EQ(stInsp.i64BotReplyErrCnt, 0);

  /* 1c. Local presence-busy (no active runner, M2 presence=TOOL_CALLING) -> MUST requeue */
  bf_acp__runner_clear(&g_astAcpRunners[0]);
  stS = (t1148_seed_turn_msg_st){1101, 101, 1004, "running", 50004, 2, "DISPATCHED", 1004};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  {
    bf_push_presence_set_st stP;
    memset(&stP, 0, sizeof(stP));
    stP.i64BotID = 101;
    stP.eState = BF_BOT_ST_STARTING;
    stP.i64ActiveTurnID = 1001;
    stP.i64ActiveConvID = 1101;
    stP.pcActiveTurnUID = "t_uid_1001";
    stP.pcExecDeviceID = "dev_primary";
    ASSERT_EQ(push_presence_set(&stP), DM_OK);
    stP.eState = BF_BOT_ST_TOOL_CALLING;
    ASSERT_EQ(push_presence_set(&stP), DM_OK);
  }
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64ConvID = 1101;
  stDisp.i64BotID = 101;
  stDisp.i64TurnID = 1004;
  stDisp.u32FedCount = 1u;
  stDisp.ai64FedMsgIDs[0] = 50004;
  bf_str_copy(stDisp.acConvKind, sizeof(stDisp.acConvKind), "dm_bot");
  bf_str_copy(stDisp.acTurnUID, sizeof(stDisp.acTurnUID), "t_uid_1004");
  bf_str_copy(stDisp.acBotUID, sizeof(stDisp.acBotUID), "bot_uid_101");
  bf_acp_on_chat_dispatch(&stDisp, NULL);
  t1148__wait_turn_status(1101, 1004, 50004, "aborted", &stInsp, 2000u);
  ASSERT_STR_EQ(stInsp.acTurnStatus, "aborted");
  ASSERT_STR_EQ(stInsp.acMsgQueueState, "QUEUED");
  ASSERT_EQ(stInsp.i64BotReplyErrCnt, 0);

  /* 1d. Active turn 1001 finishes normally -> auto-drains queued dm_bot messages (50002 & 50004) */
  bf_acp__presence_set(101, 0, 0, "", BF_BOT_ST_IDLE);
  ASSERT_EQ(bf_chat_turn_finish(1001, 1101, 101, "turn 1001 done", "{}", "done",
                                t1148__turn_fin_done, &iFinDone),
            DM_OK);
  {
    int iG = 0;
    while ((0 == iFinDone) && (iG++ < 400))
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  t1148__wait_disp_at_least(1u, 2000u);
  ASSERT_TRUE(g_stCap.u32DispCnt >= 1u);
  ASSERT_EQ(g_stCap.i64LastDispBotID, 101);
  ASSERT_EQ(g_stCap.i64LastDispConvID, 1101);
  ASSERT_EQ(g_stCap.u32LastDispFedCnt, 2u);
  ASSERT_EQ(g_stCap.ai64LastDispFedIDs[0], 50002);
  ASSERT_EQ(g_stCap.ai64LastDispFedIDs[1], 50004);
  bf_chat_mailbox_mark_idle(101, 0);
  printf("  [PASS] TC-1148-01: local dm_bot/group + presence-busy requeue & auto-drain (0 drop, 0 "
         "dup)\n");
  return 0;
}

static int tc_1148_02_cross_node_requeue_and_race_drain(void)
{
  bf_acp_remote_turn_req_st stExec;
  t1148_seed_turn_msg_st stS;
  bf_cluster_rturn_reconcile_in_st stRec;
  t1148_rec_wait_st stW;
  t1148_inspect_st stInsp;
  bf_push_presence_st stPres;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  int64 i64MbTurn = 0;

  memset(&g_stCap, 0, sizeof(g_stCap));
  bf_chat_requeue_busy_reset(0, 0);
  bf_chat_mailbox_mark_idle(102, 0);
  bf_acp__presence_set(102, 0, 0, "", BF_BOT_ST_IDLE);

  /* 2a. Follower rejects remote turn 2002 while active runner (origin_turn=2001, origin_conv=2101,
   *     follower local conv=9999) is running -> emits BOT_BUSY + requeue_busy with ORIGIN PKs! */
  bf_acp__runner_clear(&g_astAcpRunners[0]);
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].ePhase = BF_ACP_RPHASE_STREAMING;
  g_astAcpRunners[0].i64BotID = 102;
  g_astAcpRunners[0].i64TurnID = 2001;
  g_astAcpRunners[0].i64ConvID = 9999; /* Follower local conv PK must NOT leak */
  g_astAcpRunners[0].i64OriginTurnID = 2001;
  g_astAcpRunners[0].i64OriginConvID = 2101;
  bf_str_copy(g_astAcpRunners[0].acTurnUID, sizeof(g_astAcpRunners[0].acTurnUID), "t_uid_2001");
  bf_str_copy(g_astAcpRunners[0].acBotUID, sizeof(g_astAcpRunners[0].acBotUID), "bot_uid_102");
  bf_str_copy(g_astAcpRunners[0].acDeviceID, sizeof(g_astAcpRunners[0].acDeviceID), "dev_follower");

  memset(&stExec, 0, sizeof(stExec));
  stExec.stDisp.i64BotID = 102;
  stExec.stDisp.i64ConvID = 9999;
  stExec.stDisp.i64TurnID = 2002;
  bf_str_copy(stExec.stDisp.acBotUID, sizeof(stExec.stDisp.acBotUID), "bot_uid_102");
  bf_str_copy(stExec.stDisp.acTurnUID, sizeof(stExec.stDisp.acTurnUID), "t_uid_2002");
  bf_str_copy(stExec.acOriginDeviceID, sizeof(stExec.acOriginDeviceID), "dev_primary");
  stExec.i64OriginTurnID = 2002;
  stExec.i64OriginConvID = 2101;
  stExec.i64OriginBotID = 102;
  bf_acp_on_remote_turn_exec(&stExec);

  ASSERT_EQ(g_stCap.u32RemoteFinCnt, 1u);
  ASSERT_STR_EQ(g_stCap.acLastErrCode, "BOT_BUSY");
  pstDoc = dm_json_read(g_stCap.acLastUsageJson, strlen(g_stCap.acLastUsageJson), 1024u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_TRUE(DM_TRUE == dm_json_bool(pstRoot, "/reject_busy", DM_FALSE));
  ASSERT_TRUE(DM_TRUE == dm_json_bool(pstRoot, "/requeue_busy", DM_FALSE));
  ASSERT_EQ(dm_json_int(pstRoot, "/active_turn_id", 0), 2001);
  ASSERT_EQ(dm_json_int(pstRoot, "/active_conv_id", 0), 2101);
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/active_turn_uid", ""), "t_uid_2001");
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/active_bot_uid", ""), "bot_uid_102");
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/active_exec_dev", ""), "dev_follower");
  dm_json_doc_free(pstDoc);
  bf_acp__runner_clear(&g_astAcpRunners[0]);

  /* 2b. Primary receives reconcile(BOT_BUSY + requeue_busy) while turn 2001 is STILL running */
  stS = (t1148_seed_turn_msg_st){2101, 102, 2001, "running", 0, 0, NULL, 0};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  stS = (t1148_seed_turn_msg_st){2101, 102, 2002, "running", 60002, 1, "DISPATCHED", 2002};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  bf_chat_mailbox_mark_active(102, "bot_uid_102", 2002, "t_uid_2002", 2101, "dev_follower");

  memset(&stRec, 0, sizeof(stRec));
  stRec.i64TurnID = 2002;
  stRec.i64ConvID = 2101;
  stRec.i64BotID = 102;
  stRec.pcStatus = "error";
  stRec.pcErrCode = "BOT_BUSY";
  stRec.pcReplyText = "[ACP Error] bot busy with active turn";
  stRec.pcUsageJson = g_stCap.acLastUsageJson;
  stRec.pcExecDev = "dev_follower";
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_cluster_rturn_reconcile_finish_async(&stRec, t1148__on_reconcile_done, &stW), DM_OK);
  t1148__wait_reconcile(&stW);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_EQ(stW.bDedup, DM_FALSE);

  stInsp = (t1148_inspect_st){.i64ConvID = 2101, .i64TurnID = 2002, .i64MsgID = 60002};
  t1148__db_exec(t1148__inspect_db, &stInsp);
  ASSERT_STR_EQ(stInsp.acTurnStatus, "aborted");
  ASSERT_STR_EQ(stInsp.acMsgQueueState, "QUEUED");
  ASSERT_EQ(stInsp.i64MsgFedTurnID, 0);
  ASSERT_EQ(stInsp.i64BotReplyErrCnt, 0);
  ASSERT_TRUE(DM_TRUE == bf_chat_mailbox_is_bot_busy(102, &i64MbTurn, NULL));
  ASSERT_EQ(i64MbTurn, 2001);
  memset(&stPres, 0, sizeof(stPres));
  if (DM_OK == push_presence_get(102, &stPres))
    ASSERT_TRUE(BF_BOT_ST_ERROR != stPres.eState);

  /* Active turn 2001 finishes on Primary -> auto-drains requeued msg 60002! */
  memset(&stRec, 0, sizeof(stRec));
  stRec.i64TurnID = 2001;
  stRec.i64ConvID = 2101;
  stRec.i64BotID = 102;
  stRec.pcStatus = "done";
  stRec.pcReplyText = "turn 2001 reply";
  stRec.pcUsageJson = "{}";
  stRec.pcExecDev = "dev_follower";
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_cluster_rturn_reconcile_finish_async(&stRec, t1148__on_reconcile_done, &stW), DM_OK);
  t1148__wait_reconcile(&stW);
  t1148__wait_disp_at_least(1u, 2000u);
  ASSERT_EQ(g_stCap.u32DispCnt, 1u);
  ASSERT_EQ(g_stCap.i64LastDispConvID, 2101);
  ASSERT_EQ(g_stCap.i64LastDispBotID, 102);
  ASSERT_EQ(g_stCap.ai64LastDispFedIDs[0], 60002);

  /* Finish auto-drained turn from 2b so bot 102 has no leftover active turn in SQLite */
  if (g_stCap.i64LastDispTurnID > 0)
  {
    int iFin = 0;
    ASSERT_EQ(bf_chat_turn_finish(g_stCap.i64LastDispTurnID, 2101, 102, "drained 2b done", "{}",
                                  "done", t1148__turn_fin_done, &iFin),
              DM_OK);
    {
      int iG = 0;
      while ((0 == iFin) && (iG++ < 400))
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
  }

  /* 2c. Race window: active turn 2201 ALREADY finished 'done' BEFORE requeue RPC for 2202 arrives
   */
  memset(&g_stCap, 0, sizeof(g_stCap));
  bf_chat_mailbox_mark_idle(102, 0);
  stS = (t1148_seed_turn_msg_st){2102, 102, 2201, "done", 0, 0, NULL, 0};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  stS = (t1148_seed_turn_msg_st){2102, 102, 2202, "running", 62002, 1, "DISPATCHED", 2202};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  bf_chat_mailbox_mark_active(102, "bot_uid_102", 2202, "t_uid_2202", 2102, "dev_follower");

  memset(&stRec, 0, sizeof(stRec));
  stRec.i64TurnID = 2202;
  stRec.i64ConvID = 2102;
  stRec.i64BotID = 102;
  stRec.pcStatus = "error";
  stRec.pcErrCode = "BOT_BUSY";
  stRec.pcUsageJson = "{\"reject_busy\":true,\"requeue_busy\":true,\"active_turn_id\":2201,"
                      "\"active_conv_id\":2102,\"active_turn_uid\":\"t_uid_2201\","
                      "\"active_bot_uid\":\"bot_uid_102\",\"active_exec_dev\":\"dev_follower\"}";
  stRec.pcExecDev = "dev_follower";
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_cluster_rturn_reconcile_finish_async(&stRec, t1148__on_reconcile_done, &stW), DM_OK);
  t1148__wait_reconcile(&stW);
  t1148__wait_disp_at_least(1u, 2000u);
  ASSERT_EQ(stW.iRc, DM_OK);
  /* Must NOT stick mailbox on already-finished 2201; must immediately drain msg 62002! */
  ASSERT_EQ(g_stCap.u32DispCnt, 1u);
  ASSERT_EQ(g_stCap.i64LastDispConvID, 2102);
  ASSERT_EQ(g_stCap.ai64LastDispFedIDs[0], 62002);
  if (g_stCap.i64LastDispTurnID > 0)
  {
    int iFin = 0;
    ASSERT_EQ(bf_chat_turn_finish(g_stCap.i64LastDispTurnID, 2102, 102, "drained 2c done", "{}",
                                  "done", t1148__turn_fin_done, &iFin),
              DM_OK);
    {
      int iG = 0;
      while ((0 == iFin) && (iG++ < 400))
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
  }
  bf_chat_mailbox_mark_idle(102, 0);
  printf("  [PASS] TC-1148-02: cross-node requeue_busy metadata, auto-drain & in-flight finish "
         "race\n");
  return 0;
}

static int tc_1148_03_loop_breaker_and_reset(void)
{
  t1148_seed_turn_msg_st stS;
  bf_cluster_rturn_reconcile_in_st stRec;
  t1148_rec_wait_st stW;
  t1148_inspect_st stInsp;
  int64 i64I = 0;

  memset(&g_stCap, 0, sizeof(g_stCap));
  bf_chat_requeue_busy_reset(0, 0);
  bf_chat_mailbox_mark_idle(102, 0);
  bf_acp__presence_set(102, 0, 0, "", BF_BOT_ST_IDLE);

  /* Seed active turn 3000 so requeues pin to 3000 and don't auto-drain */
  stS = (t1148_seed_turn_msg_st){2103, 102, 3000, "running", 0, 0, NULL, 0};
  t1148__db_exec(t1148__seed_tm_db, &stS);

  /* 3 consecutive busy requeues within 60s -> ALL 3 succeed cleanly (aborted, 0 error msg) */
  for (i64I = 1; i64I <= 3; i64I++)
  {
    int64 i64Tid = 3000 + i64I;
    int64 i64Mid = 70000 + i64I;
    stS =
        (t1148_seed_turn_msg_st){2103, 102, i64Tid, "running", i64Mid, i64I, "DISPATCHED", i64Tid};
    t1148__db_exec(t1148__seed_tm_db, &stS);
    memset(&stRec, 0, sizeof(stRec));
    stRec.i64TurnID = i64Tid;
    stRec.i64ConvID = 2103;
    stRec.i64BotID = 102;
    stRec.pcStatus = "error";
    stRec.pcErrCode = "BOT_BUSY";
    stRec.pcUsageJson = "{\"reject_busy\":true,\"requeue_busy\":true,\"active_turn_id\":3000,"
                        "\"active_conv_id\":2103,\"active_exec_dev\":\"dev_follower\"}";
    stRec.pcExecDev = "dev_follower";
    memset(&stW, 0, sizeof(stW));
    ASSERT_EQ(bf_cluster_rturn_reconcile_finish_async(&stRec, t1148__on_reconcile_done, &stW),
              DM_OK);
    t1148__wait_reconcile(&stW);
    ASSERT_EQ(stW.iRc, DM_OK);
    stInsp = (t1148_inspect_st){.i64ConvID = 2103, .i64TurnID = i64Tid, .i64MsgID = i64Mid};
    t1148__db_exec(t1148__inspect_db, &stInsp);
    ASSERT_STR_EQ(stInsp.acTurnStatus, "aborted");
    ASSERT_STR_EQ(stInsp.acMsgQueueState, "QUEUED");
    ASSERT_EQ(stInsp.i64BotReplyErrCnt, 0);
  }

  /* 4th consecutive busy requeue without progress -> loop breaker trips -> real error! */
  stS = (t1148_seed_turn_msg_st){2103, 102, 3004, "running", 70004, 4, "DISPATCHED", 3004};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  memset(&stRec, 0, sizeof(stRec));
  stRec.i64TurnID = 3004;
  stRec.i64ConvID = 2103;
  stRec.i64BotID = 102;
  stRec.pcStatus = "error";
  stRec.pcErrCode = "BOT_BUSY";
  stRec.pcUsageJson = "{\"reject_busy\":true,\"requeue_busy\":true,\"active_turn_id\":3000,"
                      "\"active_conv_id\":2103,\"active_exec_dev\":\"dev_follower\"}";
  stRec.pcExecDev = "dev_follower";
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_cluster_rturn_reconcile_finish_async(&stRec, t1148__on_reconcile_done, &stW), DM_OK);
  t1148__wait_reconcile(&stW);
  ASSERT_EQ(stW.iRc, DM_OK);
  stInsp = (t1148_inspect_st){.i64ConvID = 2103, .i64TurnID = 3004, .i64MsgID = 70004};
  t1148__db_exec(t1148__inspect_db, &stInsp);
  ASSERT_STR_EQ(stInsp.acTurnStatus, "error");
  ASSERT_STR_EQ(stInsp.acMsgQueueState, "DISPATCHED");
  ASSERT_TRUE(stInsp.i64BotReplyErrCnt >= 1);

  /* Normal done reconcile resets loop breaker -> next busy requeue succeeds cleanly! */
  memset(&stRec, 0, sizeof(stRec));
  stRec.i64TurnID = 3000;
  stRec.i64ConvID = 2103;
  stRec.i64BotID = 102;
  stRec.pcStatus = "done";
  stRec.pcReplyText = "normal progress";
  stRec.pcUsageJson = "{}";
  stRec.pcExecDev = "dev_follower";
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_cluster_rturn_reconcile_finish_async(&stRec, t1148__on_reconcile_done, &stW), DM_OK);
  t1148__wait_reconcile(&stW);
  t1148__pump(40u);

  stS = (t1148_seed_turn_msg_st){2103, 102, 3010, "running", 0, 0, NULL, 0};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  stS = (t1148_seed_turn_msg_st){2103, 102, 3011, "running", 70011, 5, "DISPATCHED", 3011};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  memset(&stRec, 0, sizeof(stRec));
  stRec.i64TurnID = 3011;
  stRec.i64ConvID = 2103;
  stRec.i64BotID = 102;
  stRec.pcStatus = "error";
  stRec.pcErrCode = "BOT_BUSY";
  stRec.pcUsageJson = "{\"reject_busy\":true,\"requeue_busy\":true,\"active_turn_id\":3010,"
                      "\"active_conv_id\":2103,\"active_exec_dev\":\"dev_follower\"}";
  stRec.pcExecDev = "dev_follower";
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_cluster_rturn_reconcile_finish_async(&stRec, t1148__on_reconcile_done, &stW), DM_OK);
  t1148__wait_reconcile(&stW);
  stInsp = (t1148_inspect_st){.i64ConvID = 2103, .i64TurnID = 3011, .i64MsgID = 70011};
  t1148__db_exec(t1148__inspect_db, &stInsp);
  ASSERT_STR_EQ(stInsp.acTurnStatus, "aborted");
  ASSERT_STR_EQ(stInsp.acMsgQueueState, "QUEUED");
  bf_chat_mailbox_mark_idle(102, 0);
  printf("  [PASS] TC-1148-03: 3/60s loop-breaker trips on 4th & resets on normal done turn\n");
  return 0;
}

static int tc_1148_04_non_busy_errors_fail_normally(void)
{
  t1148_seed_turn_msg_st stS;
  bf_cluster_rturn_reconcile_in_st stRec;
  t1148_rec_wait_st stW;
  t1148_inspect_st stInsp;
  bf_push_presence_st stPres;

  memset(&g_stCap, 0, sizeof(g_stCap));
  bf_chat_requeue_busy_reset(0, 0);
  bf_chat_mailbox_mark_idle(102, 0);
  bf_acp__presence_set(102, 0, 0, "", BF_BOT_ST_IDLE);

  /* ACP_POOL_FULL on Follower reject must NOT emit requeue_busy */
  {
    bf_chat_dispatch_out_st stD;
    memset(&stD, 0, sizeof(stD));
    stD.i64BotID = 102;
    stD.i64ConvID = 2101;
    stD.i64TurnID = 4001;
    bf_acp__guard_dispatch_reject(&stD, NULL, "dev_primary", 4001, 2101, 102, "ACP_POOL_FULL",
                                  "[ACP Error] ACP runner pool full");
    ASSERT_EQ(g_stCap.u32RemoteFinCnt, 1u);
    ASSERT_STR_EQ(g_stCap.acLastErrCode, "ACP_POOL_FULL");
    ASSERT_STR_EQ(g_stCap.acLastUsageJson, "{}");
  }

  /* Primary reconcile with ACP_POOL_FULL fails as real error (does NOT requeue) */
  stS = (t1148_seed_turn_msg_st){2101, 102, 4001, "running", 80001, 10, "DISPATCHED", 4001};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  memset(&stRec, 0, sizeof(stRec));
  stRec.i64TurnID = 4001;
  stRec.i64ConvID = 2101;
  stRec.i64BotID = 102;
  stRec.pcStatus = "error";
  stRec.pcErrCode = "ACP_POOL_FULL";
  stRec.pcReplyText = "[ACP Error] ACP runner pool full";
  stRec.pcUsageJson = "{}";
  stRec.pcExecDev = "dev_follower";
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_cluster_rturn_reconcile_finish_async(&stRec, t1148__on_reconcile_done, &stW), DM_OK);
  t1148__wait_reconcile(&stW);
  ASSERT_EQ(stW.iRc, DM_OK);

  stInsp = (t1148_inspect_st){.i64ConvID = 2101, .i64TurnID = 4001, .i64MsgID = 80001};
  t1148__db_exec(t1148__inspect_db, &stInsp);
  ASSERT_STR_EQ(stInsp.acTurnStatus, "error");
  ASSERT_STR_EQ(stInsp.acMsgQueueState, "DISPATCHED");
  ASSERT_EQ(stInsp.i64MsgFedTurnID, 4001);
  memset(&stPres, 0, sizeof(stPres));
  ASSERT_EQ(push_presence_get(102, &stPres), DM_OK);
  ASSERT_EQ(stPres.eState, BF_BOT_ST_ERROR);
  printf("  [PASS] TC-1148-04: non-busy errors (ACP_POOL_FULL) remain real errors\n");
  return 0;
}

static void t1148__rc_cb(dm_in int iRc, dm_io void *pvUser)
{
  t1148_rec_wait_st *pstW = (t1148_rec_wait_st *)pvUser;
  if (NULL != pstW)
  {
    pstW->iRc = iRc;
    pstW->iDone = 1;
  }
}

static int tc_1148_05_r2_scope_pk_leak_and_local_pres_breaker(void)
{
  t1148_seed_turn_msg_st stS;
  bf_chat_requeue_busy_in_st stIn;
  t1148_rec_wait_st stW;
  t1148_inspect_st stInsp;
  bf_acp_remote_turn_req_st stExec;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  int64 i64MbTurn = 0;
  int64 i64MbConv = 0;
  int64 i64I = 0;

  memset(&g_stCap, 0, sizeof(g_stCap));
  bf_chat_requeue_busy_reset(0, 0);
  bf_chat_mailbox_mark_idle(101, 0);
  bf_chat_mailbox_mark_idle(102, 0);
  bf_acp__presence_set(101, 0, 0, "", BF_BOT_ST_IDLE);
  bf_acp__presence_set(102, 0, 0, "", BF_BOT_ST_IDLE);

  /* 5a. Cross-bot / cross-conv abort hijack MUST fail with DM_PERM and leave turn/msg untouched */
  stS = (t1148_seed_turn_msg_st){1101, 101, 5001, "running", 90001, 20, "DISPATCHED", 5001};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64TurnID = 5001;
  stIn.i64BotID = 102; /* wrong bot */
  stIn.i64ConvID = 2101;
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_chat_requeue_busy_turn_by_id(&stIn, t1148__rc_cb, &stW), DM_OK);
  t1148__wait_reconcile(&stW);
  ASSERT_EQ(stW.iRc, DM_PERM);

  stIn.i64BotID = 101;
  stIn.i64ConvID = 1102; /* wrong conv for same bot */
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_chat_requeue_busy_turn_by_id(&stIn, t1148__rc_cb, &stW), DM_OK);
  t1148__wait_reconcile(&stW);
  ASSERT_EQ(stW.iRc, DM_PERM);

  stInsp = (t1148_inspect_st){.i64ConvID = 1101, .i64TurnID = 5001, .i64MsgID = 90001};
  t1148__db_exec(t1148__inspect_db, &stInsp);
  ASSERT_STR_EQ(stInsp.acTurnStatus, "running");
  ASSERT_STR_EQ(stInsp.acMsgQueueState, "DISPATCHED");
  ASSERT_EQ(stInsp.i64MsgFedTurnID, 5001);

  /* 5b. Foreign active_turn_id (bot 101's 5001) ignored; canonical Primary turn resolved via
   *     turn_uid AND via live bot-turn fallback (ZERO conv_id=0 or cross-bot mailbox poison) */
  stS = (t1148_seed_turn_msg_st){2101, 102, 5020, "running", 0, 0, NULL, 0};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  stS = (t1148_seed_turn_msg_st){2101, 102, 5021, "running", 90021, 21, "DISPATCHED", 5021};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64TurnID = 5021;
  stIn.i64BotID = 102;
  stIn.i64ConvID = 2101;
  stIn.i64ActiveTurnID = 5001; /* foreign bot 101 PK! */
  stIn.i64ActiveConvID = 0;
  bf_str_copy(stIn.acActiveTurnUID, sizeof(stIn.acActiveTurnUID), "t_uid_5020");
  bf_str_copy(stIn.acActiveBotUID, sizeof(stIn.acActiveBotUID), "bot_uid_102");
  bf_str_copy(stIn.acActiveExecDev, sizeof(stIn.acActiveExecDev), "dev_follower");
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_chat_requeue_busy_turn_by_id(&stIn, t1148__rc_cb, &stW), DM_OK);
  t1148__wait_reconcile(&stW);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_TRUE(DM_TRUE == bf_chat_mailbox_is_bot_busy(102, &i64MbTurn, &i64MbConv));
  ASSERT_EQ(i64MbTurn, 5020);
  ASSERT_EQ(i64MbConv, 2101);

  /* Fallback when active_turn_uid="" and active_turn_id=5001 (foreign bot) -> live bot 102 turn */
  bf_chat_mailbox_mark_idle(102, 0);
  stS = (t1148_seed_turn_msg_st){2101, 102, 5022, "running", 90022, 22, "DISPATCHED", 5022};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64TurnID = 5022;
  stIn.i64BotID = 102;
  stIn.i64ConvID = 2101;
  stIn.i64ActiveTurnID = 5001; /* foreign bot 101 PK! */
  stIn.i64ActiveConvID = 0;
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_chat_requeue_busy_turn_by_id(&stIn, t1148__rc_cb, &stW), DM_OK);
  t1148__wait_reconcile(&stW);
  ASSERT_EQ(stW.iRc, DM_OK);
  ASSERT_TRUE(DM_TRUE == bf_chat_mailbox_is_bot_busy(102, &i64MbTurn, &i64MbConv));
  ASSERT_EQ(i64MbTurn, 5020);
  ASSERT_EQ(i64MbConv, 2101);
  bf_chat_mailbox_mark_idle(102, 0);

  /* 5c. Follower remote reject emits 0 for local turn/conv PK when origin==0 (runner & presence) */
  bf_acp__runner_clear(&g_astAcpRunners[0]);
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].ePhase = BF_ACP_RPHASE_STREAMING;
  g_astAcpRunners[0].i64BotID = 102;
  g_astAcpRunners[0].i64TurnID = 8888; /* local follower PK: MUST NOT leak! */
  g_astAcpRunners[0].i64ConvID = 7777; /* local follower PK: MUST NOT leak! */
  g_astAcpRunners[0].i64OriginTurnID = 0;
  g_astAcpRunners[0].i64OriginConvID = 0;
  bf_str_copy(g_astAcpRunners[0].acTurnUID, sizeof(g_astAcpRunners[0].acTurnUID), "t_uid_fol_8888");
  bf_str_copy(g_astAcpRunners[0].acBotUID, sizeof(g_astAcpRunners[0].acBotUID), "bot_uid_102");
  bf_str_copy(g_astAcpRunners[0].acDeviceID, sizeof(g_astAcpRunners[0].acDeviceID), "dev_follower");

  memset(&stExec, 0, sizeof(stExec));
  stExec.stDisp.i64BotID = 102;
  stExec.stDisp.i64ConvID = 7777;
  stExec.stDisp.i64TurnID = 5025;
  bf_str_copy(stExec.stDisp.acBotUID, sizeof(stExec.stDisp.acBotUID), "bot_uid_102");
  bf_str_copy(stExec.stDisp.acTurnUID, sizeof(stExec.stDisp.acTurnUID), "t_uid_5025");
  bf_str_copy(stExec.acOriginDeviceID, sizeof(stExec.acOriginDeviceID), "dev_primary");
  stExec.i64OriginTurnID = 5025;
  stExec.i64OriginConvID = 2101;
  stExec.i64OriginBotID = 102;
  bf_acp_on_remote_turn_exec(&stExec);

  ASSERT_EQ(g_stCap.u32RemoteFinCnt, 1u);
  pstDoc = dm_json_read(g_stCap.acLastUsageJson, strlen(g_stCap.acLastUsageJson), 1024u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_int(pstRoot, "/active_turn_id", -1), 0);
  ASSERT_EQ(dm_json_int(pstRoot, "/active_conv_id", -1), 0);
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/active_turn_uid", ""), "t_uid_fol_8888");
  dm_json_doc_free(pstDoc);
  bf_acp__runner_clear(&g_astAcpRunners[0]);

  /* Presence-busy on Follower MUST ALSO emit 0 for local stPres.i64ActiveTurnID */
  {
    bf_push_presence_set_st stP;
    memset(&stP, 0, sizeof(stP));
    stP.i64BotID = 102;
    stP.eState = BF_BOT_ST_STARTING;
    stP.i64ActiveTurnID = 8889;
    stP.i64ActiveConvID = 7778;
    stP.pcActiveTurnUID = "t_uid_fol_8889";
    stP.pcBotUID = "bot_uid_102";
    stP.pcExecDeviceID = "dev_follower";
    ASSERT_EQ(push_presence_set(&stP), DM_OK);
    stP.eState = BF_BOT_ST_TOOL_CALLING;
    ASSERT_EQ(push_presence_set(&stP), DM_OK);
  }
  bf_acp_on_remote_turn_exec(&stExec);
  ASSERT_EQ(g_stCap.u32RemoteFinCnt, 2u);
  pstDoc = dm_json_read(g_stCap.acLastUsageJson, strlen(g_stCap.acLastUsageJson), 1024u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_int(pstRoot, "/active_turn_id", -1), 0);
  ASSERT_EQ(dm_json_int(pstRoot, "/active_conv_id", -1), 0);
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/active_turn_uid", ""), "t_uid_fol_8889");
  dm_json_doc_free(pstDoc);
  bf_acp__presence_set(102, 0, 0, "", BF_BOT_ST_IDLE);

  /* 5d. P1-3: Local presence-busy w/ dead/zero active turn routes through loop breaker <=3/60s */
  bf_chat_requeue_busy_reset(0, 0);
  bf_chat_mailbox_mark_idle(101, 0);
  /* Mark bot 101's prior turn 5001 done so DB has NO live turns for bot 101 */
  stS = (t1148_seed_turn_msg_st){1101, 101, 5001, "done", 0, 0, NULL, 0};
  t1148__db_exec(t1148__seed_tm_db, &stS);
  {
    bf_push_presence_set_st stP;
    memset(&stP, 0, sizeof(stP));
    stP.i64BotID = 101;
    stP.eState = BF_BOT_ST_STARTING;
    stP.i64ActiveTurnID = 5001; /* DEAD turn in DB! */
    stP.i64ActiveConvID = 1101;
    stP.pcActiveTurnUID = "t_uid_5001";
    stP.pcExecDeviceID = "dev_primary";
    ASSERT_EQ(push_presence_set(&stP), DM_OK);
    stP.eState = BF_BOT_ST_TOOL_CALLING;
    ASSERT_EQ(push_presence_set(&stP), DM_OK);
  }
  for (i64I = 1; i64I <= 4; i64I++)
  {
    bf_chat_dispatch_out_st stD;
    int64 i64Tid = 5100 + i64I;
    int64 i64Mid = 91000 + i64I;
    /* Keep conv 1102 isolated from 5001's done turn in conv 1101 */
    stS = (t1148_seed_turn_msg_st){1102,   101,       i64Tid,       "running",
                                   i64Mid, 30 + i64I, "DISPATCHED", i64Tid};
    t1148__db_exec(t1148__seed_tm_db, &stS);
    memset(&stD, 0, sizeof(stD));
    stD.i64ConvID = 1102;
    stD.i64BotID = 101;
    stD.i64TurnID = i64Tid;
    stD.u32FedCount = 1u;
    stD.ai64FedMsgIDs[0] = i64Mid;
    bf_str_copy(stD.acConvKind, sizeof(stD.acConvKind), "dm_bot");
    bf_str_copy(stD.acBotUID, sizeof(stD.acBotUID), "bot_uid_101");
    (void)snprintf(stD.acTurnUID, sizeof(stD.acTurnUID), "t_uid_%lld", (long long)i64Tid);
    /* Prevent auto-drain callback from creating extra turns between iterations */
    bf_chat_mailbox_mark_active(101, "bot_uid_101", 99999, "t_pin", 1101, "dev_primary");
    bf_acp_on_chat_dispatch(&stD, NULL);
    t1148__wait_turn_status(1102, i64Tid, i64Mid, (i64I <= 3) ? "aborted" : "error", &stInsp,
                            2000u);
    if (i64I <= 3)
    {
      ASSERT_STR_EQ(stInsp.acTurnStatus, "aborted");
      ASSERT_STR_EQ(stInsp.acMsgQueueState, "QUEUED");
    }
    else
    {
      ASSERT_STR_EQ(stInsp.acTurnStatus, "error");
      ASSERT_STR_EQ(stInsp.acMsgQueueState, "DISPATCHED");
    }
  }
  bf_chat_mailbox_mark_idle(101, 0);
  bf_acp__presence_set(101, 0, 0, "", BF_BOT_ST_IDLE);
  printf("  [PASS] TC-1148-05: R2 hijack block, follower PK=0 & local presence-busy breaker\n");
  return 0;
}

static bool_t t1148__dev_online(dm_in const char *pcDev, dm_io void *pvUser)
{
  (void)pcDev;
  (void)pvUser;
  return DM_TRUE;
}

int main(void)
{
  bf_test_db_fixture_st stFx;
  bf_svc_push_hooks_st stPushH;
  bf_biz_chat_hooks_st stChatH;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_acp_hooks_st stAcpH;
  size_t uLeakBefore = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  dm_mem_tag_init();
  (void)dm_log_init(NULL, "test_bf1148", DM_LOG_LEVEL_WARN, 0, 0);
  dm_log_set_console(0);
  uLeakBefore = dm_mem_leaked_bytes();
  printf("[test_bf1148_cross_node_busy_requeue] running...\n");
  ASSERT_EQ(bf_test_db_fixture_open_ex(&stFx, "bf1148", NULL, DM_TRUE), DM_OK);
  memset(&stPushH, 0, sizeof(stPushH));
  ASSERT_EQ(bf_svc_push_init(&stPushH), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_primary";
  stChatH.pfIsDeviceOnline = t1148__dev_online;
  stChatH.pfOnDispatch = t1148__on_chat_dispatch;
  ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);
  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_primary";
  stClOpt.pcLocalName = "Primary";
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stAcpH, 0, sizeof(stAcpH));
  stAcpH.pfRemoteFinish = t1148__on_remote_finish;
  stAcpH.pcDataDir = stFx.acDir;
  ASSERT_EQ(bf_api_acp_init(&stAcpH), DM_OK);

  t1148__db_exec(t1148__seed_base_db, NULL);
  t1148__pump(16u);

  if (0 != tc_1148_01_local_dm_bot_and_presence_requeue())
    iRc = 1;
  if ((0 == iRc) && (0 != tc_1148_02_cross_node_requeue_and_race_drain()))
    iRc = 1;
  if ((0 == iRc) && (0 != tc_1148_03_loop_breaker_and_reset()))
    iRc = 1;
  if ((0 == iRc) && (0 != tc_1148_04_non_busy_errors_fail_normally()))
    iRc = 1;
  if ((0 == iRc) && (0 != tc_1148_05_r2_scope_pk_leak_and_local_pres_breaker()))
    iRc = 1;

  t1148__pump(32u);
  bf_api_acp_fini();
  bf_biz_cluster_fini();
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  t1148__pump(32u);
  bf_test_db_fixture_close(&stFx);
  t1148__pump(16u);
  (void)dm_loop_close(dm_default_loop());
  dm_log_close();

  if (0 == iRc)
  {
    ASSERT_EQ(dm_mem_leaked_bytes(), uLeakBefore);
    printf("[test_bf1148_cross_node_busy_requeue] ALL PASS (0B leaked)\n");
  }
  return iRc;
}
