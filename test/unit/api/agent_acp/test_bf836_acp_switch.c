/**
 ******************************************************************************
 * @file    test_bf836_acp_switch.c
 * @brief   BF-836 T3-B3a: ACP account-switch teardown, cache resets, updater hard-kill
 *          (<500ms), host global rules reconciliation, and 0B leak across 3 A->B->A cycles.
 *          Strictly redirects HOME / USERPROFILE / BOTFLOW_DATA_DIR / BOTFLOW_RULES_MOUNT_ROOT
 *          into per-test temp dirs (0 real host ~/.claude / ~/.codex / ~/.gemini pollution).
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/agent_acp/bf_api_acp_rules_mount.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_global_rules.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"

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

static void pump_loop(uint32 u32Rounds)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Rounds; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
}

static void t_env_set(const char *pcName, const char *pcVal)
{
#ifdef _WIN32
  (void)_putenv_s(pcName, (NULL != pcVal) ? pcVal : "");
#endif
  if ((NULL != pcVal) && ('\0' != pcVal[0]))
  {
    (void)dm_os_setenv(pcName, pcVal);
  }
  else
  {
    (void)dm_os_unsetenv(pcName);
  }
}

static void norm_slashes(char *pcPath)
{
  size_t uI = 0u;
  for (uI = 0u; '\0' != pcPath[uI]; uI++)
  {
    if ('\\' == pcPath[uI])
    {
      pcPath[uI] = '/';
    }
  }
}

static int write_pid_file(const char *pcPath, int64 i64Pid)
{
  char acBuf[64];
  int iN = snprintf(acBuf, sizeof(acBuf), "%lld\n", (long long)i64Pid);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acBuf)))
  {
    return DM_OVERFLOW;
  }
  return dm_fs_write_atomic(pcPath, acBuf, (size_t)iN, 0600);
}

static int64 read_pid_file_wait(const char *pcPath, uint32 u32TimeoutMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32TimeoutMs;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    char *pcBuf = NULL;
    size_t uLen = 0u;
    if ((DM_OK == dm_fs_read_file(pcPath, 4096u, &pcBuf, &uLen)) && (NULL != pcBuf) && (uLen > 0u))
    {
      int64 i64Pid = (int64)strtoll(pcBuf, NULL, 10);
      dm_free(pcBuf);
      if (i64Pid > 0)
      {
        return i64Pid;
      }
    }
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(10u);
  }
  return 0;
}

static int run_mock_grandchild(const char *pcPidFile)
{
  uint32 u32I = 0u;
  (void)write_pid_file(pcPidFile, (int64)dm_os_getpid());
  for (u32I = 0u; u32I < 600u; u32I++)
  {
    dm_sleep(50u);
  }
  return 0;
}

static int run_mock_multi_child(const char *pcSelfExe, const char *pcPidFile,
                                const char *pcGcPrefix, int iCount)
{
  dm_proc_st *apstGcs[8];
  char aacPidPaths[8][512];
  int iSpawned = 0;
  int i = 0;
  uint32 u32I = 0u;

  memset(apstGcs, 0, sizeof(apstGcs));
  if (iCount < 1)
  {
    iCount = 1;
  }
  if (iCount > 8)
  {
    iCount = 8;
  }
  (void)write_pid_file(pcPidFile, (int64)dm_os_getpid());
  for (i = 0; i < iCount; i++)
  {
    const char *apcArgs[3];
    dm_proc_opt_st stOpt;
    memset(&stOpt, 0, sizeof(stOpt));
    (void)snprintf(aacPidPaths[i], sizeof(aacPidPaths[i]), "%s_%d.pid", pcGcPrefix, i);
    apcArgs[0] = "--mock-grandchild";
    apcArgs[1] = aacPidPaths[i];
    apcArgs[2] = NULL;
    stOpt.pcExe = pcSelfExe;
    stOpt.ppcArgs = apcArgs;
    stOpt.bHideWindow = DM_TRUE;
    if (DM_OK == dm_proc_spawn(&stOpt, NULL, NULL, NULL, &apstGcs[i]))
    {
      iSpawned++;
    }
  }
  for (u32I = 0u; u32I < 600u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(50u);
  }
  for (i = 0; i < iSpawned; i++)
  {
    dm_proc_free(apstGcs[i]);
  }
  return 0;
}

static int run_mock_acp_child(const char *pcSelfExe, const char *pcPidFile, const char *pcGcPidFile)
{
  const char *apcArgs[3];
  dm_proc_opt_st stOpt;
  dm_proc_st *pstGc = NULL;
  uint32 u32I = 0u;

  (void)write_pid_file(pcPidFile, (int64)dm_os_getpid());
  if ((NULL != pcGcPidFile) && ('\0' != pcGcPidFile[0]))
  {
    memset(&stOpt, 0, sizeof(stOpt));
    apcArgs[0] = "--mock-grandchild";
    apcArgs[1] = pcGcPidFile;
    apcArgs[2] = NULL;
    stOpt.pcExe = pcSelfExe;
    stOpt.ppcArgs = apcArgs;
    stOpt.bHideWindow = DM_TRUE;
    if (DM_OK == dm_proc_spawn(&stOpt, NULL, NULL, NULL, &pstGc))
    {
      for (u32I = 0u; u32I < 600u; u32I++)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
        dm_sleep(50u);
      }
      dm_proc_free(pstGc);
      return 0;
    }
  }
  for (u32I = 0u; u32I < 600u; u32I++)
  {
    dm_sleep(50u);
  }
  return 0;
}

typedef struct sql_sync_ctx
{
  const char *pcSql;
  bool_t bDone;
  int iRc;
} sql_sync_ctx_st;

static int sql_sync_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_sync_ctx_st *pstC = (sql_sync_ctx_st *)pvUser;
  return dm_db_exec(pstDb, pstC->pcSql);
}

static void sql_sync_done(dm_in int iRc, dm_io void *pvUser)
{
  sql_sync_ctx_st *pstC = (sql_sync_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->bDone = DM_TRUE;
}

static int exec_sql_sync(const char *pcSql)
{
  sql_sync_ctx_st stC;
  uint32 u32I = 0u;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  if (DM_OK != dm_db_submit(sql_sync_job, sql_sync_done, &stC))
  {
    return DM_IO;
  }
  for (u32I = 0u; (u32I < 500u) && (DM_FALSE == stC.bDone); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  return (DM_TRUE == stC.bDone) ? stC.iRc : DM_TIMEOUT;
}

typedef struct msg_check_ctx
{
  int64 i64MsgID;
  bool_t bDone;
  int iRc;
  char acStatus[64];
  char acContent[512];
  int64 i64RowCount;
} msg_check_ctx_st;

static int msg_check_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  msg_check_ctx_st *pstC = (msg_check_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if (pstC->i64MsgID > 0)
  {
    iRc = dm_db_prep(pstDb, "SELECT status, body_text FROM chat_msg WHERE id=?1", &pstS);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstS, 1, pstC->i64MsgID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bf_str_copy(pstC->acStatus, sizeof(pstC->acStatus), dm_db_col_text(pstS, 0));
      bf_str_copy(pstC->acContent, sizeof(pstC->acContent), dm_db_col_text(pstS, 1));
    }
    dm_db_finalize(pstS);
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb, "SELECT COUNT(*) FROM chat_msg", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstC->i64RowCount = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void msg_check_done(dm_in int iRc, dm_io void *pvUser)
{
  msg_check_ctx_st *pstC = (msg_check_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->bDone = DM_TRUE;
}

static int query_msg_sync(int64 i64MsgID, msg_check_ctx_st *pstOut)
{
  uint32 u32I = 0u;
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64MsgID = i64MsgID;
  if (DM_OK != dm_db_submit(msg_check_job, msg_check_done, pstOut))
  {
    return DM_IO;
  }
  for (u32I = 0u; (u32I < 500u) && (DM_FALSE == pstOut->bDone); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  return (DM_TRUE == pstOut->bDone) ? pstOut->iRc : DM_TIMEOUT;
}

static int boot_account_stack(const char *pcDataDir, bool_t bPassDataDirToAcp)
{
  char acDbPath[512];
  bf_svc_proc_opt_st stProcOpt;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_api_acp_hooks_st stAcpHooks;

  ASSERT_EQ(dm_fs_mkdir_p(pcDataDir, 0700), DM_OK);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow.db", pcDataDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = pcDataDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = pcDataDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev-bf836-test";
  stWsHooks.pcLocalOs = NULL;
  stWsHooks.pcBackupDir = pcDataDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  stAcpHooks.pcDataDir = (DM_TRUE == bPassDataDirToAcp) ? pcDataDir : NULL;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);
  return 0;
}

static void teardown_account_stack(void)
{
  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  pump_loop(40u);
  dm_db_close();
  pump_loop(20u);
}

static void on_dummy_proc_exit(dm_in int iExitCode, dm_in int iTermSig, dm_io void *pvUser)
{
  (void)iExitCode;
  (void)iTermSig;
  (void)pvUser;
}

static void on_dummy_sched_fire(dm_in const struct bf_sched_fire_ctx *pstCtx, dm_io void *pvUser)
{
  (void)pstCtx;
  (void)pvUser;
}

typedef struct rules_set_wait
{
  bool_t bDone;
  int iRc;
} rules_set_wait_st;

static void on_rules_set_done(dm_in int iRc, dm_in const bf_chat_global_rules_st *pstRules,
                              dm_io void *pvUser)
{
  rules_set_wait_st *pstW = (rules_set_wait_st *)pvUser;
  (void)pstRules;
  pstW->iRc = iRc;
  pstW->bDone = DM_TRUE;
}

static int set_global_rules_sync(const char *pcText)
{
  rules_set_wait_st stW;
  uint32 u32I = 0u;
  memset(&stW, 0, sizeof(stW));
  if (DM_OK != bf_chat_global_rules_set_async(pcText, strlen(pcText), 0, "dev-bf836-test",
                                              on_rules_set_done, &stW))
  {
    return DM_IO;
  }
  for (u32I = 0u; (u32I < 500u) && (DM_FALSE == stW.bDone); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  return (DM_TRUE == stW.bDone) ? stW.iRc : DM_TIMEOUT;
}

static int run_tests(const char *pcSelfExe, const char *pcBaseDir)
{
  char acAcctA[512], acAcctB[512], acHome[512], acRulesRoot[512];
  char acPidFile[512], acGcPidFile[512], acUpdPidFile[512];
  char acBrainDir[512], acTranscript[512];
  char acClaudeRule[512], acCodexRule[512], acGeminiRule[512];
  char acExtraDir[512];
  char acArgs[BF_ACP_CMD_ARGS_MAX][256];
  int64 i64ChildPid = 0, i64GcPid = 0, i64UpdPid = 0;
  uint64 u64T0 = 0u, u64Elapsed = 0u;
  uint32 u32ArgCnt = 0u;
  int iCycle = 0;

  (void)snprintf(acAcctA, sizeof(acAcctA), "%s/acct_a", pcBaseDir);
  (void)snprintf(acAcctB, sizeof(acAcctB), "%s/acct_b", pcBaseDir);
  (void)snprintf(acHome, sizeof(acHome), "%s/fake_home", pcBaseDir);
  (void)snprintf(acRulesRoot, sizeof(acRulesRoot), "%s/rules_root", pcBaseDir);
  (void)snprintf(acExtraDir, sizeof(acExtraDir), "%s/extra_a", pcBaseDir);
  ASSERT_EQ(dm_fs_mkdir_p(acAcctA, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acAcctB, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acHome, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acRulesRoot, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acExtraDir, 0700), DM_OK);
  {
    char acVDir[512];
    (void)snprintf(acVDir, sizeof(acVDir), "%s/.claude", acRulesRoot);
    ASSERT_EQ(dm_fs_mkdir_p(acVDir, 0700), DM_OK);
    (void)snprintf(acVDir, sizeof(acVDir), "%s/.codex", acRulesRoot);
    ASSERT_EQ(dm_fs_mkdir_p(acVDir, 0700), DM_OK);
    (void)snprintf(acVDir, sizeof(acVDir), "%s/.gemini", acRulesRoot);
    ASSERT_EQ(dm_fs_mkdir_p(acVDir, 0700), DM_OK);
  }

  /* Redirect HOME / USERPROFILE / BOTFLOW_DATA_DIR / ANTIGRAVITY_APP_DATA_DIR / CODEX_HOME /
   * BOTFLOW_RULES_MOUNT_ROOT into per-test temp dirs (0 real host pollution!) */
  t_env_set("HOME", acHome);
  t_env_set("USERPROFILE", acHome);
  t_env_set("BOTFLOW_DATA_DIR", acAcctA);
  t_env_set("BOTFLOW_RULES_MOUNT_ROOT", acRulesRoot);
  {
    char acAgyApp[512], acCodexHome[512];
    (void)snprintf(acAgyApp, sizeof(acAgyApp), "%s/.gemini/antigravity-cli", acHome);
    (void)snprintf(acCodexHome, sizeof(acCodexHome), "%s/.codex", acHome);
    t_env_set("ANTIGRAVITY_APP_DATA_DIR", acAgyApp);
    t_env_set("CODEX_HOME", acCodexHome);
  }

  /* ==================== Case 1: Active Turn Flush, Perm-Wait Cancel, Child Tree Kill
   * ==================== */
  ASSERT_EQ(boot_account_stack(acAcctA, DM_TRUE), 0);

  ASSERT_EQ(
      exec_sql_sync("INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
                    "VALUES(1,'proj-a','AcctAProj',1000,1000);"
                    "INSERT INTO chat_bot(id,bot_uid,proj_id,name,created_ms,updated_ms) "
                    "VALUES(10,'bot-a',1,'BotA',1000,1000);"
                    "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
                    "VALUES(100,'conv-a',1,'dm_human','ConvA',1000,1000);"
                    "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms) "
                    "VALUES(7001,'turn-a-7001',1,100,10,'running',1000);"
                    "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,"
                    "body_text,turn_id,status,created_ms,updated_ms) VALUES(500,'msg-a-500',100,1,"
                    "'bot',10,'',7001,'streaming',1000,1000);"),
      DM_OK);

  /* Spawn real child + grandchild process tree bound to ACP pool proc 0 + slot 0 */
  (void)snprintf(acPidFile, sizeof(acPidFile), "%s/acp_child.pid", pcBaseDir);
  (void)snprintf(acGcPidFile, sizeof(acGcPidFile), "%s/acp_gc.pid", pcBaseDir);
  {
    const char *apcCmd[5];
    bf_proc_spawn_opt_st stSp;
    uint32 hProc = BF_PROC_H_INVALID;
    bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[0];
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[0];
    bf_acp_turn_runner_st *pstR = &g_astAcpRunners[0];

    memset(&stSp, 0, sizeof(stSp));
    apcCmd[0] = "--mock-acp-child";
    apcCmd[1] = acPidFile;
    apcCmd[2] = acGcPidFile;
    apcCmd[3] = NULL;
    stSp.pcLabel = "acp.mock.tree";
    stSp.pcProgram = pcSelfExe;
    stSp.ppcArgs = apcCmd;
    stSp.u8Kind = BF_PROC_RESIDENT;
    stSp.pfExit = on_dummy_proc_exit;
    ASSERT_EQ(proc_spawn_managed(&stSp, &hProc), DM_OK);

    i64ChildPid = read_pid_file_wait(acPidFile, 5000u);
    i64GcPid = read_pid_file_wait(acGcPidFile, 5000u);
    ASSERT_TRUE(i64ChildPid > 0);
    ASSERT_TRUE(i64GcPid > 0);
    ASSERT_EQ(dm_proc_is_alive((int)i64ChildPid), DM_TRUE);
    ASSERT_EQ(dm_proc_is_alive((int)i64GcPid), DM_TRUE);

    memset(pstP, 0, sizeof(*pstP));
    pstP->bUsed = DM_TRUE;
    pstP->u32ProcID = 1u;
    pstP->u32Gen = 1u;
    pstP->eState = BF_ACP_ST_READY;
    pstP->hProc = hProc;
    pstP->u32ActiveTurns = 1u;
    bf_str_copy(pstP->acVendor, sizeof(pstP->acVendor), "claude");

    memset(pstS, 0, sizeof(*pstS));
    pstS->bUsed = DM_TRUE;
    pstS->u32SlotID = 1u;
    pstS->u32Gen = 1u;
    pstS->u32ProcID = 1u;
    pstS->u32ProcGen = 1u;
    pstS->eState = BF_ACP_ST_READY;
    pstS->i64ProjID = 1;
    pstS->i64BotID = 10;
    pstS->i64ConvID = 100;
    pstS->i64ActiveTurnID = 7001;
    pstS->u32ActiveTurns = 1u;
    bf_str_copy(pstS->acVendor, sizeof(pstS->acVendor), "claude");

    memset(pstR, 0, sizeof(*pstR));
    pstR->bUsed = DM_TRUE;
    pstR->u32SlotID = 1u;
    pstR->i64ProjID = 1;
    pstR->i64ConvID = 100;
    pstR->i64BotID = 10;
    pstR->i64TurnID = 7001;
    pstR->i64StreamingMsgID = 500;
    pstR->i64StreamingConvSeq = 1;
    pstR->pcReplyBuf = (char *)dm_malloc_tag(64u, DM_MEM_TAG_SCENARIO);
    ASSERT_TRUE(NULL != pstR->pcReplyBuf);
    bf_str_copy(pstR->pcReplyBuf, 64u, "partial account A reply");
    pstR->uReplyLen = strlen(pstR->pcReplyBuf);
    pstR->uReplyCap = 64u;

    /* Arm pending perm_wait via real JSON-RPC session/request_permission + acp.async.wake.poll */
    {
      static const char s_acPermReq[] =
          "{\"jsonrpc\":\"2.0\",\"id\":77,\"method\":\"session/request_permission\","
          "\"params\":{\"sessionId\":\"sess_1\",\"toolCall\":{\"title\":\"run shell\","
          "\"rawInput\":{\"command\":\"echo hi\"}},\"options\":["
          "{\"optionId\":\"opt_reject\",\"kind\":\"reject_once\"},"
          "{\"optionId\":\"opt_once\",\"kind\":\"allow_once\"}]}}";
      bf_acp_update_ev_st stEv;
      memset(&stEv, 0, sizeof(stEv));
      ASSERT_EQ(bf_acp_decode_update_line(1u, s_acPermReq, sizeof(s_acPermReq) - 1u, &stEv), DM_OK);
      ASSERT_EQ(bf_acp__perm_waits_has_slot(1u), DM_TRUE);
    }

    {
      bf_sched_job_req_st stReq;
      memset(&stReq, 0, sizeof(stReq));
      stReq.pcKey = "acp.async.wake.poll";
      stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
      stReq.u32DelayMs = 5000u;
      stReq.u32RepeatMs = 5000u;
      stReq.pfCb = on_dummy_sched_fire;
      ASSERT_EQ(sched_schedule(&stReq, NULL), DM_OK);
      g_stAcpMgr.bAsyncPollArmed = DM_TRUE;
    }

    /* Populate secondary caches + host global rules for Account A */
    ASSERT_EQ(bf_acp__probe_resolve_path("agy", "sess-a", acTranscript, sizeof(acTranscript)),
              DM_TRUE);
    norm_slashes(acTranscript);
    ASSERT_TRUE(NULL != strstr(acTranscript, "fake_home"));
    bf_str_copy(acBrainDir, sizeof(acBrainDir), acTranscript);
    {
      char *pcSlash = strrchr(acBrainDir, '/');
      ASSERT_TRUE(NULL != pcSlash);
      *pcSlash = '\0';
    }
    ASSERT_EQ(dm_fs_mkdir_p(acBrainDir, 0700), DM_OK);
    ASSERT_EQ(dm_fs_write_atomic(acTranscript, "{\"type\":\"CHECKPOINT\",\"status\":\"DONE\"}\n",
                                 39u, 0600),
              DM_OK);
    ASSERT_EQ(bf_acp_probe_agy_compacts("agy", "sess-a"), 1u);

    bf_acp__mcp_profile_cache_set(1, "proj-a", "creative");
    {
      char acProfOut[32];
      bf_acp__mcp_profile_resolve(1, "", NULL, acProfOut, sizeof(acProfOut));
      ASSERT_EQ(strcmp(acProfOut, "creative"), 0);
    }

    /* Apply Account A global rules into sandboxed rules root & DB */
    bf_acp_rules_mount_apply("ACCOUNT_A_RULE_MARKER", strlen("ACCOUNT_A_RULE_MARKER"), 1, NULL);
    (void)snprintf(acClaudeRule, sizeof(acClaudeRule), "%s/.claude/CLAUDE.md", acRulesRoot);
    (void)snprintf(acCodexRule, sizeof(acCodexRule), "%s/.codex/AGENTS.md", acRulesRoot);
    (void)snprintf(acGeminiRule, sizeof(acGeminiRule), "%s/.gemini/AGENTS.md", acRulesRoot);
    {
      char *pcR = NULL;
      size_t uRL = 0u;
      ASSERT_EQ(dm_fs_read_file(acClaudeRule, 65536u, &pcR, &uRL), DM_OK);
      ASSERT_TRUE((NULL != pcR) && (NULL != strstr(pcR, "ACCOUNT_A_RULE_MARKER")));
      dm_free(pcR);
    }

    /* Phase 0: Quiesce rejects new acquire/prompt & cancels acp.async.wake.poll */
    bf_acp_switch_quiesce();
    {
      bf_acp_spawn_req_st stSpawnReq;
      uint32 u32Sid = 0u;
      bf_acp_prompt_req_st stPr;
      memset(&stSpawnReq, 0, sizeof(stSpawnReq));
      stSpawnReq.pcVendor = "claude";
      ASSERT_EQ(bf_acp_acquire_slot(&stSpawnReq, &u32Sid), DM_BUSY);
      memset(&stPr, 0, sizeof(stPr));
      stPr.u32SlotID = 1u;
      stPr.pcText = "blocked";
      ASSERT_EQ(bf_acp_send_prompt(&stPr, NULL), DM_BUSY);
    }
    ASSERT_EQ(g_stAcpMgr.bAsyncPollArmed, DM_FALSE);

    /* Phase 1: Drain/cancel flushes partial draft & cancels perm_wait BEFORE bInited=FALSE */
    ASSERT_TRUE(bf_acp_switch_drain_and_cancel(0u) >= 1u);
    ASSERT_EQ(bf_acp__perm_waits_has_slot(1u), DM_FALSE);
    {
      int64 ai64Turns[8];
      ASSERT_EQ(bf_acp_list_active_turns(ai64Turns, 8u, NULL), 0u);
    }
  }

  /* Also spawn a real long-lived child to verify updater proc_kill (<500ms, 0 orphans) */
  (void)snprintf(acUpdPidFile, sizeof(acUpdPidFile), "%s/acp_upd.pid", pcBaseDir);
  {
    const char *apcUpd[4];
    bf_proc_spawn_opt_st stSp;
    uint32 hUpd = BF_PROC_H_INVALID;
    memset(&stSp, 0, sizeof(stSp));
    apcUpd[0] = "--mock-acp-child";
    apcUpd[1] = acUpdPidFile;
    apcUpd[2] = "";
    apcUpd[3] = NULL;
    stSp.pcLabel = "acp.harness.updater";
    stSp.pcProgram = pcSelfExe;
    stSp.ppcArgs = apcUpd;
    stSp.u8Kind = BF_PROC_ONESHOT;
    stSp.pfExit = on_dummy_proc_exit;
    ASSERT_EQ(proc_spawn_managed(&stSp, &hUpd), DM_OK);
    i64UpdPid = read_pid_file_wait(acUpdPidFile, 5000u);
    ASSERT_TRUE(i64UpdPid > 0);
    ASSERT_EQ(dm_proc_is_alive((int)i64UpdPid), DM_TRUE);
    ASSERT_EQ(proc_kill(hUpd), DM_OK);
  }

  u64T0 = (uint64)bf_now_mono_ms();
  teardown_account_stack();
  u64Elapsed = (uint64)bf_now_mono_ms() - u64T0;
  /* Teardown + proc_kill must be fast (<2000ms including 120ms loop pumps; no 10s grace hang) */
  ASSERT_TRUE(u64Elapsed < 2000u);

  /* Verify 0 orphan OS processes (ACP root, MCP grandchild, updater) */
  ASSERT_EQ(dm_proc_is_alive((int)i64ChildPid), DM_FALSE);
  ASSERT_EQ(dm_proc_is_alive((int)i64GcPid), DM_FALSE);
  ASSERT_EQ(dm_proc_is_alive((int)i64UpdPid), DM_FALSE);

  /* Verify Account A DB received flushed aborted draft */
  ASSERT_EQ(boot_account_stack(acAcctA, DM_TRUE), 0);
  {
    msg_check_ctx_st stMc;
    ASSERT_EQ(query_msg_sync(500, &stMc), DM_OK);
    ASSERT_EQ(strcmp(stMc.acStatus, "aborted"), 0);
    ASSERT_TRUE(NULL != strstr(stMc.acContent, "partial account A reply"));
  }
  teardown_account_stack();

  /* ==================== Case 2: Rebind Account B, Cache Reset, BOTFLOW_DATA_DIR Isolation
   * ==================== */
  /* Deliberately keep BOTFLOW_DATA_DIR pointing to acAcctA to prove B ignores stale env! */
  t_env_set("BOTFLOW_DATA_DIR", acAcctA);
  ASSERT_EQ(boot_account_stack(acAcctB, DM_TRUE), 0);

  /* Account B DB has 0 Account A messages */
  {
    msg_check_ctx_st stMc;
    ASSERT_EQ(query_msg_sync(0, &stMc), DM_OK);
    ASSERT_EQ(stMc.i64RowCount, 0);
  }

  /* Account A MCP profile cache ("creative") was wiped -> falls back to default */
  {
    char acProfOut[32];
    bf_acp__mcp_profile_resolve(1, "", NULL, acProfOut, sizeof(acProfOut));
    ASSERT_TRUE(0 != strcmp(acProfOut, "creative"));
  }

  /* mcp_profile launch args strictly use Account B acDataDir (NOT stale BOTFLOW_DATA_DIR=acAcctA)
   */
  memset(acArgs, 0, sizeof(acArgs));
  u32ArgCnt = bf_acp__mcp_profile_append_launch_args("claude", "code", NULL, acArgs, 0u);
  ASSERT_EQ(u32ArgCnt, 3u);
  ASSERT_TRUE(NULL != strstr(acArgs[2], "acct_b"));
  ASSERT_TRUE(NULL == strstr(acArgs[2], "acct_a"));

  /* Overwrite transcript to 0 compactions -> agy probe cache reset guarantees fresh 0 result */
  ASSERT_EQ(dm_fs_write_atomic(acTranscript, "{\"type\":\"message\",\"ok\":true}\n", 29u, 0600),
            DM_OK);
  ASSERT_EQ(bf_acp_probe_agy_compacts("agy", "sess-a"), 0u);

  /* Reconcile Account B global rules via boot_reconcile -> replaces Account A marker in all 3
   * sandboxed host files */
  ASSERT_EQ(set_global_rules_sync("ACCOUNT_B_RULE_MARKER"), DM_OK);
  bf_chat_global_rules_boot_reconcile();
  pump_loop(50u);
  {
    const char *apcFiles[3] = {acClaudeRule, acCodexRule, acGeminiRule};
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < 3u; u32I++)
    {
      char *pcR = NULL;
      size_t uRL = 0u;
      ASSERT_EQ(dm_fs_read_file(apcFiles[u32I], 65536u, &pcR, &uRL), DM_OK);
      ASSERT_TRUE((NULL != pcR) && (NULL != strstr(pcR, "ACCOUNT_B_RULE_MARKER")));
      ASSERT_TRUE(NULL == strstr(pcR, "ACCOUNT_A_RULE_MARKER"));
      dm_free(pcR);
    }
  }
  teardown_account_stack();

  /* When ACP is initialized with pcDataDir=NULL, must NOT fall back to stale BOTFLOW_DATA_DIR */
  ASSERT_EQ(boot_account_stack(acAcctB, DM_FALSE), 0);
  memset(acArgs, 0, sizeof(acArgs));
  u32ArgCnt = bf_acp__mcp_profile_append_launch_args("claude", "code", NULL, acArgs, 0u);
  ASSERT_EQ(u32ArgCnt, 0u);
  teardown_account_stack();

  /* ==================== Case 3: 3 Consecutive A->B->A Switch Cycles (0B Leak) ====================
   */
  for (iCycle = 0; iCycle < 3; iCycle++)
  {
    const char *pcDir = (0 == (iCycle % 2)) ? acAcctA : acAcctB;
    ASSERT_EQ(boot_account_stack(pcDir, DM_TRUE), 0);
    bf_acp__mcp_profile_cache_set(10 + iCycle, "proj-cyc", "code");
    (void)bf_acp_probe_agy_compacts("agy", "sess-a");
    bf_acp_switch_quiesce();
    (void)bf_acp_switch_drain_and_cancel(0u);
    teardown_account_stack();
  }

  /* ==================== Case 4: BF-1171 Multi-Grandchild Tree Kill (1, 2, 3, 5 children)
   * ==================== */
  {
    static const int s_aiCounts[4] = {1, 2, 3, 5};
    int iCase = 0;
    for (iCase = 0; iCase < 4; iCase++)
    {
      int iCnt = s_aiCounts[iCase];
      char acParentPidFile[512];
      char acGcPrefix[512];
      char acCntStr[16];
      const char *apcCmd[5];
      bf_proc_spawn_opt_st stSp;
      uint32 hMulti = BF_PROC_H_INVALID;
      int64 i64ParentPid = 0;
      int64 ai64GcPids[8];
      int iG = 0;
      uint64 u64WaitEnd = 0u;

      memset(ai64GcPids, 0, sizeof(ai64GcPids));
      ASSERT_EQ(boot_account_stack(acAcctA, DM_TRUE), 0);
      (void)snprintf(acParentPidFile, sizeof(acParentPidFile), "%s/bf1171_p_%d.pid", pcBaseDir,
                     iCnt);
      (void)snprintf(acGcPrefix, sizeof(acGcPrefix), "%s/bf1171_gc_%d", pcBaseDir, iCnt);
      (void)snprintf(acCntStr, sizeof(acCntStr), "%d", iCnt);
      memset(&stSp, 0, sizeof(stSp));
      apcCmd[0] = "--mock-multi-child";
      apcCmd[1] = acParentPidFile;
      apcCmd[2] = acGcPrefix;
      apcCmd[3] = acCntStr;
      apcCmd[4] = NULL;
      stSp.pcLabel = "acp.bf1171.multitree";
      stSp.pcProgram = pcSelfExe;
      stSp.ppcArgs = apcCmd;
      stSp.u8Kind = BF_PROC_RESIDENT;
      stSp.pfExit = on_dummy_proc_exit;
      ASSERT_EQ(proc_spawn_managed(&stSp, &hMulti), DM_OK);

      i64ParentPid = read_pid_file_wait(acParentPidFile, 5000u);
      ASSERT_TRUE(i64ParentPid > 0);
      ASSERT_EQ(dm_proc_is_alive((int)i64ParentPid), DM_TRUE);
      for (iG = 0; iG < iCnt; iG++)
      {
        char acGcFile[544];
        (void)snprintf(acGcFile, sizeof(acGcFile), "%s_%d.pid", acGcPrefix, iG);
        ai64GcPids[iG] = read_pid_file_wait(acGcFile, 5000u);
        ASSERT_TRUE(ai64GcPids[iG] > 0);
        ASSERT_EQ(dm_proc_is_alive((int)ai64GcPids[iG]), DM_TRUE);
      }

      ASSERT_EQ(proc_kill(hMulti), DM_OK);
      teardown_account_stack();

      /* Wait up to 500ms for launchd/init reap of SIGKILLed setsid grandchildren */
      u64WaitEnd = (uint64)bf_now_mono_ms() + 500u;
      while ((uint64)bf_now_mono_ms() < u64WaitEnd)
      {
        bool_t bAnyAlive = dm_proc_is_alive((int)i64ParentPid);
        for (iG = 0; (iG < iCnt) && (DM_FALSE == bAnyAlive); iG++)
        {
          if (DM_TRUE == dm_proc_is_alive((int)ai64GcPids[iG]))
          {
            bAnyAlive = DM_TRUE;
          }
        }
        if (DM_FALSE == bAnyAlive)
        {
          break;
        }
        dm_sleep(10u);
      }
      ASSERT_EQ(dm_proc_is_alive((int)i64ParentPid), DM_FALSE);
      for (iG = 0; iG < iCnt; iG++)
      {
        ASSERT_EQ(dm_proc_is_alive((int)ai64GcPids[iG]), DM_FALSE);
      }
    }
  }

  printf("ALL BF-836 ACP SWITCH TESTS PASSED (3 cycles + BF-1171 1/2/3/5 tree-kill, 0 orphans)\n");
  return 0;
}

int main(int argc, char **argv)
{
  char acTmp[256];
  char acBaseDir[512];
  size_t uTmpLen = sizeof(acTmp);
  uint8 au8Rand[4];
  int iRc = 0;
  size_t uLeak = 0u;

  if ((argc >= 3) && (0 == strcmp(argv[1], "--mock-grandchild")))
  {
    return run_mock_grandchild(argv[2]);
  }
  if ((argc >= 5) && (0 == strcmp(argv[1], "--mock-multi-child")))
  {
    return run_mock_multi_child(argv[0], argv[2], argv[3], atoi(argv[4]));
  }
  if ((argc >= 4) && (0 == strcmp(argv[1], "--mock-acp-child")))
  {
    return run_mock_acp_child(argv[0], argv[2], argv[3]);
  }

  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  dm_mem_tag_init();
  memset(acTmp, 0, sizeof(acTmp));
  if (0 != dm_os_tmpdir(acTmp, &uTmpLen))
  {
    return 1;
  }
  norm_slashes(acTmp);
  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  (void)snprintf(acBaseDir, sizeof(acBaseDir), "%s/bf836_acp_sw_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  if (DM_OK != dm_fs_mkdir_p(acBaseDir, 0700))
  {
    return 1;
  }

  iRc = run_tests(argv[0], acBaseDir);
  pump_loop(32u);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acBaseDir);
  uLeak = dm_mem_leaked_bytes();
  if ((0 == iRc) && ((0u != uLeak) || (0u != dm_mem_bad_free_count())))
  {
    fprintf(stderr, "[FAIL] leaked=%zu bytes bad_frees=%llu\n", uLeak,
            (unsigned long long)dm_mem_bad_free_count());
    dm_mem_dump();
    return 1;
  }
  if (0 == iRc)
  {
    printf("test_bf836_acp_switch ALL PASSED (leaked=0B)\n");
  }
  return iRc;
}
