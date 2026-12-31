/**
 ******************************************************************************
 * @file    test_bf695_guard.c
 * @brief   BF-695 C11 unit tests:
 *          - TC-BF695-01 (P1-1): bf_svc_push_set_state_cb survives
 *            bf_svc_push_register_hooks() rebind; ERROR escalates TODO+DOING
 *            to supervisor with wake=true and 10m dedup;
 *          - TC-BF695-02 (P1-2): Cold persisted Follower cancels PRIMARY_ONLY
 *            jobs before 1st tick; >=3x demote->promote re-arms task.stall.guard
 *            strictly once (0 timer stacking);
 *          - TC-BF695-03: C11 zero-token Stall Guard fires once on IDLE>=thresh
 *            + unblocked TODO + 0 active children, silent on active child or
 *            0 TODO, and deduplicates repeat sweeps.
 ******************************************************************************
 */

#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/task/bf_biz_task_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define t695_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define t695_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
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

typedef struct t695_disp_cap
{
  uint32 u32Total;
  uint32 u32ErrEsc;
  uint32 u32StallGuard;
  int64 ai64BotIDs[16];
  char aacPrompts[16][512];
} t695_disp_cap_st;

static t695_disp_cap_st g_stDisp;
static uint32 g_u32PushSendCnt = 0u;

static void t695__pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t695_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int t695__push_send_spy(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                               dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)u16TopicID;
  (void)pvJson;
  (void)u32Len;
  (void)pvUser;
  g_u32PushSendCnt++;
  return DM_OK;
}

static void t695__on_dispatch(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL == pstOut)
  {
    return;
  }
  if (g_stDisp.u32Total < 16u)
  {
    g_stDisp.ai64BotIDs[g_stDisp.u32Total] = pstOut->i64BotID;
    bf_str_copy(g_stDisp.aacPrompts[g_stDisp.u32Total], sizeof(g_stDisp.aacPrompts[0]),
                (NULL != pstOut->pcMergedPrompt) ? pstOut->pcMergedPrompt : "");
  }
  g_stDisp.u32Total++;
  if ((NULL != pstOut->pcMergedPrompt) &&
      (NULL != strstr(pstOut->pcMergedPrompt, "[SUBAGENT_ERROR")))
  {
    g_stDisp.u32ErrEsc++;
  }
  if ((NULL != pstOut->pcMergedPrompt) && (NULL != strstr(pstOut->pcMergedPrompt, "[STALL_GUARD")))
  {
    g_stDisp.u32StallGuard++;
  }
  bf_chat__cache_set_active_turn(pstOut->i64BotID, 0, 0);
  bf_chat_mailbox_mark_idle(pstOut->i64BotID, pstOut->i64TurnID);
}

typedef struct t695_sql_job
{
  const char *pcSql;
  int iPending;
  int iRc;
} t695_sql_job_st;

static int t695__sql_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t695_sql_job_st *pstJ = (t695_sql_job_st *)pvUser;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static void t695__sql_done(dm_in int iRc, dm_io void *pvUser)
{
  t695_sql_job_st *pstJ = (t695_sql_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int t695__exec_sql(dm_in const char *pcSql)
{
  t695_sql_job_st stJ = {.pcSql = pcSql, .iPending = 1, .iRc = DM_FAILD};
  int iRc = dm_db_submit(t695__sql_job, t695__sql_done, &stJ);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (0 != stJ.iPending)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t695_sleep_ms(2u);
  }
  return stJ.iRc;
}

static int t695__init_env(dm_in const char *pcDbPath, dm_in bool_t bWithCluster,
                          dm_in const char *pcLocalDev)
{
  bf_svc_push_hooks_st stPushH;
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_chat_hooks_st stChatH;

  dm_set_init_phase(DM_TRUE);
  if (DM_OK != dm_db_open(pcDbPath))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_FAILD;
  }
  if (DM_OK != bf_svc_sched_init(DM_TRUE, 1u))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_FAILD;
  }
  memset(&stPushH, 0, sizeof(stPushH));
  if (DM_OK != bf_svc_push_init(&stPushH))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_FAILD;
  }
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = pcLocalDev;
  (void)bf_svc_sync_init(&stSyncOpt);
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  if (DM_OK != bf_biz_workspace_init(NULL))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_FAILD;
  }
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = pcLocalDev;
  stChatH.pfOnDispatch = t695__on_dispatch;
  if (DM_OK != bf_biz_chat_init(&stChatH))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_FAILD;
  }
  if (DM_OK != bf_biz_task_init_with_defaults(NULL, NULL))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_FAILD;
  }
  if (DM_TRUE == bWithCluster)
  {
    bf_biz_cluster_opt_st stClOpt;
    memset(&stClOpt, 0, sizeof(stClOpt));
    stClOpt.pcLocalDeviceID = pcLocalDev;
    stClOpt.pcLocalName = "NodeA";
    stClOpt.pcLocalOs = "macos";
    stClOpt.pcLocalFormFactor = "desktop";
    stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
    stClOpt.eInitialRole = BF_CROLE_PRIMARY;
    if (DM_OK != bf_biz_cluster_init(&stClOpt))
    {
      dm_set_init_phase(DM_FALSE);
      return DM_FAILD;
    }
  }
  dm_set_init_phase(DM_FALSE);
  return DM_OK;
}

static void t695__fini_env(dm_in bool_t bWithCluster)
{
  if (DM_TRUE == bWithCluster)
  {
    bf_biz_cluster_fini();
  }
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  t695__pump_ms(10u);
}

static int tc_bf695_01_rebind_and_error_escalation(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  bf_svc_push_hooks_st stRebind;
  bf_push_presence_set_st stPres;

  CHECK_EQ(bf_test_db_fixture_make_dir("bf695_01", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/test_bf695_01.sqlite", acDir);
  memset(&g_stDisp, 0, sizeof(g_stDisp));
  g_u32PushSendCnt = 0u;
  CHECK_EQ(t695__init_env(acDb, DM_FALSE, "dev_local"), DM_OK);

  /* P1-1: Simulate bf_rpc_server.c:873-876 transport rebind */
  memset(&stRebind, 0, sizeof(stRebind));
  stRebind.pfSend = t695__push_send_spy;
  bf_svc_push_register_hooks(&stRebind);
  CHECK_EQ(bf_svc_push_sub_add_local_only(101u, 0xFFFFFFFFu), DM_OK);

  /* Seed proj(1), supervisor bot(10), worker bot(20), and TODO(#101) + DOING(#102) tasks */
  CHECK_EQ(t695__exec_sql(
               "INSERT INTO chat_proj(id, proj_uid, name, manager_bot_id, created_ms, updated_ms) "
               "VALUES(1, 'prj_695', 'P695', 10, 1000, 1000);"
               "INSERT INTO chat_bot(id, bot_uid, proj_id, name, exec_device_id, "
               "org_role, retired_ms, created_ms, updated_ms) VALUES "
               "(10, 'bot_sup', 1, 'Sup', 'dev_local', 'director', 0, 1000, 1000),"
               "(20, 'bot_wrk', 1, 'Wrk', 'dev_local', 'worker', 0, 1000, 1000);"
               "INSERT INTO task_item(id, task_uid, proj_id, assignee_bot_id, creator_bot_id, "
               "title, status, created_ms, updated_ms) VALUES "
               "(101, 'tsk_101', 1, 20, 10, 'Unblocked TODO', 'TODO', 1000, 1000),"
               "(102, 'tsk_102', 1, 20, 10, 'Active DOING', 'DOING', 1000, 1000);"),
           DM_OK);

  /* Transition worker(20) IDLE -> ERROR */
  memset(&stPres, 0, sizeof(stPres));
  stPres.i64BotID = 20;
  stPres.eState = BF_BOT_ST_ERROR;
  stPres.pcErrorSummary = "fatal_cli_crash";
  CHECK_EQ(push_presence_set(&stPres), DM_OK);
  t695__pump_ms(120u);

  CHECK(g_u32PushSendCnt > 0u);
  CHECK_EQ(g_stDisp.u32ErrEsc, 1u);
  CHECK_EQ(g_stDisp.ai64BotIDs[0], 10);
  CHECK(NULL != strstr(g_stDisp.aacPrompts[0], "#101"));
  CHECK(NULL != strstr(g_stDisp.aacPrompts[0], "#102"));

  /* Immediate IDLE -> ERROR replay must be suppressed by 10m dedup fuse */
  stPres.eState = BF_BOT_ST_IDLE;
  CHECK_EQ(push_presence_set(&stPres), DM_OK);
  stPres.eState = BF_BOT_ST_ERROR;
  stPres.pcErrorSummary = "fatal_cli_crash_again";
  CHECK_EQ(push_presence_set(&stPres), DM_OK);
  t695__pump_ms(80u);
  CHECK_EQ(g_stDisp.u32ErrEsc, 1u);

  t695__fini_env(DM_FALSE);
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

static int tc_bf695_02_cold_follower_and_rearm_cycles(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  bf_cluster_status_st stCl;
  uint32 u32Cycle = 0u;

  CHECK_EQ(bf_test_db_fixture_make_dir("bf695_02", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/test_bf695_02.sqlite", acDir);
  /* Boot once to create cluster tables and persist follower epoch=4, primary=dev_remote */
  CHECK_EQ(t695__init_env(acDb, DM_TRUE, "dev_node_a"), DM_OK);
  CHECK_EQ(t695__exec_sql(
               "UPDATE dev_cluster_state SET cluster_epoch=4, primary_device_id='dev_node_b';"),
           DM_OK);
  t695__fini_env(DM_TRUE);

  /* Cold-boot persisted Follower: bf_biz_cluster_init must align role & cancel PRIMARY_ONLY */
  CHECK_EQ(t695__init_env(acDb, DM_TRUE, "dev_node_a"), DM_OK);
  memset(&stCl, 0, sizeof(stCl));
  CHECK_EQ(bf_cluster_status_get(&stCl), DM_OK);
  CHECK_EQ(stCl.eRole, BF_CROLE_FOLLOWER_SYNCED);
  CHECK_EQ(sched_cancel_primary_all(), 0u);

  /* 3x demote -> promote cycles must re-arm task.stall.guard strictly ONCE each time */
  for (u32Cycle = 0u; u32Cycle < 3u; u32Cycle++)
  {
    uint64 u64Ep = 5u + (uint64)u32Cycle;
    sched_set_primary(DM_FALSE, u64Ep);
    CHECK_EQ(sched_cancel_primary_all(), 0u);
    CHECK_EQ(bf_cluster_primary_promote_at("dev_node_a", u64Ep, NULL), DM_OK);
    sched_set_primary(DM_TRUE, u64Ep);
    CHECK_EQ(bf_task_sched_reload_primary(), DM_OK);
    CHECK_EQ(bf_task_stall_ensure_armed(), DM_OK);
    CHECK_EQ(sched_cancel_primary_all(), 1u);
  }

  t695__fini_env(DM_TRUE);
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

static int tc_bf695_03_stall_guard_conditions_and_dedup(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  char acSql[2048];
  int64 i64OldWall = bf_now_utc_ms() - 5000LL;

  CHECK_EQ(bf_test_db_fixture_make_dir("bf695_03", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/test_bf695_03.sqlite", acDir);
  memset(&g_stDisp, 0, sizeof(g_stDisp));
  CHECK_EQ(t695__init_env(acDb, DM_FALSE, "dev_local"), DM_OK);
  bf_task_stall_configure(40u, 60000u);

  /* 0 TODO tasks -> silent */
  t695__pump_ms(60u);
  CHECK_EQ(bf_task_stall_sweep_now(), DM_OK);
  t695__pump_ms(80u);
  CHECK_EQ(g_stDisp.u32StallGuard, 0u);

  /* Seed: supervisor(10), foreman(11) with TODO(#201) + active child(#202 for worker 12),
   * and stalled worker(13) with unblocked TODO(#203) & 0 active children */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id, proj_uid, name, manager_bot_id, created_ms, updated_ms) "
      "VALUES(1, 'prj_st', 'PStall', 10, %lld, %lld);"
      "INSERT INTO chat_bot(id, bot_uid, proj_id, name, exec_device_id, "
      "org_role, retired_ms, created_ms, updated_ms) VALUES "
      "(10, 'b_dir', 1, 'Dir', 'dev_local', 'director', 0, %lld, %lld),"
      "(11, 'b_fm',  1, 'FM',  'dev_local', 'foreman',  0, %lld, %lld),"
      "(12, 'b_ch',  1, 'Ch',  'dev_local', 'worker',   0, %lld, %lld),"
      "(13, 'b_st',  1, 'St',  'dev_local', 'worker',   0, %lld, %lld);"
      "INSERT INTO task_item(id, task_uid, proj_id, assignee_bot_id, creator_bot_id, "
      "title, status, created_ms, updated_ms) VALUES "
      "(201, 'tsk_201', 1, 11, 10, 'Foreman waiting child', 'TODO', %lld, %lld),"
      "(202, 'tsk_202', 1, 12, 11, 'Active child task', 'DOING', %lld, %lld),"
      "(203, 'tsk_203', 1, 13, 10, 'Stalled unblocked TODO', 'TODO', %lld, %lld);",
      (long long)i64OldWall, (long long)i64OldWall, (long long)i64OldWall, (long long)i64OldWall,
      (long long)i64OldWall, (long long)i64OldWall, (long long)i64OldWall, (long long)i64OldWall,
      (long long)i64OldWall, (long long)i64OldWall, (long long)i64OldWall, (long long)i64OldWall,
      (long long)i64OldWall, (long long)i64OldWall, (long long)i64OldWall, (long long)i64OldWall);
  CHECK_EQ(t695__exec_sql(acSql), DM_OK);

  t695__pump_ms(60u);
  CHECK_EQ(bf_task_stall_sweep_now(), DM_OK);
  t695__pump_ms(120u);

  /* Only #203 (worker 13) triggers; foreman #201 excluded because child #202 is DOING! */
  CHECK_EQ(g_stDisp.u32StallGuard, 1u);
  CHECK_EQ(g_stDisp.ai64BotIDs[0], 10);
  CHECK(NULL != strstr(g_stDisp.aacPrompts[0], "#203"));
  CHECK(NULL == strstr(g_stDisp.aacPrompts[0], "#201"));

  /* Second sweep within 60s dedup window must emit 0 duplicate alerts */
  CHECK_EQ(bf_task_stall_sweep_now(), DM_OK);
  t695__pump_ms(80u);
  CHECK_EQ(g_stDisp.u32StallGuard, 1u);

  t695__fini_env(DM_FALSE);
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

int main(void)
{
  if (0 != tc_bf695_01_rebind_and_error_escalation())
  {
    return 1;
  }
  if (0 != tc_bf695_02_cold_follower_and_rearm_cycles())
  {
    return 1;
  }
  if (0 != tc_bf695_03_stall_guard_conditions_and_dedup())
  {
    return 1;
  }
  (void)printf("[PASS] test_bf695_guard (3/3)\n");
  return 0;
}
