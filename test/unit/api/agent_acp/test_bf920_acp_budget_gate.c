/**
 ******************************************************************************
 * @file    test_bf920_acp_budget_gate.c
 * @brief   BF-920 GAP-BE-02 L2 单元测试：ACP 主派发预算硬熔断闸门（全局/项目隔离、
 *          warn/无限放行、预建流式行零僵尸收敛、远端回传、恢复放行与 0B 泄漏）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_common_util.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/usage/bf_svc_usage_ext.h"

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

typedef struct push_rec
{
  uint16 u16Topic;
  char acJson[1024];
} push_rec_st;

typedef struct remote_fin_rec
{
  uint32 u32Count;
  char acOriginDev[64];
  int64 i64OriginTurnID;
  char acStatus[32];
  char acErrCode[64];
  char acReply[512];
  char acUsage[512];
} remote_fin_rec_st;

typedef struct test_ctx
{
  push_rec_st astPush[128];
  uint32 u32PushCnt;
  remote_fin_rec_st stRemote;
  uint32 u32IdleCalls;
} test_ctx_st;

static test_ctx_st g_stCtx;

static void pump_loop_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void drain_loop_nowait(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < 64u; u32I++)
  {
    if (0 == dm_run(dm_default_loop(), DM_RUN_NOWAIT))
    {
      break;
    }
  }
}

static int on_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                        dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  size_t uCopy = 0u;
  (void)u64ConnID;
  (void)pvUser;
  if ((NULL == pvJson) || (0u == u32Len) || (g_stCtx.u32PushCnt >= 128u))
  {
    return DM_OK;
  }
  uCopy = (u32Len < (sizeof(g_stCtx.astPush[0].acJson) - 1u))
              ? (size_t)u32Len
              : (sizeof(g_stCtx.astPush[0].acJson) - 1u);
  g_stCtx.astPush[g_stCtx.u32PushCnt].u16Topic = u16TopicID;
  memcpy(g_stCtx.astPush[g_stCtx.u32PushCnt].acJson, pvJson, uCopy);
  g_stCtx.astPush[g_stCtx.u32PushCnt].acJson[uCopy] = '\0';
  g_stCtx.u32PushCnt++;
  return DM_OK;
}

static int on_chat_push_emit(dm_in uint16 u16Topic, dm_in const char *pcTag,
                             dm_in const char *pcJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL != pcJson)
  {
    return push_emit(u16Topic, (NULL != pcTag) ? pcTag : "", pcJson, u32Len);
  }
  return DM_OK;
}

static void on_bot_turn_idle(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)i64BotID;
  (void)pvUser;
  g_stCtx.u32IdleCalls++;
}

static void on_remote_finish(dm_in const bf_cluster_rturn_finish_in_st *pstIn, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL == pstIn)
  {
    return;
  }
  g_stCtx.stRemote.u32Count++;
  g_stCtx.stRemote.i64OriginTurnID = pstIn->i64OriginTurnID;
  bf_str_copy(g_stCtx.stRemote.acOriginDev, sizeof(g_stCtx.stRemote.acOriginDev),
              (NULL != pstIn->pcOriginDeviceID) ? pstIn->pcOriginDeviceID : "");
  bf_str_copy(g_stCtx.stRemote.acStatus, sizeof(g_stCtx.stRemote.acStatus),
              (NULL != pstIn->pcStatus) ? pstIn->pcStatus : "");
  bf_str_copy(g_stCtx.stRemote.acErrCode, sizeof(g_stCtx.stRemote.acErrCode),
              (NULL != pstIn->pcErrCode) ? pstIn->pcErrCode : "");
  bf_str_copy(g_stCtx.stRemote.acReply, sizeof(g_stCtx.stRemote.acReply),
              (NULL != pstIn->pcReplyText) ? pstIn->pcReplyText : "");
  bf_str_copy(g_stCtx.stRemote.acUsage, sizeof(g_stCtx.stRemote.acUsage),
              (NULL != pstIn->pcUsageJson) ? pstIn->pcUsageJson : "");
}

typedef struct rc_wait
{
  int iPending;
  int iRc;
} rc_wait_st;

static void on_rc_done(dm_in int iRc, dm_io void *pvUser)
{
  rc_wait_st *pstW = (rc_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static int wait_rc(dm_io rc_wait_st *pstW)
{
  while (pstW->iPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  return pstW->iRc;
}

typedef struct bot_create_wait
{
  int iPending;
  int iRc;
  bf_chat_bot_create_out_st stOut;
} bot_create_wait_st;

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                           dm_io void *pvUser)
{
  bot_create_wait_st *pstW = (bot_create_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending--;
}

typedef struct bot_vendor_job
{
  int64 i64BotID;
  rc_wait_st stW;
} bot_vendor_job_st;

static int set_bot_noop_vendor_work(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bot_vendor_job_st *pstJ = (bot_vendor_job_st *)pvUser;
  char acSql[160];

  (void)snprintf(
      acSql, sizeof(acSql),
      "UPDATE chat_bot_device_binding SET vendor = 'bf920_noop_cli' WHERE bot_id = %lld;",
      (long long)pstJ->i64BotID);
  return dm_db_exec(pstDb, acSql);
}

static void set_bot_noop_vendor_done(dm_in int iRc, dm_io void *pvUser)
{
  bot_vendor_job_st *pstJ = (bot_vendor_job_st *)pvUser;
  pstJ->stW.iRc = iRc;
  pstJ->stW.iPending--;
}

static int create_test_bot(dm_in int64 i64ProjID, dm_in const char *pcName,
                           dm_out bf_chat_bot_create_out_st *pstOut)
{
  bf_chat_bot_create_in_st stIn;
  bot_create_wait_st stW;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ProjID = i64ProjID;
  stIn.pcName = pcName;
  stIn.pcRole = "worker";
  stIn.pcVendor = "codex";
  stIn.pcModel = "test-model";
  stIn.pcEffort = "low";
  stIn.pcPermMode = "default";
  stIn.pcExecDeviceID = "dev_bf920";

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stIn, on_bot_created, &stW), DM_OK);
  while (stW.iPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  ASSERT_EQ(stW.iRc, DM_OK);
  {
    bot_vendor_job_st stVJ;
    memset(&stVJ, 0, sizeof(stVJ));
    stVJ.i64BotID = stW.stOut.i64BotID;
    stVJ.stW.iPending = 1;
    ASSERT_EQ(dm_db_submit(set_bot_noop_vendor_work, set_bot_noop_vendor_done, &stVJ), DM_OK);
    ASSERT_EQ(wait_rc(&stVJ.stW), DM_OK);
  }
  *pstOut = stW.stOut;
  return 0;
}

static int set_budget_sync(dm_in const char *pcScopeType, dm_in int64 i64ScopeID,
                           dm_in double dWarnUsd, dm_in double dBlockUsd, dm_in bool_t bEnabled)
{
  bf_usage_budget_cfg_st stBud;
  rc_wait_st stW = {1, DM_OK};

  memset(&stBud, 0, sizeof(stBud));
  stBud.pcScopeType = pcScopeType;
  stBud.i64ScopeID = i64ScopeID;
  stBud.pcPeriod = "daily";
  stBud.dWarnUsd = dWarnUsd;
  stBud.dBlockUsd = dBlockUsd;
  stBud.bEnabled = bEnabled;

  ASSERT_EQ(usage_budget_set(&stBud, on_rc_done, &stW), DM_OK);
  ASSERT_EQ(wait_rc(&stW), DM_OK);
  return 0;
}

static int record_spend_sync(dm_in int64 i64ProjID, dm_in int64 i64TurnID, dm_in double dCostUsd)
{
  bf_usage_turn_in_st stTurn;
  rc_wait_st stW = {1, DM_OK};
  int64 i64Now = bf_now_utc_ms();

  memset(&stTurn, 0, sizeof(stTurn));
  stTurn.i64TurnID = i64TurnID;
  stTurn.i64ProjID = i64ProjID;
  stTurn.i64ConvID = 9200 + i64ProjID;
  stTurn.i64BotID = 920 + i64ProjID;
  stTurn.pcDeviceID = "dev_bf920";
  stTurn.pcVendor = "claude";
  stTurn.pcModel = "claude-sonnet-4-5";
  stTurn.i64RawInputTokens = 100;
  stTurn.i64RawOutputTokens = 50;
  stTurn.dUpstreamCostUsd = dCostUsd;
  stTurn.i64StartMs = i64Now;
  stTurn.i64FirstChunkMs = i64Now;
  stTurn.i64EndMs = i64Now;
  stTurn.pcDataSource = "acp";

  ASSERT_EQ(usage_record_turn_async(&stTurn, on_rc_done, &stW), DM_OK);
  ASSERT_EQ(wait_rc(&stW), DM_OK);
  return 0;
}

typedef struct seed_turn_job
{
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  int64 i64HumanMsgID;
  int64 i64ConvSeq;
} seed_turn_job_st;

static int seed_turn_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  seed_turn_job_st *pstJ = (seed_turn_job_st *)pvUser;
  char acSql[512];
  int iRc = DM_OK;

  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT OR REPLACE INTO chat_turn "
                 "(id, turn_uid, proj_id, conv_id, bot_id, status, exec_device_id, started_ms, "
                 " fed_msg_ids_json) "
                 "VALUES (%lld, 'trn_bf920_%lld', %lld, %lld, %lld, 'streaming', 'dev_bf920', "
                 "1000, '[%lld]');",
                 (long long)pstJ->i64TurnID, (long long)pstJ->i64TurnID, (long long)pstJ->i64ProjID,
                 (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID,
                 (long long)pstJ->i64HumanMsgID);
  iRc = dm_db_exec(pstDb, acSql);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT OR REPLACE INTO chat_msg "
      "(id, msg_uid, conv_id, conv_seq, client_msg_id, sender_type, sender_bot_id, msg_kind, "
      " body_text, card_json, attachments_json, queue_state, reply_to_msg_id, fed_turn_id, "
      " turn_id, status, origin_device_id, created_ms, updated_ms) "
      "VALUES (%lld, 'msg_bf920_%lld', %lld, %lld, '', 'human', 0, 'text', 'hello budget', '{}', "
      " '[]', 'DISPATCHED', 0, %lld, 0, 'done', 'dev_bf920', 1000, 1000);",
      (long long)pstJ->i64HumanMsgID, (long long)pstJ->i64HumanMsgID, (long long)pstJ->i64ConvID,
      (long long)pstJ->i64ConvSeq, (long long)pstJ->i64TurnID);
  iRc = dm_db_exec(pstDb, acSql);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(acSql, sizeof(acSql),
                 "UPDATE chat_conv SET last_seq = MAX(last_seq, %lld) WHERE id = %lld;",
                 (long long)pstJ->i64ConvSeq, (long long)pstJ->i64ConvID);
  return dm_db_exec(pstDb, acSql);
}

typedef struct turn_inspect_job
{
  int64 i64TurnID;
  char acTurnStatus[32];
  char acUsageJson[512];
  char acBotReply[512];
  char acBotMsgStatus[32];
  int64 i64StreamingCnt;
} turn_inspect_job_st;

static int inspect_turn_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  turn_inspect_job_st *pstQ = (turn_inspect_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb, "SELECT status, usage_json FROM chat_turn WHERE id=?1;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstQ->i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_str_copy(pstQ->acTurnStatus, sizeof(pstQ->acTurnStatus), dm_db_col_text(pstStmt, 0));
      bf_str_copy(pstQ->acUsageJson, sizeof(pstQ->acUsageJson), dm_db_col_text(pstStmt, 1));
    }
    dm_db_finalize(pstStmt);
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT body_text, status FROM chat_msg WHERE turn_id=?1 AND sender_type='bot' "
                   "ORDER BY id DESC LIMIT 1;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstQ->i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_str_copy(pstQ->acBotReply, sizeof(pstQ->acBotReply), dm_db_col_text(pstStmt, 0));
      bf_str_copy(pstQ->acBotMsgStatus, sizeof(pstQ->acBotMsgStatus), dm_db_col_text(pstStmt, 1));
    }
    dm_db_finalize(pstStmt);
  }
  iRc = dm_db_prep(pstDb, "SELECT COUNT(*) FROM chat_msg WHERE status='streaming';", &pstStmt);
  if (DM_OK == iRc)
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstQ->i64StreamingCnt = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  return DM_OK;
}

typedef struct sync_db_wrap
{
  int (*pfJob)(dm_in dm_db_st *, dm_io void *);
  void *pvUser;
  rc_wait_st stW;
} sync_db_wrap_st;

static int sync_db_trampoline(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sync_db_wrap_st *pstWrap = (sync_db_wrap_st *)pvUser;
  return pstWrap->pfJob(pstDb, pstWrap->pvUser);
}

static void sync_db_done(dm_in int iRc, dm_io void *pvUser)
{
  sync_db_wrap_st *pstWrap = (sync_db_wrap_st *)pvUser;
  pstWrap->stW.iRc = iRc;
  pstWrap->stW.iPending--;
}

static int run_db_sync(int (*pfJob)(dm_in dm_db_st *, dm_io void *), void *pvUser)
{
  sync_db_wrap_st stWrap;
  memset(&stWrap, 0, sizeof(stWrap));
  stWrap.pfJob = pfJob;
  stWrap.pvUser = pvUser;
  stWrap.stW.iPending = 1;
  ASSERT_EQ(dm_db_submit(sync_db_trampoline, sync_db_done, &stWrap), DM_OK);
  ASSERT_EQ(wait_rc(&stWrap.stW), DM_OK);
  return 0;
}

static int dispatch_and_wait_idle(dm_in int64 i64ProjID,
                                  dm_in const bf_chat_bot_create_out_st *pstBot,
                                  dm_in int64 i64TurnID, dm_in int64 i64HumanMsgID,
                                  dm_in int64 i64ConvSeq, dm_out turn_inspect_job_st *pstOut)
{
  seed_turn_job_st stSeed;
  bf_chat_dispatch_out_st stDisp;
  uint32 u32IdleBefore = g_stCtx.u32IdleCalls;
  uint64 u64Deadline = 0u;
  char acTurnUid[64];

  stSeed.i64ProjID = i64ProjID;
  stSeed.i64ConvID = pstBot->i64DmConvID;
  stSeed.i64BotID = pstBot->i64BotID;
  stSeed.i64TurnID = i64TurnID;
  stSeed.i64HumanMsgID = i64HumanMsgID;
  stSeed.i64ConvSeq = i64ConvSeq;
  ASSERT_EQ(run_db_sync(seed_turn_db_job, &stSeed), 0);

  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64TurnID = i64TurnID;
  stDisp.i64ConvID = pstBot->i64DmConvID;
  stDisp.i64BotID = pstBot->i64BotID;
  stDisp.i64LastMsgID = i64HumanMsgID;
  stDisp.u32FedCount = 1u;
  stDisp.ai64FedMsgIDs[0] = i64HumanMsgID;
  stDisp.pcMergedPrompt = "hello budget gate";
  (void)snprintf(acTurnUid, sizeof(acTurnUid), "trn_bf920_%lld", (long long)i64TurnID);
  bf_str_copy(stDisp.acTurnUID, sizeof(stDisp.acTurnUID), acTurnUid);
  bf_str_copy(stDisp.acBotUID, sizeof(stDisp.acBotUID), pstBot->acBotUID);
  bf_str_copy(stDisp.acConvKind, sizeof(stDisp.acConvKind), "dm_human");
  bf_str_copy(stDisp.acExecDeviceID, sizeof(stDisp.acExecDeviceID), "dev_bf920");

  bf_acp_on_chat_dispatch(&stDisp, NULL);

  u64Deadline = (uint64)bf_now_mono_ms() + 3000u;
  while ((g_stCtx.u32IdleCalls == u32IdleBefore) && ((uint64)bf_now_mono_ms() < u64Deadline))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  ASSERT_TRUE(g_stCtx.u32IdleCalls > u32IdleBefore);
  pump_loop_ms(20u);

  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64TurnID = i64TurnID;
  ASSERT_EQ(run_db_sync(inspect_turn_db_job, pstOut), 0);
  return 0;
}

static int assert_zero_runtime_leaks(void)
{
  int64 ai64Turns[8];
  bf_acp_slot_view_st astSlots[8];
  bf_proc_info_st astProcs[8];
  uint32 u32Slots = 99u;
  uint32 u32Procs = 99u;

  ASSERT_EQ(bf_acp_list_active_turns(ai64Turns, 8u, NULL), 0u);
  ASSERT_EQ(bf_acp_pool_list(astSlots, 8u, &u32Slots), DM_OK);
  ASSERT_EQ(u32Slots, 0u);
  ASSERT_EQ(proc_list(astProcs, 8u, &u32Procs), DM_OK);
  ASSERT_EQ(u32Procs, 0u);
  return 0;
}

static bool_t push_has_substr(dm_in const char *pcA, dm_in const char *pcB)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < g_stCtx.u32PushCnt; u32I++)
  {
    if ((NULL != strstr(g_stCtx.astPush[u32I].acJson, pcA)) &&
        ((NULL == pcB) || (NULL != strstr(g_stCtx.astPush[u32I].acJson, pcB))))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

int main(void)
{
  char acTmp[256];
  char acDir[512];
  char acDb[560];
  uint8 au8Rand[4];
  size_t uTmpLen = sizeof(acTmp);
  size_t uLeakBefore = 0u;
  bf_svc_push_hooks_st stPushH;
  bf_biz_chat_hooks_st stChatH;
  bf_api_acp_hooks_st stAcpH;
  bf_chat_bot_create_out_st stBotA;
  bf_chat_bot_create_out_st stBotB;
  turn_inspect_job_st stInsp;
  bf_push_presence_st stPres;

  dm_set_loop_thread();
  dm_mem_tag_init();
  (void)dm_log_init(NULL, "test_bf920_acp_budget", DM_LOG_LEVEL_WARN, 0, 0);
  dm_log_set_console(0);
  uLeakBefore = dm_mem_leaked_bytes();
  memset(&g_stCtx, 0, sizeof(g_stCtx));

  ASSERT_EQ(dm_os_tmpdir(acTmp, &uTmpLen), 0);
  ASSERT_EQ(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(acDir, sizeof(acDir), "%s/bf920_acp_bud_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf920_acp_bud.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_proc_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stPushH, 0, sizeof(stPushH));
  stPushH.pfSend = on_push_send;
  ASSERT_EQ(bf_svc_push_init(&stPushH), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add_local_only(1u, 0xFFFFFFFFu), DM_OK);
  ASSERT_EQ(bf_svc_usage_init(NULL), DM_OK);

  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_bf920";
  stChatH.pfPushEmit = on_chat_push_emit;
  ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);

  memset(&stAcpH, 0, sizeof(stAcpH));
  stAcpH.pcDataDir = acDir;
  stAcpH.bDispatchToBiz = DM_TRUE;
  stAcpH.pfOnBotTurnIdle = on_bot_turn_idle;
  stAcpH.pfRemoteFinish = on_remote_finish;
  ASSERT_EQ(bf_api_acp_init(&stAcpH), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Error classifier sanity check */
  ASSERT_TRUE(0 == strcmp(bf_acp__classify_err_code(
                              "BF_ACCT_E_BUDGET_BLOCKED (-203001): budget limit exceeded"),
                          "BF_ACCT_E_BUDGET_BLOCKED"));

  /* Create Bot A (proj 101) and Bot B (proj 102) */
  ASSERT_EQ(create_test_bot(101, "BotA_P101", &stBotA), 0);
  ASSERT_EQ(create_test_bot(102, "BotB_P102", &stBotB), 0);

  /* BF-P3T1-BUD-006: Global block_usd blocks local ACP dispatch before spawn */
  ASSERT_EQ(set_budget_sync("global", 0, 0.02, 0.05, DM_TRUE), 0);
  ASSERT_EQ(record_spend_sync(101, 920001, 0.06), 0);
  g_stCtx.u32PushCnt = 0u;
  ASSERT_EQ(dispatch_and_wait_idle(101, &stBotA, 921001, 922001, 1, &stInsp), 0);
  ASSERT_TRUE(0 == strcmp(stInsp.acTurnStatus, "error"));
  ASSERT_TRUE(NULL != strstr(stInsp.acUsageJson, "\"abort_reason\":\"budget_blocked\""));
  ASSERT_TRUE(NULL != strstr(stInsp.acBotReply, "BF_ACCT_E_BUDGET_BLOCKED"));
  ASSERT_TRUE(NULL != strstr(stInsp.acBotReply, "-203001"));
  ASSERT_EQ(stInsp.i64StreamingCnt, 0LL);
  ASSERT_TRUE(DM_TRUE == push_has_substr("\"error_code\":\"BF_ACCT_E_BUDGET_BLOCKED\"",
                                         "\"abort_reason\":\"budget_blocked\""));
  ASSERT_EQ(assert_zero_runtime_leaks(), 0);
  printf("  [PASS] BF-P3T1-BUD-006: global block_usd hard-blocks local ACP dispatch (0 spawn)\n");

  /* BF-P3T1-BUD-007: Project 101 blocked while Project 102 passes budget gate */
  ASSERT_EQ(set_budget_sync("global", 0, 0.0, 0.0, DM_FALSE), 0);
  ASSERT_EQ(set_budget_sync("project", 101, 0.02, 0.05, DM_TRUE), 0);
  ASSERT_EQ(dispatch_and_wait_idle(101, &stBotA, 921002, 922002, 3, &stInsp), 0);
  ASSERT_TRUE(NULL != strstr(stInsp.acBotReply, "BF_ACCT_E_BUDGET_BLOCKED"));
  ASSERT_TRUE(NULL != strstr(stInsp.acUsageJson, "\"abort_reason\":\"budget_blocked\""));

  ASSERT_EQ(dispatch_and_wait_idle(102, &stBotB, 921003, 922003, 1, &stInsp), 0);
  ASSERT_TRUE(NULL == strstr(stInsp.acBotReply, "BF_ACCT_E_BUDGET_BLOCKED"));
  ASSERT_TRUE(NULL == strstr(stInsp.acUsageJson, "budget_blocked"));
  ASSERT_TRUE(NULL != strstr(stInsp.acBotReply, "failed to acquire ACP slot"));
  ASSERT_EQ(assert_zero_runtime_leaks(), 0);
  printf("  [PASS] BF-P3T1-BUD-007: project=101 blocked, project=102 isolated & allowed\n");

  /* BF-P3T1-BUD-008: warn_usd only (below block_usd) & block_usd==0 unlimited MUST NOT block */
  ASSERT_EQ(set_budget_sync("project", 101, 0.02, 1.00, DM_TRUE), 0);
  ASSERT_EQ(dispatch_and_wait_idle(101, &stBotA, 921004, 922004, 5, &stInsp), 0);
  ASSERT_TRUE(NULL == strstr(stInsp.acBotReply, "BF_ACCT_E_BUDGET_BLOCKED"));
  ASSERT_TRUE(NULL != strstr(stInsp.acBotReply, "failed to acquire ACP slot"));

  ASSERT_EQ(set_budget_sync("project", 101, 0.01, 0.0, DM_TRUE), 0);
  ASSERT_EQ(dispatch_and_wait_idle(101, &stBotA, 921005, 922005, 7, &stInsp), 0);
  ASSERT_TRUE(NULL == strstr(stInsp.acBotReply, "BF_ACCT_E_BUDGET_BLOCKED"));
  ASSERT_TRUE(NULL != strstr(stInsp.acBotReply, "failed to acquire ACP slot"));
  ASSERT_EQ(assert_zero_runtime_leaks(), 0);
  printf("  [PASS] BF-P3T1-BUD-008: warn_usd & block_usd==0 unlimited do not block ACP\n");

  /* BF-P3T1-BUD-009: 3 consecutive blocked turns -> 0 zombie streaming rows & 0 slot/presence
   * stuck */
  ASSERT_EQ(set_budget_sync("global", 0, 0.02, 0.05, DM_TRUE), 0);
  {
    int64 i64K = 0;
    for (i64K = 0; i64K < 3; i64K++)
    {
      ASSERT_EQ(dispatch_and_wait_idle(101, &stBotA, 921010 + i64K, 922010 + i64K, 9 + (i64K * 2),
                                       &stInsp),
                0);
      ASSERT_TRUE(0 == strcmp(stInsp.acTurnStatus, "error"));
      ASSERT_TRUE(NULL != strstr(stInsp.acUsageJson, "\"abort_reason\":\"budget_blocked\""));
      ASSERT_EQ(stInsp.i64StreamingCnt, 0LL);
    }
  }
  memset(&stPres, 0, sizeof(stPres));
  if (DM_OK == push_presence_get(stBotA.i64BotID, &stPres))
  {
    ASSERT_TRUE(BF_BOT_ST_STARTING != stPres.eState);
    ASSERT_TRUE(BF_BOT_ST_STREAMING != stPres.eState);
  }
  ASSERT_EQ(assert_zero_runtime_leaks(), 0);
  printf("  [PASS] BF-P3T1-BUD-009: 3x blocked precreate turns -> 0 zombie streaming rows\n");

  /* BF-P3T1-BUD-010: remote turn exec blocked -> pfRemoteFinish propagates error cleanly */
  {
    bf_acp_remote_turn_req_st stRem;
    uint32 u32IdleBefore = g_stCtx.u32IdleCalls;
    uint64 u64Deadline = 0u;

    memset(&g_stCtx.stRemote, 0, sizeof(g_stCtx.stRemote));
    memset(&stRem, 0, sizeof(stRem));
    stRem.stDisp.i64TurnID = 921020;
    stRem.stDisp.i64ConvID = stBotA.i64DmConvID;
    stRem.stDisp.i64BotID = stBotA.i64BotID;
    stRem.stDisp.pcMergedPrompt = "remote hello budget";
    bf_str_copy(stRem.stDisp.acTurnUID, sizeof(stRem.stDisp.acTurnUID), "trn_bf920_remote_20");
    bf_str_copy(stRem.stDisp.acBotUID, sizeof(stRem.stDisp.acBotUID), stBotA.acBotUID);
    bf_str_copy(stRem.stDisp.acConvKind, sizeof(stRem.stDisp.acConvKind), "dm_human");
    bf_str_copy(stRem.stDisp.acExecDeviceID, sizeof(stRem.stDisp.acExecDeviceID), "dev_bf920");
    bf_str_copy(stRem.acOriginDeviceID, sizeof(stRem.acOriginDeviceID), "dev_origin_node");
    stRem.i64OriginTurnID = 88801;
    stRem.i64OriginConvID = 77701;
    stRem.i64OriginBotID = 66601;

    bf_acp_on_remote_turn_exec(&stRem);
    u64Deadline = (uint64)bf_now_mono_ms() + 3000u;
    while ((g_stCtx.u32IdleCalls == u32IdleBefore) && ((uint64)bf_now_mono_ms() < u64Deadline))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      dm_sleep(2u);
    }
    ASSERT_EQ(g_stCtx.stRemote.u32Count, 1u);
    ASSERT_TRUE(0 == strcmp(g_stCtx.stRemote.acOriginDev, "dev_origin_node"));
    ASSERT_EQ(g_stCtx.stRemote.i64OriginTurnID, 88801LL);
    ASSERT_TRUE(0 == strcmp(g_stCtx.stRemote.acStatus, "error"));
    ASSERT_TRUE(0 == strcmp(g_stCtx.stRemote.acErrCode, "BF_ACCT_E_BUDGET_BLOCKED"));
    ASSERT_TRUE(NULL != strstr(g_stCtx.stRemote.acReply, "BF_ACCT_E_BUDGET_BLOCKED"));
    ASSERT_TRUE(NULL != strstr(g_stCtx.stRemote.acUsage, "\"abort_reason\":\"budget_blocked\""));
    ASSERT_EQ(assert_zero_runtime_leaks(), 0);
  }
  printf("  [PASS] BF-P3T1-BUD-010: remote turn exec propagates BF_ACCT_E_BUDGET_BLOCKED\n");

  /* BF-P3T1-BUD-011: clearing/raising block_usd immediately unblocks same Bot A */
  ASSERT_EQ(set_budget_sync("global", 0, 0.0, 0.0, DM_FALSE), 0);
  ASSERT_EQ(set_budget_sync("project", 101, 0.0, 0.0, DM_TRUE), 0);
  ASSERT_EQ(dispatch_and_wait_idle(101, &stBotA, 921030, 922030, 20, &stInsp), 0);
  ASSERT_TRUE(NULL == strstr(stInsp.acBotReply, "BF_ACCT_E_BUDGET_BLOCKED"));
  ASSERT_TRUE(NULL == strstr(stInsp.acBotReply, "BOT_BUSY"));
  ASSERT_TRUE(NULL != strstr(stInsp.acBotReply, "failed to acquire ACP slot"));
  ASSERT_EQ(stInsp.i64StreamingCnt, 0LL);
  ASSERT_EQ(assert_zero_runtime_leaks(), 0);
  printf("  [PASS] BF-P3T1-BUD-011: clearing block_usd immediately restores Bot A dispatch\n");

  /* Teardown in reverse init order & verify 0B memory leak */
  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_svc_usage_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  dm_db_close();
  pump_loop_ms(30u);
  drain_loop_nowait();
  (void)dm_loop_close(dm_default_loop());
  dm_log_close();
  (void)dm_fs_rm_rf(acDir);

  ASSERT_EQ(dm_mem_leaked_bytes(), uLeakBefore);
  ASSERT_EQ(dm_mem_bad_free_count(), 0u);
  printf("[PASS] test_bf920_acp_budget_gate (BUD-006..011, leaked=0B, bad_free=0)\n");
  return 0;
}
