/**
 ******************************************************************************
 * @file    test_bf650_handoff_auto_resume.c
 * @brief   BF-650 (#33988) 交接后自动续跑 + BF-650/BF-664 互斥防双重唤醒 +
 *          chat_session_ref 读写对称设备别名归一与启动多行核销 L1 回归单测
 *          （TC-BF650-01..06 + 0B 内存泄漏）。
 ******************************************************************************
 */

#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/task/bf_biz_task.h"
#include "biz/task/bf_biz_task_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>
#include <dm/screen.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf650_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf650_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);
extern void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);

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

static void pump_until(dm_in const int *piPending, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while ((0 != *piPending) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf650_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf650_sleep_ms(4u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct dfx_cap
{
  uint32 u32Count;
  char aacLines[32][512];
} dfx_cap_st;

static void on_dfx_line(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvUser)
{
  dfx_cap_st *pstC = (dfx_cap_st *)pvUser;
  (void)eLevel;
  if ((NULL != pstC) && (NULL != pcLine) && (pstC->u32Count < 32u))
  {
    bf_str_copy(pstC->aacLines[pstC->u32Count], sizeof(pstC->aacLines[0]), pcLine);
    pstC->u32Count++;
  }
}

static bool_t dfx_has(dm_in const dfx_cap_st *pstC, dm_in const char *pcN1, dm_in const char *pcN2)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstC->u32Count; u32I++)
  {
    if ((NULL != strstr(pstC->aacLines[u32I], pcN1)) &&
        ((NULL == pcN2) || (NULL != strstr(pstC->aacLines[u32I], pcN2))))
      return DM_TRUE;
  }
  return DM_FALSE;
}

typedef struct dispatch_cap
{
  uint32 u32Total;
  uint32 u32AutoResume;
  uint32 u32IdleRemind;
  int64 ai64BotIDs[16];
  char aacPrompts[16][512];
} dispatch_cap_st;

static dispatch_cap_st g_stDisp;

static void on_dispatch_spy(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL == pstOut)
    return;
  if (g_stDisp.u32Total < 16u)
  {
    g_stDisp.ai64BotIDs[g_stDisp.u32Total] = pstOut->i64BotID;
    bf_str_copy(g_stDisp.aacPrompts[g_stDisp.u32Total], sizeof(g_stDisp.aacPrompts[0]),
                (NULL != pstOut->pcMergedPrompt) ? pstOut->pcMergedPrompt : "");
  }
  g_stDisp.u32Total++;
  if ((NULL != pstOut->pcMergedPrompt) &&
      (NULL != strstr(pstOut->pcMergedPrompt, "[HANDOFF_AUTO_RESUME]")))
    g_stDisp.u32AutoResume++;
  if ((NULL != pstOut->pcMergedPrompt) && (NULL != strstr(pstOut->pcMergedPrompt, "落IDLE提醒")))
    g_stDisp.u32IdleRemind++;
  /* Clear active turn so subsequent handoff tests see IDLE state */
  bf_chat__cache_set_active_turn(pstOut->i64BotID, 0, 0);
  bf_chat_mailbox_mark_idle(pstOut->i64BotID, pstOut->i64TurnID);
}

typedef struct handoff_wait
{
  int iPending;
  int iRc;
  bf_chat_handoff_trigger_out_st stOut;
} handoff_wait_st;

static void on_handoff_done(dm_in int iRc, dm_in const bf_chat_handoff_trigger_out_st *pstOut,
                            dm_io void *pvUser)
{
  handoff_wait_st *pstW = (handoff_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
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
  pstW->iPending = 0;
}

typedef struct sess_find_wait
{
  int iPending;
  int iRc;
  bool_t bFound;
  bf_chat_session_ref_st stOut;
} sess_find_wait_st;

static void on_sess_find(dm_in int iRc, dm_in bool_t bFound,
                         dm_in const bf_chat_session_ref_st *pstRef, dm_io void *pvUser)
{
  sess_find_wait_st *pstW = (sess_find_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->bFound = bFound;
  if (NULL != pstRef)
    pstW->stOut = *pstRef;
  pstW->iPending = 0;
}

static int db_seed_fixture_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  int64 i64Now = bf_now_utc_ms();
  char acSql[4096];
  (void)pvUser;
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id, proj_uid, name, manager_bot_id, created_ms, updated_ms) "
      "VALUES(1, 'proj-bf650', 'BF650Proj', 10, %lld, %lld);"
      "INSERT INTO chat_bot(id, bot_uid, proj_id, name, org_role, exec_device_id, "
      "created_ms, updated_ms) VALUES"
      "(10, 'bot-foreman-10', 1, 'Foreman10', 'foreman', 'dev-mac-real', %lld, %lld),"
      "(11, 'bot-idle-11', 1, 'Idle11', 'worker', 'dev-mac-real', %lld, %lld),"
      "(12, 'bot-worker-12', 1, 'Worker12', 'worker', 'dev-mac-real', %lld, %lld),"
      "(13, 'bot-dec-13', 1, 'Dec13', 'worker', 'dev-mac-real', %lld, %lld),"
      "(14, 'bot-shut-14', 1, 'Shut14', 'worker', 'dev-mac-real', %lld, %lld);"
      "INSERT INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, updated_ms) VALUES"
      "(100, 'conv-10', 1, 'dm_human', 'DM10', %lld, %lld),"
      "(101, 'conv-11', 1, 'dm_human', 'DM11', %lld, %lld),"
      "(102, 'conv-12', 1, 'dm_human', 'DM12', %lld, %lld),"
      "(103, 'conv-13', 1, 'dm_human', 'DM13', %lld, %lld),"
      "(104, 'conv-14', 1, 'dm_human', 'DM14', %lld, %lld),"
      "(105, 'conv-10-12', 1, 'dm_bot', 'DM10_12', %lld, %lld);"
      "INSERT INTO chat_conv_member(conv_id, bot_id, joined_ms) VALUES"
      "(100,10,%lld),(101,11,%lld),(102,12,%lld),(103,13,%lld),(104,14,%lld),"
      "(105,10,%lld),(105,12,%lld);"
      "INSERT INTO task_item(id, task_uid, proj_id, assignee_bot_id, creator_bot_id, stage, "
      "title, status, created_ms, updated_ms) VALUES"
      "(8001, 'tsk-8001', 1, 10, 10, 'S4', 'ForemanDoingTask', 'DOING', %lld, %lld),"
      "(8002, 'tsk-8002', 1, 12, 10, 'S4', 'WorkerDoingTask', 'DOING', %lld, %lld),"
      "(8003, 'tsk-8003', 1, 13, 10, 'S4', 'DecisionBlockedTask', 'DOING', %lld, %lld),"
      "(8004, 'tsk-8004', 1, 14, 10, 'S4', 'ShutdownGuardTask', 'DOING', %lld, %lld),"
      "(8005, 'tsk-8005', 1, 11, 10, 'S4', 'DoneTaskOnly', 'DONE', %lld, %lld);"
      "INSERT INTO task_decision(id, decision_uid, proj_id, conv_id, bot_id, title, status, "
      "created_ms, updated_ms) VALUES"
      "(901, 'dec-901', 1, 103, 13, 'Need Boss Decision', 'OPEN', %lld, %lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now);
  return dm_db_exec(pstDb, acSql);
}

static int trigger_handoff_sync(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                dm_in bf_chat_handoff_mode_en eMode, dm_in bool_t bForceCancel,
                                dm_in bool_t bClearRedlines, dm_in const char *pcBlockerFpOpt)
{
  bf_chat_handoff_trigger_in_st stIn;
  handoff_wait_st stW;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = i64BotID;
  stIn.i64ConvID = i64ConvID;
  stIn.pcReasonOpt = "manual";
  stIn.pcModeOpt = "self_write";
  stIn.pcSelfSummaryOpt = "BF-650 brief next action";
  stIn.pcBlockerFpOpt = pcBlockerFpOpt;
  stIn.eMode = eMode;
  stIn.bForceCancel = bForceCancel;
  stIn.bClearRedlines = bClearRedlines;
  stIn.bManual = DM_TRUE;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  if (DM_OK != bf_chat_handoff_trigger(&stIn, on_handoff_done, &stW))
    return DM_INVALID;
  pump_until(&stW.iPending, 3000u);
  return stW.iRc;
}

typedef struct dedup_verify_job
{
  int iPending;
  int iRc;
  int iBot20Rows;
  int iBot20Hc;
  int iBot20Pi;
  char acBot20Sum[128];
  char acBot20Meta[128];
  int iBot21Rows;
  int iBot21Hc;
  char acBot21Dev[64];
  char acBot21Sess[64];
  char acBot21Sum[128];
  int iBot22Rows;
} dedup_verify_job_st;

static int db_run_session_dedup_check_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  dedup_verify_job_st *pstJ = (dedup_verify_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int64 i64Now = bf_now_utc_ms();
  char acSql[2048];
  int iRc = DM_OK;

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_session_ref(bot_id, device_id, vendor, native_sess_id, created_ms, "
      "updated_ms, handoff_count, handoff_pending_inject, handoff_summary_text, "
      "handoff_meta_json) VALUES"
      "(20, 'dev-mac-real', 'codex', 'sess-20-canon', %lld, %lld, 2, 0, '', '{}'),"
      "(20, 'local', 'codex', 'sess-20-old', %lld, %lld, 5, 1, 'ALIAS_SUM_20', "
      " '{\"state_file\":\"/s20.md\"}'),"
      "(20, 'dev_local', 'codex', '', %lld, %lld, 3, 0, '', '{}'),"
      "(21, 'local', 'agy', 'sess-21-older', %lld, %lld, 1, 0, '', '{}'),"
      "(21, 'dev_local', 'agy', 'sess-21-best', %lld, %lld, 4, 1, 'ALIAS_ONLY_21', '{}'),"
      "(22, 'dev_a', 'claude', 'sess-a', %lld, %lld, 1, 0, '', '{}'),"
      "(22, 'dev_b', 'claude', 'sess-b', %lld, %lld, 1, 0, '', '{}');",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)(i64Now + 10),
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)(i64Now + 20), (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)(i64Now + 5));
  iRc = dm_db_exec(pstDb, acSql);
  if (DM_OK != iRc)
    return iRc;
  iRc = bf_chat__session_ref_dedup_aliases_db(pstDb);
  if (DM_OK != iRc)
    return iRc;
  /* 2nd call must be strictly idempotent */
  iRc = bf_chat__session_ref_dedup_aliases_db(pstDb);
  if (DM_OK != iRc)
    return iRc;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COUNT(1), COALESCE(MAX(handoff_count),0), "
                          "COALESCE(MAX(handoff_pending_inject),0), "
                          "COALESCE(MAX(handoff_summary_text),''), "
                          "COALESCE(MAX(handoff_meta_json),'') "
                          "FROM chat_session_ref WHERE bot_id=20 AND vendor='codex';",
                          &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      pstJ->iBot20Rows = dm_db_col_int(pstS, 0);
      pstJ->iBot20Hc = dm_db_col_int(pstS, 1);
      pstJ->iBot20Pi = dm_db_col_int(pstS, 2);
      bf_str_copy(pstJ->acBot20Sum, sizeof(pstJ->acBot20Sum), dm_db_col_text(pstS, 3));
      bf_str_copy(pstJ->acBot20Meta, sizeof(pstJ->acBot20Meta), dm_db_col_text(pstS, 4));
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COUNT(1), COALESCE(MAX(handoff_count),0), "
                          "COALESCE(MAX(device_id),''), COALESCE(MAX(native_sess_id),''), "
                          "COALESCE(MAX(handoff_summary_text),'') "
                          "FROM chat_session_ref WHERE bot_id=21 AND vendor='agy';",
                          &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      pstJ->iBot21Rows = dm_db_col_int(pstS, 0);
      pstJ->iBot21Hc = dm_db_col_int(pstS, 1);
      bf_str_copy(pstJ->acBot21Dev, sizeof(pstJ->acBot21Dev), dm_db_col_text(pstS, 2));
      bf_str_copy(pstJ->acBot21Sess, sizeof(pstJ->acBot21Sess), dm_db_col_text(pstS, 3));
      bf_str_copy(pstJ->acBot21Sum, sizeof(pstJ->acBot21Sum), dm_db_col_text(pstS, 4));
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COUNT(1) FROM chat_session_ref WHERE bot_id=22 AND "
                          "vendor='claude';",
                          &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
      pstJ->iBot22Rows = dm_db_col_int(pstS, 0);
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static void on_dedup_verify_done(dm_in int iRc, dm_io void *pvUser)
{
  dedup_verify_job_st *pstJ = (dedup_verify_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int test_bf650_session_ref_norm_and_dedup(void)
{
  dedup_verify_job_st stV;
  sess_find_wait_st stFind;
  bf_chat_session_ref_st stUp;
  rc_wait_st stRc;

  memset(&stV, 0, sizeof(stV));
  stV.iPending = 1;
  ASSERT_EQ(dm_db_submit(db_run_session_dedup_check_db, on_dedup_verify_done, &stV), DM_OK);
  pump_until(&stV.iPending, 2000u);
  ASSERT_EQ(stV.iRc, DM_OK);
  ASSERT_EQ(stV.iBot20Rows, 1);
  ASSERT_EQ(stV.iBot20Hc, 5);
  ASSERT_EQ(stV.iBot20Pi, 1);
  ASSERT_TRUE(0 == strcmp(stV.acBot20Sum, "ALIAS_SUM_20"));
  ASSERT_TRUE(NULL != strstr(stV.acBot20Meta, "/s20.md"));
  ASSERT_EQ(stV.iBot21Rows, 1);
  ASSERT_EQ(stV.iBot21Hc, 4);
  ASSERT_TRUE(0 == strcmp(stV.acBot21Dev, "dev-mac-real"));
  ASSERT_TRUE(0 == strcmp(stV.acBot21Sess, "sess-21-best"));
  ASSERT_TRUE(0 == strcmp(stV.acBot21Sum, "ALIAS_ONLY_21"));
  ASSERT_EQ(stV.iBot22Rows, 2);

  /* Read symmetry: "local" & "dev_local" hit canonical "dev-mac-real" */
  memset(&stFind, 0, sizeof(stFind));
  stFind.iPending = 1;
  ASSERT_EQ(bf_chat_session_find(21, 0, "local", "agy", on_sess_find, &stFind), DM_OK);
  pump_until(&stFind.iPending, 2000u);
  ASSERT_EQ(stFind.iRc, DM_OK);
  ASSERT_EQ(stFind.bFound, DM_TRUE);
  ASSERT_TRUE(0 == strcmp(stFind.stOut.acDeviceID, "dev-mac-real"));
  ASSERT_TRUE(0 == strcmp(stFind.stOut.acNativeSessID, "sess-21-best"));

  /* Cross-device empty device_id preserves empty path + distinct real devices isolated */
  memset(&stFind, 0, sizeof(stFind));
  stFind.iPending = 1;
  ASSERT_EQ(bf_chat_session_find(22, 0, "dev_a", "claude", on_sess_find, &stFind), DM_OK);
  pump_until(&stFind.iPending, 2000u);
  ASSERT_EQ(stFind.bFound, DM_TRUE);
  ASSERT_TRUE(0 == strcmp(stFind.stOut.acNativeSessID, "sess-a"));

  memset(&stFind, 0, sizeof(stFind));
  stFind.iPending = 1;
  ASSERT_EQ(bf_chat_session_find(22, 0, "", "claude", on_sess_find, &stFind), DM_OK);
  pump_until(&stFind.iPending, 2000u);
  ASSERT_EQ(stFind.bFound, DM_TRUE);
  ASSERT_TRUE(0 == strcmp(stFind.stOut.acNativeSessID, "sess-b"));

  /* Write symmetry: upsert with "local" writes to canonical "dev-mac-real" */
  memset(&stUp, 0, sizeof(stUp));
  stUp.i64BotID = 21;
  bf_str_copy(stUp.acDeviceID, sizeof(stUp.acDeviceID), "local");
  bf_str_copy(stUp.acVendor, sizeof(stUp.acVendor), "agy");
  bf_str_copy(stUp.acNativeSessID, sizeof(stUp.acNativeSessID), "sess-21-updated");
  memset(&stRc, 0, sizeof(stRc));
  stRc.iPending = 1;
  ASSERT_EQ(bf_chat_session_upsert(&stUp, on_rc_done, &stRc), DM_OK);
  pump_until(&stRc.iPending, 2000u);
  ASSERT_EQ(stRc.iRc, DM_OK);

  memset(&stFind, 0, sizeof(stFind));
  stFind.iPending = 1;
  ASSERT_EQ(bf_chat_session_find(21, 0, "dev-mac-real", "agy", on_sess_find, &stFind), DM_OK);
  pump_until(&stFind.iPending, 2000u);
  ASSERT_EQ(stFind.bFound, DM_TRUE);
  ASSERT_TRUE(0 == strcmp(stFind.stOut.acNativeSessID, "sess-21-updated"));

  printf("  [PASS] TC-BF650-06 chat_session_ref norm symmetry + startup alias dedup\n");
  return 0;
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stHooks;
  dfx_cap_st stDfx;
  rc_wait_st stSeed;
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf650_test_%d", (int)getpid());
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755u), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/chat.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(
                &(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-mac-real", .u32DebounceMs = 50u}),
            DM_OK);
  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev-mac-real";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acDir;
  bf_ws_wire_default_hooks(&stWs);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev-mac-real";
  bf_chat_wire_default_hooks(&stHooks);
  stHooks.pfOnDispatch = on_dispatch_spy;
  ASSERT_EQ(bf_biz_chat_init(&stHooks), DM_OK);
  ASSERT_EQ(bf_biz_task_init_with_defaults(NULL, NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stDfx, 0, sizeof(stDfx));
  bf_dfx_log_set_sink(on_dfx_line, &stDfx);

  memset(&stSeed, 0, sizeof(stSeed));
  stSeed.iPending = 1;
  ASSERT_EQ(dm_db_submit(db_seed_fixture_db, on_rc_done, &stSeed), DM_OK);
  pump_until(&stSeed.iPending, 2000u);
  ASSERT_EQ(stSeed.iRc, DM_OK);
  bf_chat__cache_upsert(10, "bot-foreman-10", 1, "dev-mac-real", 1, "codex");
  bf_chat__cache_upsert(11, "bot-idle-11", 1, "dev-mac-real", 1, "codex");
  bf_chat__cache_upsert(12, "bot-worker-12", 1, "dev-mac-real", 1, "codex");
  bf_chat__cache_upsert(13, "bot-dec-13", 1, "dev-mac-real", 1, "codex");
  bf_chat__cache_upsert(14, "bot-shut-14", 1, "dev-mac-real", 1, "codex");

  /* TC-BF650-01: Foreman with active DOING auto-resumes after 1000ms debounce */
  memset(&g_stDisp, 0, sizeof(g_stDisp));
  memset(&stDfx, 0, sizeof(stDfx));
  ASSERT_EQ(trigger_handoff_sync(10, 100, BF_CHAT_HANDOFF_MODE_HANDOFF, DM_FALSE, DM_FALSE, NULL),
            DM_OK);
  pump_ms(1250u);
  ASSERT_EQ(g_stDisp.u32AutoResume, 1u);
  ASSERT_EQ(g_stDisp.ai64BotIDs[0], 10);
  ASSERT_TRUE(NULL != strstr(g_stDisp.aacPrompts[0], "#8001"));
  ASSERT_TRUE(DM_TRUE == dfx_has(&stDfx, "HANDOFF_AUTO_RESUME", "bot=10"));
  printf("  [PASS] TC-BF650-01 Foreman/Architect auto-resume on active DOING\n");

  /* TC-BF650-02: Bot with 0 DOING stays IDLE */
  memset(&g_stDisp, 0, sizeof(g_stDisp));
  ASSERT_EQ(trigger_handoff_sync(11, 101, BF_CHAT_HANDOFF_MODE_HANDOFF, DM_FALSE, DM_FALSE, NULL),
            DM_OK);
  pump_ms(1200u);
  ASSERT_EQ(g_stDisp.u32AutoResume, 0u);
  printf("  [PASS] TC-BF650-02 0 active DOING stays IDLE\n");

  /* TC-BF650-03 & 04: Guardrails (CLEAN / bForceCancel / bClearRedlines / OPEN decision / 30s CD)
   */
  memset(&g_stDisp, 0, sizeof(g_stDisp));
  ASSERT_EQ(trigger_handoff_sync(10, 100, BF_CHAT_HANDOFF_MODE_CLEAN, DM_FALSE, DM_FALSE, NULL),
            DM_OK);
  ASSERT_EQ(trigger_handoff_sync(10, 100, BF_CHAT_HANDOFF_MODE_HANDOFF, DM_TRUE, DM_FALSE, NULL),
            DM_OK);
  ASSERT_EQ(trigger_handoff_sync(10, 100, BF_CHAT_HANDOFF_MODE_HANDOFF, DM_FALSE, DM_TRUE, NULL),
            DM_OK);
  ASSERT_EQ(trigger_handoff_sync(13, 103, BF_CHAT_HANDOFF_MODE_HANDOFF, DM_FALSE, DM_FALSE, NULL),
            DM_OK);
  /* 2nd normal handoff on bot=10 within 30s cooldown -> blocked */
  ASSERT_EQ(trigger_handoff_sync(10, 100, BF_CHAT_HANDOFF_MODE_HANDOFF, DM_FALSE, DM_FALSE, NULL),
            DM_OK);
  pump_ms(1250u);
  ASSERT_EQ(g_stDisp.u32AutoResume, 0u);
  printf("  [PASS] TC-BF650-03/04 CLEAN/ForceCancel/ClearRedlines/OPEN-decision/30s-CD guard\n");

  /* TC-BF650-05: BF-650 cancels BF-664 s_astIdlePend (0 double wakeup) */
  memset(&g_stDisp, 0, sizeof(g_stDisp));
  ASSERT_EQ(bf_chat_dispatch_queued(102, 12, "turn_finish", NULL, NULL), DM_OK);
  pump_ms(80u);
  ASSERT_EQ(trigger_handoff_sync(12, 102, BF_CHAT_HANDOFF_MODE_HANDOFF, DM_FALSE, DM_FALSE, NULL),
            DM_OK);
  pump_ms(1850u);
  ASSERT_EQ(g_stDisp.u32AutoResume, 1u);
  ASSERT_EQ(g_stDisp.u32IdleRemind, 0u);
  printf("  [PASS] TC-BF650-05 BF-650/BF-664 mutual exclusion (1 resume, 0 idle reminder)\n");

  /* TC-BF650-06: chat_session_ref normalization symmetry & startup alias dedup */
  ASSERT_EQ(test_bf650_session_ref_norm_and_dedup(), 0);

  /* Shutdown safety: arm pending timer on bot=14 and immediately fini -> 0 UAF / 0B leak */
  ASSERT_EQ(trigger_handoff_sync(14, 104, BF_CHAT_HANDOFF_MODE_HANDOFF, DM_FALSE, DM_FALSE, NULL),
            DM_OK);
  pump_ms(40u);

  bf_dfx_log_set_sink(NULL, NULL);
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  pump_ms(30u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
    dm_mem_dump();
  ASSERT_EQ(uLeaked, 0u);
  printf("ALL BF-650 L1 TESTS PASSED (6/6 TCs, leaked=0B)\n");
  return 0;
}
