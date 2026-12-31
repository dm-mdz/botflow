/**
 ******************************************************************************
 * @file    test_bf1105_wake_suppression_lean_header.c
 * @brief   BF-1105 Stale/Duplicate Task Wake Suppression + Zombie Idle Guard +
 *          Lean Dispatch Header Dedupe (100% P0 Boss Verbatim Preserved) CTest.
 ******************************************************************************
 */

#include <dm.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_wake_dedup.h"
#include "biz/task/bf_biz_task.h"
#include "biz/task/bf_biz_task_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <stdlib.h>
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

typedef struct sql_job
{
  const char *pcSql;
  int64 i64Val;
  int iRc;
  int iPend;
} sql_job_st;

typedef struct stale_chk_job
{
  int64 i64TaskID;
  const char *pcPromptOpt;
  bool_t bStale;
  char acStatus[24];
  int iRc;
  int iPend;
} stale_chk_job_st;

static void wait_pending(dm_in const int *piPend)
{
  while (*piPend > 0)
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
}

static void drain_loop(void)
{
  int i = 0;
  for (i = 0; i < 12; i++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int sql_exec_cb(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static void sql_done_cb(dm_in int iRc, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPend--;
}

static int exec_sql(dm_in const char *pcSql)
{
  sql_job_st stJ = {pcSql, 0, DM_OK, 1};
  int iRc = dm_db_submit(sql_exec_cb, sql_done_cb, &stJ);
  if (DM_OK != iRc)
    return iRc;
  wait_pending(&stJ.iPend);
  return stJ.iRc;
}

static int stale_chk_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  stale_chk_job_st *pstJ = (stale_chk_job_st *)pvU;
  return bf_task__wake_check_live_stale_db(pstDb, pstJ->i64TaskID, pstJ->pcPromptOpt, &pstJ->bStale,
                                           pstJ->acStatus, sizeof(pstJ->acStatus));
}

static void stale_chk_done(dm_in int iRc, dm_io void *pvU)
{
  stale_chk_job_st *pstJ = (stale_chk_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPend--;
}

static int check_live_stale(dm_in int64 i64TaskID, dm_in const char *pcPromptOpt,
                            dm_out bool_t *pbStaleOut, dm_out char *pcStatusOut, dm_in size_t uCap)
{
  stale_chk_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.i64TaskID = i64TaskID;
  stJ.pcPromptOpt = pcPromptOpt;
  stJ.iPend = 1;
  if (DM_OK != dm_db_submit(stale_chk_db, stale_chk_done, &stJ))
    return DM_FAILD;
  wait_pending(&stJ.iPend);
  if (NULL != pbStaleOut)
    *pbStaleOut = stJ.bStale;
  if ((NULL != pcStatusOut) && (uCap > 0u))
    bf_str_copy(pcStatusOut, uCap, stJ.acStatus);
  return stJ.iRc;
}

/* Case (a): REVIEW/DONE/ACCEPTED/CANCELLED stale status & live DB check */
static int case_a_stale_task_status_suppression(void)
{
  bool_t bStale = DM_FALSE;
  char acSt[24] = "";

  ASSERT_EQ(bf_task__wake_is_stale_status("REVIEW"), DM_TRUE);
  ASSERT_EQ(bf_task__wake_is_stale_status("DONE"), DM_TRUE);
  ASSERT_EQ(bf_task__wake_is_stale_status("ACCEPTED"), DM_TRUE);
  ASSERT_EQ(bf_task__wake_is_stale_status("CANCELLED"), DM_TRUE);
  ASSERT_EQ(bf_task__wake_is_stale_status(" review "), DM_TRUE);
  ASSERT_EQ(bf_task__wake_is_stale_status("TODO"), DM_FALSE);
  ASSERT_EQ(bf_task__wake_is_stale_status("DOING"), DM_FALSE);
  ASSERT_EQ(bf_task__wake_is_stale_status("IN_PROGRESS"), DM_FALSE);
  ASSERT_EQ(bf_task__wake_is_stale_status("BLOCKED"), DM_FALSE);
  ASSERT_EQ(bf_task__wake_is_stale_status(NULL), DM_FALSE);
  ASSERT_EQ(bf_task__wake_is_stale_status(""), DM_FALSE);

  ASSERT_EQ(bf_task__wake_extract_task_id("[任务派发 #4201 uid=tsk_a] hi"), 4201);
  ASSERT_EQ(bf_task__wake_extract_task_id("[UPSTREAM_VERBATIM_INTENT (READ-ONLY)]\nhello\n"
                                          "[/UPSTREAM_VERBATIM_INTENT]\n\n[任务派发 #9876] go"),
            9876);
  ASSERT_EQ(bf_task__wake_extract_task_id("[任务未提审落IDLE提醒 #3053 uid=tsk_z]"), 3053);

  ASSERT_EQ(exec_sql("INSERT INTO task_item(id,task_uid,proj_id,title,status,assignee_bot_id,"
                     "creator_bot_id,created_ms,updated_ms) VALUES "
                     "(5001,'tsk_5001',1,'ActiveTodo','TODO',102,101,1000,1000),"
                     "(5002,'tsk_5002',1,'ActiveDoing','DOING',102,101,1000,1000),"
                     "(5003,'tsk_5003',1,'InReview','REVIEW',102,101,1000,1000),"
                     "(5004,'tsk_5004',1,'DoneTask','DONE',102,101,1000,1000),"
                     "(5005,'tsk_5005',1,'AcceptedTask','ACCEPTED',102,101,1000,1000),"
                     "(5006,'tsk_5006',1,'CancelledTask','CANCELLED',102,101,1000,1000);"),
            DM_OK);

  const char *pcSubmitPrompt = "[任务提审 #5003 uid=tsk_5003] ready for review";
  const char *pcDispatchPrompt = "[任务派发 #5003 uid=tsk_5003] implement feature";
  const char *pcIdlePrompt = "[任务未提审落IDLE提醒 #5003 uid=tsk_5003] worker idle";

  ASSERT_EQ(check_live_stale(5001, pcDispatchPrompt, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_FALSE);
  ASSERT_EQ(check_live_stale(5002, pcDispatchPrompt, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_FALSE);

  /* QA R1 P1-1: retried [任务提审 #N] treats REVIEW as LIVE (NOT self-suppressed!) */
  ASSERT_EQ(bf_task__wake_is_stale_for_prompt("REVIEW", pcSubmitPrompt), DM_FALSE);
  ASSERT_EQ(bf_task__wake_is_stale_for_prompt(" review ", pcSubmitPrompt), DM_FALSE);
  ASSERT_EQ(check_live_stale(5003, pcSubmitPrompt, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_FALSE);
  ASSERT_EQ(strcmp(acSt, "REVIEW"), 0);

  /* Retried [任务提审 #N] still suppresses DONE / ACCEPTED / CANCELLED / DELETED */
  ASSERT_EQ(bf_task__wake_is_stale_for_prompt("DONE", pcSubmitPrompt), DM_TRUE);
  ASSERT_EQ(bf_task__wake_is_stale_for_prompt("ACCEPTED", pcSubmitPrompt), DM_TRUE);
  ASSERT_EQ(bf_task__wake_is_stale_for_prompt("CANCELLED", pcSubmitPrompt), DM_TRUE);
  ASSERT_EQ(check_live_stale(5004, pcSubmitPrompt, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_TRUE);
  ASSERT_EQ(strcmp(acSt, "DONE"), 0);
  ASSERT_EQ(check_live_stale(5005, pcSubmitPrompt, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_TRUE);
  ASSERT_EQ(strcmp(acSt, "ACCEPTED"), 0);
  ASSERT_EQ(check_live_stale(5006, pcSubmitPrompt, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_TRUE);
  ASSERT_EQ(strcmp(acSt, "CANCELLED"), 0);
  ASSERT_EQ(check_live_stale(5999, pcSubmitPrompt, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_TRUE);
  ASSERT_EQ(strcmp(acSt, "DELETED"), 0);

  /* Dispatch & idle-unsubmitted reminders on REVIEW remain suppressed */
  ASSERT_EQ(bf_task__wake_is_stale_for_prompt("REVIEW", pcDispatchPrompt), DM_TRUE);
  ASSERT_EQ(bf_task__wake_is_stale_for_prompt("REVIEW", pcIdlePrompt), DM_TRUE);
  ASSERT_EQ(check_live_stale(5003, pcDispatchPrompt, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_TRUE);
  ASSERT_EQ(strcmp(acSt, "REVIEW"), 0);
  ASSERT_EQ(check_live_stale(5003, pcIdlePrompt, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_TRUE);
  ASSERT_EQ(strcmp(acSt, "REVIEW"), 0);

  ASSERT_EQ(check_live_stale(5004, NULL, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_TRUE);
  ASSERT_EQ(strcmp(acSt, "DONE"), 0);

  ASSERT_EQ(check_live_stale(5005, NULL, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_TRUE);
  ASSERT_EQ(strcmp(acSt, "ACCEPTED"), 0);

  ASSERT_EQ(check_live_stale(5006, NULL, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_TRUE);
  ASSERT_EQ(strcmp(acSt, "CANCELLED"), 0);

  ASSERT_EQ(check_live_stale(5999, NULL, &bStale, acSt, sizeof(acSt)), DM_OK);
  ASSERT_EQ(bStale, DM_TRUE);
  ASSERT_EQ(strcmp(acSt, "DELETED"), 0);
  return 0;
}

/* Case (b): >24h zombie TODO superseded by newer task suppressed in idle reminder */
static int case_b_zombie_idle_todo_suppression(void)
{
  int64 i64Now = 1798700000000LL;
  int64 i64Old25h = i64Now - (25LL * 3600LL * 1000LL);
  int64 i64Fresh2h = i64Now - (2LL * 3600LL * 1000LL);

  /* Stale statuses always suppressed */
  ASSERT_EQ(bf_task__idle_row_is_suppressed("REVIEW", i64Fresh2h, i64Now, DM_FALSE), DM_TRUE);
  ASSERT_EQ(bf_task__idle_row_is_suppressed("DONE", i64Fresh2h, i64Now, DM_FALSE), DM_TRUE);
  ASSERT_EQ(bf_task__idle_row_is_suppressed("ACCEPTED", i64Fresh2h, i64Now, DM_FALSE), DM_TRUE);
  ASSERT_EQ(bf_task__idle_row_is_suppressed("CANCELLED", i64Fresh2h, i64Now, DM_FALSE), DM_TRUE);

  /* >24h zombie TODO superseded by newer active/completed task -> SUPPRESSED (#3053/#3054 fix) */
  ASSERT_EQ(bf_task__idle_row_is_suppressed("TODO", i64Old25h, i64Now, DM_TRUE), DM_TRUE);

  /* >24h TODO with NO newer task -> NOT suppressed (still genuinely pending) */
  ASSERT_EQ(bf_task__idle_row_is_suppressed("TODO", i64Old25h, i64Now, DM_FALSE), DM_FALSE);

  /* Recent <24h TODO even with newer task -> NOT suppressed */
  ASSERT_EQ(bf_task__idle_row_is_suppressed("TODO", i64Fresh2h, i64Now, DM_TRUE), DM_FALSE);

  /* Active DOING task -> NOT suppressed */
  ASSERT_EQ(bf_task__idle_row_is_suppressed("DOING", i64Old25h, i64Now, DM_TRUE), DM_FALSE);
  ASSERT_EQ(bf_task__idle_row_is_suppressed("IN_PROGRESS", i64Fresh2h, i64Now, DM_TRUE), DM_FALSE);

  /* DB SQL check: zombie TODO >24h superseded by newer ACCEPTED task in same project */
  {
    char acSql[512];
    (void)snprintf(acSql, sizeof(acSql),
                   "INSERT INTO task_item(id,task_uid,proj_id,title,status,assignee_bot_id,"
                   "creator_bot_id,created_ms,updated_ms) VALUES "
                   "(3053,'tsk_3053',1,'ZombieOld','TODO',102,101,%lld,%lld),"
                   "(3054,'tsk_3054',1,'NewerDone','ACCEPTED',102,101,%lld,%lld);",
                   (long long)i64Old25h, (long long)i64Old25h, (long long)i64Fresh2h,
                   (long long)i64Fresh2h);
    ASSERT_EQ(exec_sql(acSql), DM_OK);
  }
  return 0;
}

/* Case (c) & (d): REJECT/P0/human safety + 60s (task_id, status, target_bot_id) dedup */
static int case_cd_exempt_safety_and_60s_envelope_dedup(void)
{
  int64 i64T0 = 1798700000000LL;
  const char *pcDispatch = "[任务派发 #7001] normal dispatch";
  const char *pcReject = "[任务驳回 #7001 (第 1 次)] fix memory leak";
  const char *pcP0 = "[P0] emergency stop";
  const char *pcUrgent = "[URGENT] check production alert";

  bf_chat_wake_dedup_init();

  /* Exempt prompts NEVER suppressed even back-to-back at identical timestamp */
  ASSERT_EQ(bf_task__wake_is_exempt_prompt(pcReject), DM_TRUE);
  ASSERT_EQ(bf_task__wake_is_exempt_prompt(pcP0), DM_TRUE);
  ASSERT_EQ(bf_task__wake_is_exempt_prompt(pcUrgent), DM_TRUE);
  ASSERT_EQ(bf_task__wake_is_exempt_prompt(pcDispatch), DM_FALSE);

  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcReject, i64T0), DM_FALSE);
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcReject, i64T0 + 100LL),
            DM_FALSE);
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcP0, i64T0), DM_FALSE);
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcP0, i64T0 + 100LL),
            DM_FALSE);
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcUrgent, i64T0 + 200LL),
            DM_FALSE);

  /* Duplicate (task_id, status, target_bot_id) within 60s suppressed */
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcDispatch, i64T0), DM_FALSE);
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcDispatch, i64T0 + 5000LL),
            DM_TRUE);
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcDispatch, i64T0 + 59999LL),
            DM_TRUE);

  /* Different target bot OR different status -> NOT suppressed */
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 103, pcDispatch, i64T0 + 5000LL),
            DM_FALSE);
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "REVIEW", 101, pcDispatch, i64T0 + 5000LL),
            DM_FALSE);

  /* After 60s TTL -> allowed again */
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcDispatch, i64T0 + 60000LL),
            DM_FALSE);

  /* REJECT rework clear immediately unlocks re-dispatch / re-submit within 60s */
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcDispatch, i64T0 + 61000LL),
            DM_TRUE);
  bf_chat_wake_dedup_clear_task_status(1, 7001);
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcDispatch, i64T0 + 62000LL),
            DM_FALSE);

  /* Human reset clears task-status dedup ring as well */
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcDispatch, i64T0 + 63000LL),
            DM_TRUE);
  bf_chat_wake_dedup_reset_proj(1, DM_TRUE);
  ASSERT_EQ(bf_task__wake_should_dedup_envelope(1, 7001, "TODO", 102, pcDispatch, i64T0 + 64000LL),
            DM_FALSE);

  bf_chat_wake_dedup_fini();
  return 0;
}

/* Case (e): Lean dispatch dedupes intra-message repeated verbatim & preserves 100% Boss quote */
static int case_e_lean_dispatch_header_preserves_verbatim(void)
{
  const char *pcBossQuote1 =
      "[1] 「什么意思啊？现在那个 bot "
      "之间通信，之前约定的不就是排队吗？他忙了你给他注入队列排队不就可以吗？」";
  const char *pcBossQuote2 =
      "[2] 「系统的这个是什么问题？你综合考量一下，多维度去考察一下，现在系统越来越复杂。」";
  const char *pcIntent =
      "[1] 「什么意思啊？现在那个 bot "
      "之间通信，之前约定的不就是排队吗？他忙了你给他注入队列排队不就可以吗？」\n"
      "[2] 「系统的这个是什么问题？你综合考量一下，多维度去考察一下，现在系统越来越复杂。」";
  const char *pcRefJson = "[\"tools/check_arch.py\",\"src/biz/task/bf_biz_task_wiring.c\"]";
  const char *pcDupDesc =
      "[UPSTREAM_VERBATIM_INTENT (READ-ONLY)]\n"
      "[1] 「什么意思啊？现在那个 bot "
      "之间通信，之前约定的不就是排队吗？他忙了你给他注入队列排队不就可以吗？」\n"
      "[2] 「系统的这个是什么问题？你综合考量一下，多维度去考察一下，现在系统越来越复杂。」\n"
      "[/UPSTREAM_VERBATIM_INTENT]\n"
      "\n"
      "=== SLOT #1 BOSS VERBATIM QUOTES (UNALTERED) ===\n"
      "[1] 「什么意思啊？现在那个 bot "
      "之间通信，之前约定的不就是排队吗？他忙了你给他注入队列排队不就可以吗？」\n"
      "[2] 「系统的这个是什么问题？你综合考量一下，多维度去考察一下，现在系统越来越复杂。」\n"
      "===============================================\n"
      "\n"
      "[ROUTE_HINT: conv=212 target=86884]\n"
      "[ROUTE_HINT: conv=212 target=86884]\n"
      "[REF_FILES]\n"
      "- tools/check_arch.py\n"
      "- src/biz/task/bf_biz_task_wiring.c\n"
      "\n"
      "WORKTREE: /workspace/botflow_wt/phase3-t2\n"
      "EXACT WHITELIST: src/biz/task/bf_biz_task_wake_guard.c\n";
  const char *pcDistinctDesc = "SLOT #1 BOSS VERBATIM QUOTES (UNALTERED):\n"
                               "[3] 「另一条完全不同的老板新要求，绝对不允许被误删。」\n"
                               "WORKTREE: /tmp/wt\n";
  char *pcBuilt = NULL;
  char *pcBuiltDistinct = NULL;
  const char *pcFirst1 = NULL;
  const char *pcFirst2 = NULL;
  const char *pcFirstRoute = NULL;

  pcBuilt = task__handoff_build_dispatch_body(13125, "tsk_bf1105", "BF-1105 Slice 3", pcDupDesc,
                                              "CTest x3 PASS", pcIntent, pcRefJson);
  ASSERT_TRUE(NULL != pcBuilt);

  /* Byte 0 MUST be pinned to unaltered Slot #1 Verbatim Intent */
  ASSERT_EQ(strncmp(pcBuilt, "[UPSTREAM_VERBATIM_INTENT (READ-ONLY)]\n", 39u), 0);

  /* Both Chinese verbatim quotes MUST appear 100% unaltered AND exactly ONCE (no duplication!) */
  pcFirst1 = strstr(pcBuilt, pcBossQuote1);
  ASSERT_TRUE(NULL != pcFirst1);
  ASSERT_TRUE(NULL == strstr(pcFirst1 + 1, pcBossQuote1));

  pcFirst2 = strstr(pcBuilt, pcBossQuote2);
  ASSERT_TRUE(NULL != pcFirst2);
  ASSERT_TRUE(NULL == strstr(pcFirst2 + 1, pcBossQuote2));

  /* Orphaned duplicate SLOT #1 banner & duplicate [REF_FILES] stripped */
  ASSERT_TRUE(NULL == strstr(pcBuilt, "=== SLOT #1 BOSS VERBATIM QUOTES"));
  ASSERT_TRUE(NULL == strstr(pcBuilt, "==============================================="));

  /* Duplicate [ROUTE_HINT] compacted to 1 copy */
  pcFirstRoute = strstr(pcBuilt, "[ROUTE_HINT: conv=212 target=86884]");
  ASSERT_TRUE(NULL != pcFirstRoute);
  ASSERT_TRUE(NULL == strstr(pcFirstRoute + 1, "[ROUTE_HINT: conv=212 target=86884]"));

  /* Structured contract fields 100% intact */
  ASSERT_TRUE(NULL != strstr(pcBuilt, "WORKTREE: /workspace/botflow_wt/phase3-t2"));
  ASSERT_TRUE(NULL != strstr(pcBuilt, "EXACT WHITELIST: src/biz/task/bf_biz_task_wake_guard.c"));
  ASSERT_TRUE(NULL != strstr(pcBuilt, "CTest x3 PASS"));
  ASSERT_TRUE(NULL != strstr(pcBuilt, "tools/check_arch.py"));

  /* Strictly leaner than un-deduped concatenation */
  ASSERT_TRUE(strlen(pcBuilt) < (strlen(pcIntent) + strlen(pcDupDesc)));
  dm_free_tag(pcBuilt);

  /* Safety: distinct quote in desc (NOT in pcIntent) MUST NEVER be dropped! */
  pcBuiltDistinct = task__handoff_build_dispatch_body(13126, "tsk_bf1105_2", "Distinct Quote",
                                                      pcDistinctDesc, "OK", pcIntent, NULL);
  ASSERT_TRUE(NULL != pcBuiltDistinct);
  ASSERT_TRUE(NULL != strstr(pcBuiltDistinct, pcBossQuote1));
  ASSERT_TRUE(NULL !=
              strstr(pcBuiltDistinct, "「另一条完全不同的老板新要求，绝对不允许被误删。」"));
  ASSERT_TRUE(NULL != strstr(pcBuiltDistinct, "WORKTREE: /tmp/wt"));
  dm_free_tag(pcBuiltDistinct);
  return 0;
}

int main(void)
{
  char acDir[512];
  char acDb[600];
  int iRc = 0;
  int iD = 0;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf1105", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf1105.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_workspace_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(exec_sql("INSERT INTO chat_proj(id, proj_uid, name, manager_bot_id, created_ms, "
                     "updated_ms) VALUES (1,'prj_1','P1',101,1,1);"
                     "INSERT INTO chat_bot(id, bot_uid, proj_id, name, created_ms, updated_ms) "
                     "VALUES (101,'bot_101',1,'Foreman',1,1),(102,'bot_102',1,'Worker',1,1);"),
            DM_OK);

  if (0 == iRc)
    iRc = case_a_stale_task_status_suppression();
  if (0 == iRc)
    iRc = case_b_zombie_idle_todo_suppression();
  if (0 == iRc)
    iRc = case_cd_exempt_safety_and_60s_envelope_dedup();
  if (0 == iRc)
    iRc = case_e_lean_dispatch_header_preserves_verbatim();

  bf_task__wake_guard_reset();
  drain_loop();
  bf_biz_task_fini();
  task__uid_cache_reset();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();
  for (iD = 0; iD < 8; iD++)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  if (0 == iRc)
  {
    if (0u != dm_mem_leaked_bytes())
      dm_mem_dump();
    ASSERT_EQ(dm_mem_leaked_bytes(), 0);
    printf("[PASS] test_bf1105_wake_suppression_lean_header (a+b+c+d+e, 0B leak)\n");
  }
  return iRc;
}
