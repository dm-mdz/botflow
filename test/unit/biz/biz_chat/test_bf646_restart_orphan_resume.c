/**
 ******************************************************************************
 * @file    test_bf646_restart_orphan_resume.c
 * @brief   BF-646 L1 单元测试：
 *          - TC-646-01: 16 个活跃轮次经优雅停机冲刷(bf_chat_turn_shutdown_flush)后重启，
 *                       全部 16 个 Bot 均被自动续跑（BR_MAX_CONCUR=12，0 静默丢弃）。
 *          - TC-646-02: 预埋 48 个意外/停机中断轮次，重启采集不截断（BR_MAX_CANDS=128）。
 *          - TC-646-03: 连续两次重启触发 boot_resume_breaker -> DOING 任务自动转 BLOCKED
 *                       并唤醒项目总监；残留 IDLE 孤儿 DOING 任务合并为 1 条
 *                       [BOOT_ORPHAN_TASKS ...] 唤醒且不重复唤醒已续跑 Bot。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/mem.h>

#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf646_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf646_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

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
    if (0 != strcmp((a), (b)))                                                                     \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__, (a), (b));               \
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

static void wait_zero(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void pump_ms(uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf646_sleep_ms(3u);
  }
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
  {
    return iRc;
  }
  if (pstW->i64Arg > 0)
  {
    (void)dm_db_bind_int64(pstS, 1, pstW->i64Arg);
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstW->i64Out = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static int query_str_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_wait_st *pstW = (sql_wait_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstW->pcSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (pstW->i64Arg > 0)
  {
    (void)dm_db_bind_int64(pstS, 1, pstW->i64Arg);
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcT = dm_db_col_text(pstS, 0);
    if (NULL != pcT)
    {
      (void)snprintf(pstW->acOut, sizeof(pstW->acOut), "%s", pcT);
    }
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
  {
    return DM_FAILD;
  }
  wait_zero(&stW.iPending);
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
  {
    return -1;
  }
  wait_zero(&stW.iPending);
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
  {
    return DM_FAILD;
  }
  wait_zero(&stW.iPending);
  if (DM_OK == stW.iRc)
  {
    (void)snprintf(pcOut, uCap, "%s", stW.acOut);
  }
  return stW.iRc;
}

/* ========================================================================== */
/* Dispatch recorder + instant turn completion helper                         */
/* ========================================================================== */

typedef struct disp_rec
{
  uint32 u32Total;
  uint32 u32PeakInFlight;
  bool_t bAutoFinish;
  int64 ai64Bots[128];
  int64 ai64Turns[128];
  uint32 u32DirWakeCnt;
  char acLastDirPrompt[1024];
} disp_rec_st;

static disp_rec_st g_stRec;

static void on_finish_noop(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUID,
                           dm_io void *pvUser)
{
  (void)iRc;
  (void)i64ID;
  (void)pcUID;
  (void)pvUser;
}

static void on_chat_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  uint32 u32Act = 0u;
  uint32 u32I = 0u;
  (void)pvUser;

  if (NULL == pstDisp)
  {
    return;
  }
  if (g_stRec.u32Total < 128u)
  {
    g_stRec.ai64Bots[g_stRec.u32Total] = pstDisp->i64BotID;
    g_stRec.ai64Turns[g_stRec.u32Total] = pstDisp->i64TurnID;
  }
  g_stRec.u32Total++;
  if ((1 == pstDisp->i64BotID) && (NULL != pstDisp->pcMergedPrompt))
  {
    g_stRec.u32DirWakeCnt++;
    (void)snprintf(g_stRec.acLastDirPrompt, sizeof(g_stRec.acLastDirPrompt), "%s",
                   pstDisp->pcMergedPrompt);
  }
  for (u32I = 0u; u32I < g_stRec.u32Total && u32I < 128u; u32I++)
  {
    if (DM_TRUE == bf_chat__cache_bot_has_active_turn(g_stRec.ai64Bots[u32I], NULL))
    {
      u32Act++;
    }
  }
  if (u32Act > g_stRec.u32PeakInFlight)
  {
    g_stRec.u32PeakInFlight = u32Act;
  }
  if ((DM_TRUE == g_stRec.bAutoFinish) && (pstDisp->i64TurnID > 0))
  {
    (void)bf_chat_turn_finish(pstDisp->i64TurnID, pstDisp->i64ConvID, pstDisp->i64BotID,
                              "resumed ok", "{}", "done", on_finish_noop, NULL);
  }
}

static bool_t on_is_dev_online(dm_in const char *pcDev, dm_io void *pvUser)
{
  (void)pcDev;
  (void)pvUser;
  return DM_TRUE;
}

static void reset_db_rows(void)
{
  (void)exec_sql_sync("DELETE FROM task_item; DELETE FROM task_batch; DELETE FROM chat_turn; "
                      "DELETE FROM chat_msg; DELETE FROM chat_conv_member; DELETE FROM chat_conv; "
                      "DELETE FROM chat_bot; DELETE FROM chat_proj;");
}

static int seed_project_and_bots(uint32 u32BotCount)
{
  char acSql[512];
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;

  ASSERT_EQ(DM_OK, exec_sql_sync(
                       "INSERT INTO chat_proj(id,proj_uid,name,manager_bot_id,archived,"
                       "created_ms,updated_ms) VALUES(1,'p_bf646','BF646 Proj',1,0,1000,1000);"));
  for (u32I = 1u; u32I <= u32BotCount; u32I++)
  {
    (void)snprintf(acSql, sizeof(acSql),
                   "INSERT INTO chat_bot(id,bot_uid,proj_id,name,role_name,exec_device_id,"
                   "org_role,created_ms,updated_ms) "
                   "VALUES(%u,'b646_%u',1,'Bot%u','%s','local','%s',%lld,%lld);",
                   (unsigned)u32I, (unsigned)u32I, (unsigned)u32I,
                   (1u == u32I) ? "manager" : "worker", (1u == u32I) ? "director" : "worker",
                   (long long)i64Now, (long long)i64Now);
    ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
    (void)snprintf(acSql, sizeof(acSql),
                   "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,dissolved,created_ms,"
                   "updated_ms) VALUES(%u,'c646_%u',1,'dm_human','DM%u',0,%lld,%lld);",
                   (unsigned)u32I, (unsigned)u32I, (unsigned)u32I, (long long)i64Now,
                   (long long)i64Now);
    ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
    (void)snprintf(acSql, sizeof(acSql),
                   "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES(%u,%u,%lld);",
                   (unsigned)u32I, (unsigned)u32I, (long long)i64Now);
    ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
    (void)snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,"
        "body_text,queue_state,status,created_ms,updated_ms) "
        "VALUES(%u,'m646_%u',%u,1,'human',0,'text','work %u','SENT','done',%lld,%lld);",
        (unsigned)u32I, (unsigned)u32I, (unsigned)u32I, (unsigned)u32I, (long long)i64Now,
        (long long)i64Now);
    ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
  }
  return 0;
}

static int tc_646_01_clean_shutdown_16_bots(const bf_biz_chat_hooks_st *pstChatHooks)
{
  char acSql[512];
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;
  int64 i64Deadline = 0;

  reset_db_rows();
  ASSERT_EQ(0, seed_project_and_bots(16u));

  /* Seed 16 active turns and flush each via real bf_chat_turn_shutdown_flush */
  for (u32I = 1u; u32I <= 16u; u32I++)
  {
    bf_chat_turn_draft_in_st stDraft;
    (void)snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,bind_epoch,"
        "trigger_by,chain_depth,chain_count,fed_msg_ids_json,status,started_ms) "
        "VALUES(%u,'t646_%u',1,%u,%u,'local',1,'human',0,0,'[%u]','streaming',%lld);",
        (unsigned)u32I, (unsigned)u32I, (unsigned)u32I, (unsigned)u32I, (unsigned)u32I,
        (long long)i64Now);
    ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
    memset(&stDraft, 0, sizeof(stDraft));
    stDraft.i64TurnID = (int64)u32I;
    stDraft.i64ConvID = (int64)u32I;
    stDraft.i64BotID = (int64)u32I;
    stDraft.pcReplyText = "partial output before shutdown";
    stDraft.pcBlocksJson = "[]";
    ASSERT_EQ(DM_OK, bf_chat_turn_shutdown_flush(0, &stDraft));
  }
  ASSERT_EQ(16, query_int_sync("SELECT COUNT(*) FROM chat_turn WHERE status='interrupted' "
                               "AND error_msg='core shutdown before turn finished';",
                               0));

  /* Simulate core restart */
  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(DM_OK, bf_biz_chat_init(pstChatHooks));
  dm_set_init_phase(DM_FALSE);

  memset(&g_stRec, 0, sizeof(g_stRec));
  g_stRec.bAutoFinish = DM_TRUE;
  bf_chat_boot_resume_schedule();
  i64Deadline = bf_now_utc_ms() + 8500LL;
  while ((bf_now_utc_ms() < i64Deadline) && (g_stRec.u32Total < 16u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  pump_ms(80u);
  bf_chat_boot_resume_cancel();
  ASSERT_EQ(g_stRec.u32Total, 16u);
  ASSERT_EQ(16,
            query_int_sync("SELECT COUNT(*) FROM chat_turn WHERE trigger_by='boot_resume';", 0));
  printf("  [PASS] TC-646-01 clean shutdown 16/16 auto-resumed (BR_MAX_CONCUR=12)\n");
  return 0;
}

static int tc_646_02_collect_48_candidates(const bf_biz_chat_hooks_st *pstChatHooks)
{
  char acSql[512];
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;
  int64 i64Deadline = 0;

  reset_db_rows();
  ASSERT_EQ(0, seed_project_and_bots(48u));
  for (u32I = 1u; u32I <= 48u; u32I++)
  {
    (void)snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,bind_epoch,"
        "trigger_by,chain_depth,chain_count,fed_msg_ids_json,status,started_ms,finished_ms,"
        "error_msg) VALUES(%u,'t48_%u',1,%u,%u,'local',1,'human',0,0,'[%u]','interrupted',%lld,"
        "%lld,'core shutdown before turn finished');",
        (unsigned)u32I, (unsigned)u32I, (unsigned)u32I, (unsigned)u32I, (unsigned)u32I,
        (long long)i64Now, (long long)i64Now);
    ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
  }

  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(DM_OK, bf_biz_chat_init(pstChatHooks));
  dm_set_init_phase(DM_FALSE);

  memset(&g_stRec, 0, sizeof(g_stRec));
  g_stRec.bAutoFinish = DM_TRUE;
  bf_chat_boot_resume_schedule();
  /* 48 bots @ 4/sec after 2s init = ~14s worst-case; verify >32 (all 48) resumed without cap drop
   */
  i64Deadline = bf_now_utc_ms() + 18000LL;
  while ((bf_now_utc_ms() < i64Deadline) && (g_stRec.u32Total < 48u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  pump_ms(80u);
  bf_chat_boot_resume_cancel();
  ASSERT_EQ(g_stRec.u32Total, 48u);
  printf("  [PASS] TC-646-02 48/48 interrupted turns collected & resumed (>32 old cap)\n");
  return 0;
}

static int tc_646_03_breaker_and_orphan_sweep(const bf_biz_chat_hooks_st *pstChatHooks,
                                              const bf_biz_workspace_hooks_st *pstWsHooks)
{
  char acSql[512];
  char acStatus[64];
  char acReason[256];
  int64 i64Now = bf_now_utc_ms();
  int64 ai64Resumed[1];
  int64 i64Deadline = 0;

  reset_db_rows();
  ASSERT_EQ(0, seed_project_and_bots(5u));
  bf_biz_workspace_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(DM_OK, bf_biz_workspace_init(pstWsHooks));
  dm_set_init_phase(DM_FALSE);

  /* Bot 2: interrupted boot_resume turn + DOING task #101 -> trips BOOT_RESUME_BREAKER */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,bind_epoch,"
      "trigger_by,chain_depth,chain_count,fed_msg_ids_json,status,started_ms,finished_ms,"
      "error_msg) VALUES(10,'t_brk',1,2,2,'local',1,'boot_resume',0,0,'[2]','interrupted',%lld,"
      "%lld,'core shutdown before turn finished');",
      (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO task_item(id,task_uid,proj_id,creator_bot_id,assignee_bot_id,title,status,"
      "created_ms,updated_ms) VALUES(101,'tk_brk',1,1,2,'Breaker Task','DOING',%lld,%lld);",
      (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));

  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(DM_OK, bf_biz_chat_init(pstChatHooks));
  dm_set_init_phase(DM_FALSE);

  memset(&g_stRec, 0, sizeof(g_stRec));
  g_stRec.bAutoFinish = DM_TRUE;
  bf_chat_boot_resume_schedule();
  i64Deadline = bf_now_utc_ms() + 4500LL;
  while ((bf_now_utc_ms() < i64Deadline) && (g_stRec.u32DirWakeCnt < 1u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  pump_ms(120u);
  bf_chat_boot_resume_cancel();

  acStatus[0] = '\0';
  acReason[0] = '\0';
  ASSERT_EQ(DM_OK, query_str_sync("SELECT status FROM task_item WHERE id=?1;", 101, acStatus,
                                  sizeof(acStatus)));
  ASSERT_EQ(DM_OK, query_str_sync("SELECT reject_reason FROM task_item WHERE id=?1;", 101, acReason,
                                  sizeof(acReason)));
  ASSERT_STR_EQ(acStatus, "BLOCKED");
  ASSERT_TRUE(NULL != strstr(acReason, "BOOT_RESUME_BREAKER"));
  ASSERT_TRUE(g_stRec.u32DirWakeCnt >= 1u);
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastDirPrompt, "[TURN_FAULT "));

  /* Part B: 2 orphan DOING tasks (bots 3 & 4) + 1 already-resumed bot 5 -> exactly 1 wake! */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO task_item(id,task_uid,proj_id,creator_bot_id,assignee_bot_id,title,status,"
      "created_ms,updated_ms) VALUES"
      "(201,'tk_o1',1,1,3,'Orphan 1','DOING',%lld,%lld),"
      "(202,'tk_o2',1,1,4,'Orphan 2','DOING',%lld,%lld),"
      "(203,'tk_r5',1,1,5,'Already Resumed','DOING',%lld,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now);
  ASSERT_EQ(DM_OK, exec_sql_sync(acSql));

  memset(&g_stRec, 0, sizeof(g_stRec));
  g_stRec.bAutoFinish = DM_TRUE;
  ai64Resumed[0] = 5;
  ASSERT_EQ(DM_OK, bf_task_recover_boot_orphans(ai64Resumed, 1u));
  i64Deadline = bf_now_utc_ms() + 3000LL;
  while ((bf_now_utc_ms() < i64Deadline) && (g_stRec.u32DirWakeCnt < 1u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  pump_ms(120u);

  ASSERT_EQ(g_stRec.u32DirWakeCnt, 1u);
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastDirPrompt, "[BOOT_ORPHAN_TASKS proj=1 count=2 "));
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastDirPrompt, "#201(bot=3)"));
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastDirPrompt, "#202(bot=4)"));
  ASSERT_TRUE(NULL == strstr(g_stRec.acLastDirPrompt, "#203"));
  printf("  [PASS] TC-646-03 breaker->BLOCKED + 1 consolidated [BOOT_ORPHAN_TASKS] wake\n");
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

  ASSERT_EQ(DM_OK, bf_test_db_fixture_make_dir("bf646_resume", acDir, sizeof(acDir)));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf646.db", acDir);

  ASSERT_EQ(DM_OK, dm_db_open(acDb));
  ASSERT_EQ(DM_OK, bf_svc_sched_init(DM_TRUE, 1u));
  ASSERT_EQ(DM_OK, bf_svc_push_init(NULL));
  ASSERT_EQ(DM_OK, bf_svc_sync_init(NULL));
  ASSERT_EQ(DM_OK, bf_svc_sec_init(NULL));

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "local";
  stWsHooks.pcLocalOs = "darwin";
  ASSERT_EQ(DM_OK, bf_biz_workspace_init(&stWsHooks));

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pfOnDispatch = on_chat_dispatch;
  stChatHooks.pfIsDeviceOnline = on_is_dev_online;
  stChatHooks.pcLocalDeviceID = "local";
  ASSERT_EQ(DM_OK, bf_biz_chat_init(&stChatHooks));

  ASSERT_EQ(DM_OK, bf_biz_task_init_with_defaults(NULL, NULL));
  dm_set_init_phase(DM_FALSE);

  iRc |= tc_646_01_clean_shutdown_16_bots(&stChatHooks);
  iRc |= tc_646_02_collect_48_candidates(&stChatHooks);
  iRc |= tc_646_03_breaker_and_orphan_sweep(&stChatHooks, &stWsHooks);

  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  pump_ms(20u);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  if (0 == iRc)
  {
    ASSERT_EQ(dm_mem_leaked_bytes(), 0);
    printf("ALL test_bf646_restart_orphan_resume PASSED (0B leaked)\n");
  }
  return iRc;
}
