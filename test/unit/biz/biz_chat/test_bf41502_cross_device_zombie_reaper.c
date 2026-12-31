/**
 ******************************************************************************
 * @file    test_bf41502_cross_device_zombie_reaper.c
 * @brief   BF-41502 L1 单元测试：跨设备迁移僵死 starting 轮次收割器（启动+实时+打断/插队）
 *          - TC-41502-01: 启动恢复收割已迁入本机 Bot 的跨机僵死 starting 轮次与流式消息，
 *                         同时保护远端真活跃轮次不被误杀。
 *          - TC-41502-02: 实时发消息复现 #11153（跨机 starting 轮次 + 空壳占位）立即收割
 *                         并直发人类消息（非永久 QUEUED）。
 *          - TC-41502-03: 负向保护：live snap 中的本机活跃轮次与真远端活跃轮次绝不被误收割。
 *          - TC-41502-04: 运行时返回 DM_NOT_FOUND 时，INTERRUPT 与 STEER 优雅收割僵死 DB 轮次
 *                         并自动排空派发人类消息。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/mem.h>

#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <string.h>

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

#define ASSERT_STR_EQ(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    if ((NULL == (a)) || (NULL == (b)) || (0 != strcmp((a), (b))))                                 \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,                    \
                    (NULL != (a)) ? (a) : "(null)", (NULL != (b)) ? (b) : "(null)");               \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct sql_wait
{
  const char *pcSql;
  int64 i64Arg;
  int iRc;
  int64 i64Out;
  char acOut[256];
  int iPending;
} sql_wait_st;

typedef struct send_wait
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} send_wait_st;

typedef struct reap_wait
{
  int iPending;
  int iRc;
  int64 i64BotID;
  int64 i64NowMs;
  int64 i64ActiveOut;
  bf_chat_rt_snap_st stSnap;
} reap_wait_st;

typedef struct test_spy
{
  int64 ai64LiveTurns[8];
  uint32 u32LiveCnt;
  bool_t bCanSteer;
  int iSteerRc;
  int iInterruptRc;
  uint32 u32DispCnt;
  int64 i64LastDispTurnID;
  uint32 u32SteerCnt;
  uint32 u32InterruptCnt;
} test_spy_st;

static test_spy_st g_stSpy;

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

static void pump_disp(dm_in uint32 u32TargetCnt, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while ((g_stSpy.u32DispCnt < u32TargetCnt) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int exec_sql_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_wait_st *pstW = (sql_wait_st *)pvUser;
  return dm_db_exec(pstDb, pstW->pcSql);
}

static int query_int_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_wait_st *pstW = (sql_wait_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstW->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (pstW->i64Arg > 0)
    (void)dm_db_bind_int64(pstS, 1, pstW->i64Arg);
  if (DM_DB_ROW == dm_db_step(pstS))
    pstW->i64Out = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}

static int query_str_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_wait_st *pstW = (sql_wait_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstW->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (pstW->i64Arg > 0)
    (void)dm_db_bind_int64(pstS, 1, pstW->i64Arg);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcT = dm_db_col_text(pstS, 0);
    if (NULL != pcT)
      (void)snprintf(pstW->acOut, sizeof(pstW->acOut), "%s", pcT);
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void sql_done_cb(dm_in int iRc, dm_io void *pvUser)
{
  sql_wait_st *pstW = (sql_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static int exec_sql_sync(const char *pcSql)
{
  sql_wait_st stW;
  memset(&stW, 0, sizeof(stW));
  stW.pcSql = pcSql;
  stW.iPending = 1;
  if (DM_OK != dm_db_submit(exec_sql_job, sql_done_cb, &stW))
    return DM_FAILD;
  pump_until(&stW.iPending, 2000u);
  return stW.iRc;
}

static int64 query_int_sync(const char *pcSql, int64 i64Arg)
{
  sql_wait_st stW;
  memset(&stW, 0, sizeof(stW));
  stW.pcSql = pcSql;
  stW.i64Arg = i64Arg;
  stW.iPending = 1;
  if (DM_OK != dm_db_submit(query_int_job, sql_done_cb, &stW))
    return -1;
  pump_until(&stW.iPending, 2000u);
  return stW.i64Out;
}

static int query_str_sync(const char *pcSql, int64 i64Arg, char *pcOut, size_t uCap)
{
  sql_wait_st stW;
  memset(&stW, 0, sizeof(stW));
  stW.pcSql = pcSql;
  stW.i64Arg = i64Arg;
  stW.iPending = 1;
  if (DM_OK != dm_db_submit(query_str_job, sql_done_cb, &stW))
    return DM_FAILD;
  pump_until(&stW.iPending, 2000u);
  if (DM_OK == stW.iRc)
    (void)snprintf(pcOut, uCap, "%s", stW.acOut);
  return stW.iRc;
}

static int reap_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  reap_wait_st *pstW = (reap_wait_st *)pvUser;
  return bf_chat__db_has_active_turn_reap(pstDb, pstW->i64BotID, &pstW->stSnap, pstW->i64NowMs,
                                          &pstW->i64ActiveOut);
}

static void reap_done_cb(dm_in int iRc, dm_io void *pvUser)
{
  reap_wait_st *pstW = (reap_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static void send_done_cb(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                         dm_io void *pvUser)
{
  send_wait_st *pstW = (send_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

static bool_t spy_dev_online(dm_in const char *pcDev, dm_io void *pvUser)
{
  (void)pcDev;
  (void)pvUser;
  return DM_TRUE;
}

static uint32 spy_list_live_turns(dm_out int64 *pi64TurnIDs, dm_in uint32 u32Cap,
                                  dm_io void *pvUser)
{
  uint32 u32N = (g_stSpy.u32LiveCnt < u32Cap) ? g_stSpy.u32LiveCnt : u32Cap;
  uint32 u32I = 0u;
  (void)pvUser;
  for (u32I = 0u; u32I < u32N; u32I++)
    pi64TurnIDs[u32I] = g_stSpy.ai64LiveTurns[u32I];
  return u32N;
}

static bool_t spy_can_steer(dm_in int64 i64B, dm_in int64 i64C, dm_in const char *pcV,
                            dm_io void *pvU)
{
  (void)i64B;
  (void)i64C;
  (void)pcV;
  (void)pvU;
  return g_stSpy.bCanSteer;
}

static void spy_on_dispatch(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL == pstOut)
    return;
  g_stSpy.u32DispCnt++;
  g_stSpy.i64LastDispTurnID = pstOut->i64TurnID;
}

static int spy_on_steer(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvUser)
{
  (void)pstOut;
  (void)pvUser;
  g_stSpy.u32SteerCnt++;
  return g_stSpy.iSteerRc;
}

static int spy_on_interrupt(dm_in int64 i64TurnID, dm_in int64 i64BotID, dm_in int64 i64ConvID,
                            dm_in int64 i64MsgID, dm_in bool_t bResumeOldConv, dm_io void *pvUser)
{
  (void)i64TurnID;
  (void)i64BotID;
  (void)i64ConvID;
  (void)i64MsgID;
  (void)bResumeOldConv;
  (void)pvUser;
  g_stSpy.u32InterruptCnt++;
  return g_stSpy.iInterruptRc;
}

static int seed_migrated_fixture(void)
{
  char acSql[1024];
  int64 i64Now = bf_now_utc_ms();

  ASSERT_EQ(DM_OK, exec_sql_sync("DELETE FROM chat_turn; DELETE FROM chat_msg; "
                                 "DELETE FROM chat_conv_member; DELETE FROM chat_conv; "
                                 "DELETE FROM chat_bot_device_binding; DELETE FROM chat_bot; "
                                 "DELETE FROM chat_proj;"));
  ASSERT_EQ(DM_OK, exec_sql_sync("INSERT INTO chat_proj(id,proj_uid,name,manager_bot_id,archived,"
                                 "created_ms,updated_ms) VALUES(1,'p_41502','P41502',1,0,10,10);"));
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,role_name,exec_device_id,bind_epoch,org_role,"
      "created_ms,updated_ms) VALUES"
      "(1,'b_dir',1,'Director','director','dev_mac_new',2,'director',%lld,%lld),"
      "(2,'b_rem',1,'RemoteWorker','worker','dev_remote_live',1,'worker',%lld,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO chat_bot_device_binding(bot_id,device_id,vendor,model,enabled,"
                 "updated_ms) VALUES"
                 "(1,'dev_mac_new','agy','gemini-4-neon-high',1,%lld),"
                 "(2,'dev_remote_live','agy','gemini-4-neon-high',1,%lld);",
                 (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,dissolved,created_ms,"
                 "updated_ms) VALUES"
                 "(10,'c_dir',1,'dm_human','Director DM',0,%lld,%lld),"
                 "(20,'c_rem',1,'dm_human','Remote DM',0,%lld,%lld);",
                 (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES"
                 "(10,1,%lld),(20,2,%lld);",
                 (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
  return 0;
}

static int tc_41502_01_boot_recovery_migrated_bot(const bf_biz_chat_hooks_st *pstHooks)
{
  char acSql[1024];
  char acStatus[64];
  char acErr[128];
  int64 i64Now = bf_now_utc_ms();

  ASSERT_EQ(0, seed_migrated_fixture());
  /* Bot 1 migrated to dev_mac_new, stale starting turn #11153 from dev_old_win + 2 streaming msgs
   */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,bind_epoch,"
      "trigger_by,status,started_ms) VALUES"
      "(11153,'t_11153',1,10,1,'dev_old_win',1,'human','starting',%lld),"
      "(11154,'t_11154',1,20,2,'dev_remote_live',1,'human','running',%lld);",
      (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,"
      "body_text,thinking_text,blocks_json,turn_id,queue_state,status,created_ms,updated_ms) VALUES"
      "(1001,'m_1001',10,1,'bot',1,'text','','','[]',11153,'SENT','streaming',%lld,%lld),"
      "(1002,'m_1002',10,2,'bot',1,'text','partial draft','','[]',11153,'SENT','streaming',%lld,"
      "%lld),"
      "(1003,'m_1003',20,1,'bot',2,'text','remote draft','','[]',11154,'SENT','streaming',%lld,"
      "%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));

  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(DM_OK, bf_biz_chat_init(pstHooks));
  dm_set_init_phase(DM_FALSE);

  acStatus[0] = '\0';
  acErr[0] = '\0';
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 11153, acStatus, 64u));
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT error_msg FROM chat_turn WHERE id=?1;", 11153, acErr, 128u));
  ASSERT_STR_EQ(acStatus, "interrupted");
  ASSERT_STR_EQ(acErr, "stale cross-device turn recovered");
  ASSERT_EQ(0, query_int_sync("SELECT COUNT(*) FROM chat_msg WHERE id=?1;", 1001));
  ASSERT_EQ(DM_OK, query_str_sync("SELECT status FROM chat_msg WHERE id=?1;", 1002, acStatus, 64u));
  ASSERT_STR_EQ(acStatus, "interrupted");

  /* Genuine active remote turn & streaming placeholder must stay untouched */
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 11154, acStatus, 64u));
  ASSERT_STR_EQ(acStatus, "running");
  ASSERT_EQ(DM_OK, query_str_sync("SELECT status FROM chat_msg WHERE id=?1;", 1003, acStatus, 64u));
  ASSERT_STR_EQ(acStatus, "streaming");

  (void)printf("  [PASS] TC-41502-01 boot recovery reaps migrated cross-device starting turn\n");
  return 0;
}

static int tc_41502_02_live_send_reaps_cross_device_turn(void)
{
  char acSql[1024];
  char acStatus[64];
  char acErr[128];
  int64 i64Now = bf_now_utc_ms();
  bf_chat_msg_send_in_st stIn;
  send_wait_st stW;

  ASSERT_EQ(0, seed_migrated_fixture());
  memset(&g_stSpy, 0, sizeof(g_stSpy));
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,bind_epoch,"
      "trigger_by,status,started_ms) VALUES"
      "(11153,'t_11153_live',1,10,1,'dev_old_win',1,'human','starting',%lld);",
      (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,"
      "body_text,thinking_text,blocks_json,turn_id,queue_state,status,created_ms,updated_ms) VALUES"
      "(2001,'m_2001',10,1,'bot',1,'text','','','[]',11153,'SENT','streaming',%lld,%lld);",
      (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ConvID = 10;
  stIn.i64TargetBotID = 1;
  stIn.pcSenderType = "human";
  stIn.pcBodyText = "ping after migration";
  stIn.pcAttachmentsJson = "[]";
  stIn.eDeliveryMode = BF_DELIVERY_AUTO;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(DM_OK, bf_chat_msg_send(&stIn, send_done_cb, &stW));
  pump_until(&stW.iPending, 2000u);

  ASSERT_EQ(DM_OK, stW.iRc);
  ASSERT_EQ(BF_QSTATE_DISPATCHED, stW.stOut.eQueueState);
  ASSERT_TRUE((stW.stOut.i64TurnID > 0) && (stW.stOut.i64TurnID != 11153));
  ASSERT_EQ(1u, g_stSpy.u32DispCnt);
  ASSERT_EQ(stW.stOut.i64TurnID, g_stSpy.i64LastDispTurnID);

  acStatus[0] = '\0';
  acErr[0] = '\0';
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 11153, acStatus, 64u));
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT error_msg FROM chat_turn WHERE id=?1;", 11153, acErr, 128u));
  ASSERT_STR_EQ(acStatus, "interrupted");
  ASSERT_STR_EQ(acErr, "stale cross-device turn recovered");
  ASSERT_EQ(0, query_int_sync("SELECT COUNT(*) FROM chat_msg WHERE id=?1;", 2001));

  (void)printf("  [PASS] TC-41502-02 live send reaps stale cross-device turn & dispatches\n");
  return 0;
}

static int tc_41502_03_live_and_remote_turn_protection(void)
{
  char acSql[1024];
  char acStatus[64];
  int64 i64Now = bf_now_utc_ms();
  reap_wait_st stW;

  ASSERT_EQ(0, seed_migrated_fixture());
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,bind_epoch,"
      "trigger_by,status,started_ms) VALUES"
      "(21001,'t_local_live',1,10,1,'dev_mac_new',2,'human','streaming',%lld),"
      "(21002,'t_remote_live',1,20,2,'dev_remote_live',1,'human','running',%lld);",
      (long long)(i64Now - 10000LL), (long long)(i64Now - 10000LL));
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));

  /* Part A: genuine local live turn present in snap MUST NOT be reaped */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stW.i64BotID = 1;
  stW.i64NowMs = i64Now;
  (void)snprintf(stW.stSnap.acLocalDeviceID, sizeof(stW.stSnap.acLocalDeviceID), "dev_mac_new");
  stW.stSnap.bHasLiveTurnSnap = DM_TRUE;
  stW.stSnap.ai64LiveTurnIDs[0] = 21001;
  stW.stSnap.u32LiveTurnCount = 1u;
  ASSERT_EQ(DM_OK, dm_db_submit(reap_db_job, reap_done_cb, &stW));
  pump_until(&stW.iPending, 2000u);
  ASSERT_EQ(DM_OK, stW.iRc);
  ASSERT_EQ(21001, stW.i64ActiveOut);
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 21001, acStatus, 64u));
  ASSERT_STR_EQ(acStatus, "streaming");

  /* Part B: genuine remote turn matching bot.exec_device_id MUST NOT be reaped */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stW.i64BotID = 2;
  stW.i64NowMs = i64Now;
  (void)snprintf(stW.stSnap.acLocalDeviceID, sizeof(stW.stSnap.acLocalDeviceID), "dev_mac_new");
  stW.stSnap.bHasLiveTurnSnap = DM_TRUE;
  stW.stSnap.u32LiveTurnCount = 0u;
  ASSERT_EQ(DM_OK, dm_db_submit(reap_db_job, reap_done_cb, &stW));
  pump_until(&stW.iPending, 2000u);
  ASSERT_EQ(DM_OK, stW.iRc);
  ASSERT_EQ(21002, stW.i64ActiveOut);
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 21002, acStatus, 64u));
  ASSERT_STR_EQ(acStatus, "running");

  (void)printf("  [PASS] TC-41502-03 live local and genuine remote turns protected\n");
  return 0;
}

static int tc_41502_04_interrupt_and_steer_not_found_recovery(void)
{
  char acSql[1024];
  char acStatus[64];
  int64 i64Now = bf_now_utc_ms();
  bf_chat_msg_send_in_st stIn;
  send_wait_st stW;

  /* Part A: INTERRUPT hits DM_NOT_FOUND -> cancel zombie turn + drain queued message */
  ASSERT_EQ(0, seed_migrated_fixture());
  memset(&g_stSpy, 0, sizeof(g_stSpy));
  g_stSpy.iInterruptRc = DM_NOT_FOUND;
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,bind_epoch,"
      "trigger_by,status,started_ms) VALUES"
      "(31001,'t_31001',1,10,1,'dev_mac_new',2,'human','starting',%lld);",
      (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,"
      "body_text,thinking_text,blocks_json,turn_id,queue_state,status,created_ms,updated_ms) VALUES"
      "(3001,'m_3001',10,1,'bot',1,'text','','','[]',31001,'SENT','streaming',%lld,%lld);",
      (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ConvID = 10;
  stIn.i64TargetBotID = 1;
  stIn.pcSenderType = "human";
  stIn.pcBodyText = "interrupt dead turn";
  stIn.pcAttachmentsJson = "[]";
  stIn.eDeliveryMode = BF_DELIVERY_INTERRUPT;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(DM_OK, bf_chat_msg_send(&stIn, send_done_cb, &stW));
  pump_until(&stW.iPending, 2000u);
  pump_disp(1u, 2000u);

  ASSERT_EQ(DM_OK, stW.iRc);
  ASSERT_EQ(1u, g_stSpy.u32InterruptCnt);
  ASSERT_EQ(1u, g_stSpy.u32DispCnt);
  ASSERT_TRUE(g_stSpy.i64LastDispTurnID != 31001);
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 31001, acStatus, 64u));
  ASSERT_STR_EQ(acStatus, "aborted");
  ASSERT_EQ(0, query_int_sync("SELECT COUNT(*) FROM chat_msg WHERE id=?1;", 3001));

  /* Part B: STEER hits DM_NOT_FOUND -> reap zombie turn + requeue + dispatch */
  ASSERT_EQ(0, seed_migrated_fixture());
  memset(&g_stSpy, 0, sizeof(g_stSpy));
  g_stSpy.bCanSteer = DM_TRUE;
  g_stSpy.iSteerRc = DM_NOT_FOUND;
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,bind_epoch,"
      "trigger_by,status,started_ms) VALUES"
      "(31002,'t_31002',1,10,1,'dev_mac_new',2,'human','streaming',%lld);",
      (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ConvID = 10;
  stIn.i64TargetBotID = 1;
  stIn.pcSenderType = "human";
  stIn.pcBodyText = "steer dead turn";
  stIn.pcAttachmentsJson = "[]";
  stIn.eDeliveryMode = BF_DELIVERY_STEER;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(DM_OK, bf_chat_msg_send(&stIn, send_done_cb, &stW));
  pump_until(&stW.iPending, 2000u);
  pump_disp(1u, 2000u);

  ASSERT_EQ(DM_OK, stW.iRc);
  ASSERT_EQ(1u, g_stSpy.u32SteerCnt);
  ASSERT_EQ(1u, g_stSpy.u32DispCnt);
  ASSERT_TRUE(g_stSpy.i64LastDispTurnID != 31002);
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 31002, acStatus, 64u));
  ASSERT_STR_EQ(acStatus, "interrupted");

  (void)printf("  [PASS] TC-41502-04 interrupt & steer DM_NOT_FOUND recover zombie turn\n");
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  int iRc = 0;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);

  ASSERT_EQ(DM_OK, bf_test_db_fixture_make_dir("bf41502_reaper", acDir, sizeof(acDir)));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf41502.db", acDir);

  ASSERT_EQ(DM_OK, dm_db_open(acDb));
  ASSERT_EQ(DM_OK, bf_svc_sched_init(DM_TRUE, 1u));
  ASSERT_EQ(DM_OK, bf_svc_push_init(NULL));
  ASSERT_EQ(DM_OK, bf_svc_sync_init(NULL));
  ASSERT_EQ(DM_OK, bf_svc_sec_init(NULL));

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_mac_new";
  stWsHooks.pcLocalOs = "darwin";
  ASSERT_EQ(DM_OK, bf_biz_workspace_init(&stWsHooks));

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_mac_new";
  stChatHooks.pfIsDeviceOnline = spy_dev_online;
  stChatHooks.pfListLiveTurns = spy_list_live_turns;
  stChatHooks.pfCanSteer = spy_can_steer;
  stChatHooks.pfOnDispatch = spy_on_dispatch;
  stChatHooks.pfOnSteer = spy_on_steer;
  stChatHooks.pfOnInterruptAndSend = spy_on_interrupt;
  ASSERT_EQ(DM_OK, bf_biz_chat_init(&stChatHooks));
  dm_set_init_phase(DM_FALSE);

  iRc |= tc_41502_01_boot_recovery_migrated_bot(&stChatHooks);
  iRc |= tc_41502_02_live_send_reaps_cross_device_turn();
  iRc |= tc_41502_03_live_and_remote_turn_protection();
  iRc |= tc_41502_04_interrupt_and_steer_not_found_recovery();

  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  pump_until(NULL, 20u);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  if (0 == iRc)
  {
    ASSERT_EQ(dm_mem_leaked_bytes(), 0);
    (void)printf("ALL test_bf41502_cross_device_zombie_reaper PASSED (0B leaked)\n");
  }
  return iRc;
}
