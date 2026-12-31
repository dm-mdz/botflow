/**
 ******************************************************************************
 * @file    test_svc_gate.c
 * @brief   M4 审批与安全服务单元测试（覆盖 TC-SVC-014 ~ TC-SVC-018, TC-SVC-032
 *          及 P0-1/P0-3/P0-5/P1-3/P2-1 红队安全回归）。
 ******************************************************************************
 */

#include <dm.h>
#include "../../common/bf_test_vault_helper.h"
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "common/bf_sync_ref_resolver.h"
#include "svc/sec/bf_svc_sec_ext.h"

extern int gate_vault_seal_envelope(dm_in const char *pcTicketID, dm_in const char *pcTargetPubHex,
                                    dm_in const char *pcSecretJson, dm_in size_t uSecretLen,
                                    dm_out char *pcEnvJsonOut, dm_in size_t uEnvCap);
extern bf_sec_vault_backend_et gate_vault_backend_mode(void);
extern int gate_vault_isolated_path(dm_out char *pcOut, dm_in size_t uCap);
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include <dm/json.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ_INT(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,            \
              (long long)_va, #b, (long long)_vb);                                                 \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static void wait_until_done(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void make_temp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8Rand, 0, sizeof(au8Rand));
  ASSERT_EQ_INT(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf_p2d_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

typedef struct db_check_ctx
{
  int iPending;
  int iRc;
  char acTodoID[65];
  char acStatus[32];
  int iVersion;
  int64 i64AuditCount;
  char acLastActorType[32];
  int64 i64GrantCount;
  int64 i64VaultCount;
} db_check_ctx_st;

static int test__inspect_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  db_check_ctx_st *pstC = (db_check_ctx_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;

  if ('\0' != pstC->acTodoID[0])
  {
    if (DM_OK == dm_db_prep(pstDb, "SELECT status, version FROM sec_gate_pending WHERE todo_id=?1;",
                            &pstStmt))
    {
      (void)dm_db_bind_text(pstStmt, 1, pstC->acTodoID, -1);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        const char *pcSt = dm_db_col_text(pstStmt, 0);
        if (NULL != pcSt)
        {
          (void)snprintf(pstC->acStatus, sizeof(pstC->acStatus), "%s", pcSt);
        }
        pstC->iVersion = dm_db_col_int(pstStmt, 1);
      }
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT COUNT(*) FROM sec_audit_log;", &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstC->i64AuditCount = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT actor_type FROM sec_audit_log ORDER BY id DESC LIMIT 1;", &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcAt = dm_db_col_text(pstStmt, 0);
      if (NULL != pcAt)
      {
        (void)snprintf(pstC->acLastActorType, sizeof(pstC->acLastActorType), "%s", pcAt);
      }
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT COUNT(*) FROM sec_grant;", &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstC->i64GrantCount = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT COUNT(*) FROM sec_vault_item;", &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstC->i64VaultCount = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  return DM_OK;
}

static void test__inspect_db_done(dm_in int iRc, dm_io void *pvUser)
{
  db_check_ctx_st *pstC = (db_check_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static void inspect_db(const char *pcTodoID, db_check_ctx_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->iPending = 1;
  if (NULL != pcTodoID)
  {
    (void)snprintf(pstOut->acTodoID, sizeof(pstOut->acTodoID), "%s", pcTodoID);
  }
  ASSERT_EQ_INT(dm_db_submit(test__inspect_db_job, test__inspect_db_done, pstOut), DM_OK);
  wait_until_done(&pstOut->iPending);
  ASSERT_EQ_INT(pstOut->iRc, DM_OK);
}

static void op_done_cb(dm_in int iRc, dm_io void *pvUser)
{
  int *piPair = (int *)pvUser;
  piPair[0] = iRc;
  piPair[1]--;
}

/* ---------- TC-SVC-014 + P0-3: 20 路并发 CAS + 重启恢复待办 + 过期同步 DB ---------- */

typedef struct cas_race_ctx
{
  int iPending;
  int iWinners;
  int iGone;
  int iOtherErr;
} cas_race_ctx_st;

static void cas_race_cb(dm_in int iRc, dm_in const char *pcTodoID, dm_io void *pvUser)
{
  cas_race_ctx_st *pstR = (cas_race_ctx_st *)pvUser;
  (void)pcTodoID;
  if (DM_OK == iRc)
  {
    pstR->iWinners++;
  }
  else if (BF_SEC_E_TODO_GONE == iRc)
  {
    pstR->iGone++;
  }
  else
  {
    pstR->iOtherErr++;
  }
  pstR->iPending--;
}

static void test_tc_svc_014_concurrent_cas_and_restart(void)
{
  char acDir[512];
  char acDb[560];
  char acTodoID[65];
  char acDangerTodo[65];
  char acExpTodo[65];
  bf_svc_sec_hooks_st stHooks;
  bf_sec_todo_req_st stReq;
  bf_sec_todo_cas_ans_st stAns;
  cas_race_ctx_st stRace;
  db_check_ctx_st stChk;
  int i = 0;

  make_temp_dir("gate14", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/gate.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stReq, 0, sizeof(stReq));
  stReq.eKind = BF_SEC_TODO_ACP_PERM;
  stReq.i64ProjID = 10;
  stReq.i64ConvID = 20;
  stReq.i64BotID = 30;
  stReq.i64TurnID = 40;
  stReq.pcTitle = "Allow git status";
  stReq.pcScopePattern = "Run: git status --short";
  stReq.pcOriginDeviceID = "dev_mac";
  ASSERT_EQ_INT(gate_todo_open(&stReq, acTodoID, sizeof(acTodoID)), DM_OK);

  memset(&stRace, 0, sizeof(stRace));
  stRace.iPending = 20;
  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = acTodoID;
  stAns.pcAction = "allow_once";
  stAns.pcNote = "race";
  stAns.bIsHuman = DM_TRUE;
  for (i = 0; i < 20; i++)
  {
    ASSERT_EQ_INT(gate_todo_answer_cas_async(&stAns, cas_race_cb, &stRace), DM_OK);
  }
  wait_until_done(&stRace.iPending);

  ASSERT_EQ_INT(stRace.iWinners, 1);
  ASSERT_EQ_INT(stRace.iGone, 19);
  ASSERT_EQ_INT(stRace.iOtherErr, 0);

  inspect_db(acTodoID, &stChk);
  ASSERT_TRUE(0 == strcmp(stChk.acStatus, "answered"));
  ASSERT_EQ_INT(stChk.iVersion, 2);
  ASSERT_EQ_INT(stChk.i64AuditCount, 1);
  ASSERT_EQ_INT(gate_todo_answer_cas(&stAns), BF_SEC_E_TODO_GONE);

  /* P0-3 + D6: 开一条高危 pending 待办(10min TTL) + 一条 secure_input 待办(5min TTL)并分层过期 */
  stReq.eKind = BF_SEC_TODO_ACP_PERM;
  stReq.pcScopePattern = "Run: /bin/rm -rf /tmp/z";
  ASSERT_EQ_INT(gate_todo_open(&stReq, acDangerTodo, sizeof(acDangerTodo)), DM_OK);

  stReq.eKind = BF_SEC_TODO_SECURE_INPUT;
  stReq.pcScopePattern = "github.com";
  ASSERT_EQ_INT(gate_todo_open(&stReq, acExpTodo, sizeof(acExpTodo)), DM_OK);

  {
    bf_sec_todo_item_st *pastInitTodos =
        (bf_sec_todo_item_st *)dm_calloc_tag(8u, sizeof(*pastInitTodos), DM_MEM_TAG_SCENARIO);
    uint32 u32InitCnt = 0u;
    int64 i64ExpCutoff = 0;
    uint32 u32K = 0u;
    ASSERT_TRUE(NULL != pastInitTodos);
    ASSERT_EQ_INT(gate_todo_list(10, "pending", pastInitTodos, 8u, &u32InitCnt), DM_OK);
    for (u32K = 0u; u32K < u32InitCnt; u32K++)
    {
      if (0 == strcmp(pastInitTodos[u32K].acTodoID, acExpTodo))
      {
        i64ExpCutoff = pastInitTodos[u32K].i64ExpireMs + 1000LL;
        break;
      }
    }
    dm_free_tag(pastInitTodos);
    ASSERT_TRUE(i64ExpCutoff > 0);
    ASSERT_EQ_INT(gate_todo_expire_sweep(i64ExpCutoff), 1);
  }
  inspect_db(acExpTodo, &stChk);
  ASSERT_TRUE(0 == strcmp(stChk.acStatus, "expired"));

  /* 重启 M4 与 DB */
  bf_svc_sec_fini();
  dm_db_close();

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 重启后高危 pending 待办已恢复，allow_always 仍必拦 -202005 */
  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = acDangerTodo;
  stAns.pcAction = "allow_always";
  stAns.bIsHuman = DM_TRUE;
  ASSERT_EQ_INT(gate_todo_answer_cas(&stAns), BF_SEC_E_DANGEROUS_ALWAYS);

  /* 已过期待办重启后不再是 pending，async 答复必被 DB 拒返 -202002 */
  memset(&stRace, 0, sizeof(stRace));
  stRace.iPending = 1;
  stAns.pcTodoID = acExpTodo;
  stAns.pcAction = "submit";
  ASSERT_EQ_INT(gate_todo_answer_cas_async(&stAns, cas_race_cb, &stRace), DM_OK);
  wait_until_done(&stRace.iPending);
  ASSERT_EQ_INT(stRace.iWinners, 0);
  ASSERT_EQ_INT(stRace.iOtherErr, 1); /* BF_SEC_E_TICKET_USED */

  /* 校验 gate_todo_list 按 proj_id / status 过滤与重启恢复 title/detail_json */
  {
    bf_sec_todo_item_st *pastTodos =
        (bf_sec_todo_item_st *)dm_calloc_tag(8u, sizeof(*pastTodos), DM_MEM_TAG_SCENARIO);
    uint32 u32Cnt = 0u;
    ASSERT_TRUE(NULL != pastTodos);
    ASSERT_EQ_INT(gate_todo_list(10, "pending", pastTodos, 8u, &u32Cnt), DM_OK);
    ASSERT_EQ_INT(u32Cnt, 1);
    ASSERT_TRUE(0 == strcmp(pastTodos[0].acTodoID, acDangerTodo));
    ASSERT_TRUE(0 == strcmp(pastTodos[0].acTitle, "Allow git status"));
    ASSERT_TRUE(0 == strcmp(pastTodos[0].acStatus, "pending"));
    ASSERT_EQ_INT(gate_todo_list(999, "pending", pastTodos, 8u, &u32Cnt), DM_OK);
    ASSERT_EQ_INT(u32Cnt, 0);
    ASSERT_EQ_INT(gate_todo_list(0, "all", pastTodos, 8u, &u32Cnt), DM_OK);
    ASSERT_EQ_INT(u32Cnt, 1);
    /* D6：通用待办超过 10 min TTL 也必须自动过期 */
    ASSERT_TRUE(pastTodos[0].i64ExpireMs > pastTodos[0].i64CreatedMs);
    ASSERT_EQ_INT(gate_todo_expire_sweep(pastTodos[0].i64ExpireMs + 1000LL), 1);
    dm_free_tag(pastTodos);
    inspect_db(acDangerTodo, &stChk);
    ASSERT_TRUE(0 == strcmp(stChk.acStatus, "expired"));
  }

  bf_svc_sec_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-SVC-014 concurrent_cas_answer + P0-3 restart/expire\n");
}

/* ---------- TC-SVC-015 + P0-1 + P2-1: 23 项高危 + 红队绕过 + 词边界 ---------- */

static void test_tc_svc_015_dangerous_blacklist(void)
{
  static const char *const s_apcDangerCases[] = {
      "Run command: /bin/rm -rf /tmp/x", "rmdir /tmp/y", "DEL C:\\temp\\a.txt", "erase a.tmp",
      "Run command: /usr/bin/SUDO rm -rf /tmp/x", "su root", "chmod 777 /etc/hosts",
      "chown root /tmp/a", "dd if=/dev/zero of=/dev/null", "mkfs /dev/sdb", "FORMAT C:", "diskpart",
      "shutdown -h now", "reboot", "poweroff", "kill -9 123", "killall node",
      "C:\\Windows\\System32\\taskkill.exe /F", "reg delete HKCU\\Test", "netsh advfirewall reset",
      "bcdedit /set safeboot", "Remove-Item -Recurse C:\\tmp", "Clear-Disk -Number 1",
      "git status && whoami", "ls | grep secret", "echo a; id", "echo $(whoami)", "echo `whoami`",
      /* P0-1 红队绕过用例 */
      "echo ok > /etc/passwd", "cat < /etc/shadow", "echo ok\nrm -rf /", "echo ok\rrm -rf /",
      "sleep 1 & whoami", "echo ${PATH}", "Run: Bash: Run command: sudo ls", "r\"\"m -rf /tmp/a",
      "'r''m' -rf /tmp/a", "r\\m -rf /tmp/a", "\"/Program Files/tool/rm.exe\" /f",
      "FOO=1 rm -rf /tmp/a", "PATH=/evil git status", "git 'unclosed"};
  char acDir[512];
  char acDb[560];
  char acLongInject[400];
  char acLongPath[400];
  bf_svc_sec_hooks_st stHooks;
  bf_sec_scope_norm_st stNorm;
  bf_sec_todo_req_st stReq;
  bf_sec_todo_cas_ans_st stAns;
  char acTodoID[65];
  db_check_ctx_st stChk;
  size_t uI = 0u;

  make_temp_dir("gate15", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/gate.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  for (uI = 0u; uI < ARRAY_SIZE(s_apcDangerCases); uI++)
  {
    ASSERT_TRUE(DM_TRUE == gate_scope_normalize(s_apcDangerCases[uI], &stNorm));
    ASSERT_TRUE(DM_TRUE == stNorm.bDangerous);
    ASSERT_TRUE(NULL == strchr(stNorm.acPattern, '*'));

    memset(&stReq, 0, sizeof(stReq));
    stReq.eKind = BF_SEC_TODO_ACP_PERM;
    stReq.i64ProjID = 1;
    stReq.i64BotID = 2;
    stReq.pcScopePattern = s_apcDangerCases[uI];
    ASSERT_EQ_INT(gate_todo_open(&stReq, acTodoID, sizeof(acTodoID)), DM_OK);

    memset(&stAns, 0, sizeof(stAns));
    stAns.pcTodoID = acTodoID;
    stAns.pcAction = "allow_always";
    stAns.bIsHuman = DM_TRUE;
    ASSERT_EQ_INT(gate_todo_answer_cas(&stAns), BF_SEC_E_DANGEROUS_ALWAYS);
    ASSERT_TRUE(DM_FALSE == gate_grant_match(1, 2, s_apcDangerCases[uI]));
  }

  /* P0-1: > 255B 截断注入与超长路径末尾 rm 均必拦 */
  memset(acLongInject, 'a', 300u);
  memcpy(acLongInject, "echo ", 5u);
  (void)snprintf(acLongInject + 300u, sizeof(acLongInject) - 300u, " ; rm -rf /");
  ASSERT_TRUE(DM_TRUE == gate_scope_normalize(acLongInject, &stNorm));
  ASSERT_TRUE(DM_TRUE == stNorm.bDangerous);

  memset(acLongPath, 'x', 300u);
  acLongPath[0] = '/';
  acLongPath[100] = '/';
  acLongPath[200] = '/';
  (void)snprintf(acLongPath + 300u, sizeof(acLongPath) - 300u, "/rm -rf /tmp/x");
  ASSERT_TRUE(DM_TRUE == gate_scope_normalize(acLongPath, &stNorm));
  ASSERT_TRUE(DM_TRUE == stNorm.bDangerous);
  ASSERT_TRUE(0 == strcmp(stNorm.acTool, "rm"));

  inspect_db(NULL, &stChk);
  ASSERT_EQ_INT(stChk.i64GrantCount, 0);

  /* 普通安全命令 + P2-1 词边界：git log* 匹配 git log --oneline，拒放 git login */
  ASSERT_TRUE(DM_TRUE == gate_scope_normalize("Run: git log --oneline", &stNorm));
  ASSERT_TRUE(DM_FALSE == stNorm.bDangerous);
  ASSERT_TRUE(0 == strcmp(stNorm.acTool, "git"));
  ASSERT_TRUE(0 == strcmp(stNorm.acPattern, "git log*"));

  memset(&stReq, 0, sizeof(stReq));
  stReq.eKind = BF_SEC_TODO_ACP_PERM;
  stReq.i64ProjID = 1;
  stReq.i64BotID = 2;
  stReq.pcScopePattern = "Run: git log --oneline";
  ASSERT_EQ_INT(gate_todo_open(&stReq, acTodoID, sizeof(acTodoID)), DM_OK);

  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = acTodoID;
  stAns.pcAction = "allow_always";
  stAns.bIsHuman = DM_TRUE;
  ASSERT_EQ_INT(gate_todo_answer_cas(&stAns), DM_OK);
  /* 等 DB CAS 确认后才更新缓存（P1-3） */
  inspect_db(acTodoID, &stChk);
  ASSERT_EQ_INT(stChk.i64GrantCount, 1);

  ASSERT_TRUE(DM_TRUE == gate_grant_match(1, 2, "Run: git log -n 5"));
  ASSERT_TRUE(DM_FALSE == gate_grant_match(1, 2, "Run: git login --token abc"));

  bf_svc_sec_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-SVC-015 23_dangerous_blacklist + P0-1/P2-1 bypass & boundary\n");
}

/* ---------- TC-SVC-016: 代审批 DELEGATE_NO_ALWAYS ---------- */

static void test_tc_svc_016_delegate_no_always(void)
{
  char acDir[512];
  char acDb[560];
  bf_svc_sec_hooks_st stHooks;
  bf_sec_todo_req_st stReq;
  bf_sec_todo_cas_ans_st stAns;
  char acTodoID[65];
  db_check_ctx_st stChk;
  int aiPair[2] = {0, 1};

  make_temp_dir("gate16", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/gate.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ_INT(gate_delegate_set(
                    5, 99, BF_SEC_DELEGATE_ACP | BF_SEC_DELEGATE_MCP | BF_SEC_DELEGATE_NO_ALWAYS,
                    DM_TRUE, op_done_cb, aiPair),
                DM_OK);
  wait_until_done(&aiPair[1]);
  ASSERT_EQ_INT(aiPair[0], DM_OK);

  memset(&stReq, 0, sizeof(stReq));
  stReq.eKind = BF_SEC_TODO_ACP_PERM;
  stReq.i64ProjID = 5;
  stReq.i64BotID = 7;
  stReq.pcScopePattern = "Run: git diff";
  ASSERT_EQ_INT(gate_todo_open(&stReq, acTodoID, sizeof(acTodoID)), DM_OK);

  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = acTodoID;
  stAns.pcAction = "allow_always";
  stAns.bIsHuman = DM_FALSE;
  stAns.i64ActorBotID = 99;
  ASSERT_EQ_INT(gate_todo_answer_cas(&stAns), BF_SEC_E_DANGEROUS_ALWAYS);

  stAns.pcAction = "allow_once";
  ASSERT_EQ_INT(gate_todo_answer_cas(&stAns), DM_OK);

  inspect_db(acTodoID, &stChk);
  ASSERT_TRUE(0 == strcmp(stChk.acStatus, "answered"));
  ASSERT_TRUE(0 == strcmp(stChk.acLastActorType, "delegate_bot"));

  bf_svc_sec_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-SVC-016 delegate_no_always\n");
}

static bool_t file_contains_bytes(const char *pcPath, const char *pcNeedle)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uNeedleLen = strlen(pcNeedle);
  size_t uI = 0u;
  bool_t bFound = DM_FALSE;

  if (DM_OK != dm_fs_read_file(pcPath, 0u, &pcBuf, &uLen))
  {
    return DM_FALSE;
  }
  if ((uLen >= uNeedleLen) && (uNeedleLen > 0u))
  {
    for (uI = 0u; uI <= (uLen - uNeedleLen); uI++)
    {
      if (0 == memcmp(pcBuf + uI, pcNeedle, uNeedleLen))
      {
        bFound = DM_TRUE;
        break;
      }
    }
  }
  dm_free(pcBuf);
  return bFound;
}

/* ---------- TC-SVC-017 + P0-5: 0x04 擦零 + X25519 + 重启恢复 isolated_secrets 不丢密 ---------- */

static void test_tc_svc_017_sensitive_and_x25519(void)
{
  char acDir[512];
  char acDb[560];
  char acWal[568];
  char acIso[560];
  bf_svc_sec_hooks_st stHooks;
  bf_sec_ticket_out_st stTicket;
  char acEnvJson[2048];
  char acRefID1[65];
  char acRefID2[65];
  char acFetched[256];
  size_t uFetchedLen = 0u;
  uint8 au8PlainBad[64];
  uint8 au8EnvBuf[2048];
  size_t uEnvLen = 0u;
  size_t uI = 0u;
  db_check_ctx_st stChk;
  const char *pcSecret1 = "{\"secret\":\"TopSecret#9981\",\"scope\":\"github.com\",\"username\":"
                          "\"alice\",\"note\":\"ci\"}";
  const char *pcSecret2 =
      "{\"secret\":\"SecondSecret#42\",\"scope\":\"gitlab.com\",\"username\":\"bob\"}";

  /* P0-5: 未初始化前调用保险箱接口必须安全返 DM_LINK_ERR_STATE（零未初始化锁 UB） */
  ASSERT_EQ_INT(gate_ticket_issue(1, 2, "x", 1000LL, &stTicket), DM_LINK_ERR_STATE);
  ASSERT_EQ_INT(gate_vault_delete("vault_x"), DM_LINK_ERR_STATE);

  make_temp_dir("gate17", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/gate.db", acDir);
  (void)snprintf(acWal, sizeof(acWal), "%s/gate.db-wal", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  bf_svc_sec_set_local_device_id("dev_bf1020_owner");
  ASSERT_EQ_INT(bf_test_vault_unlock(acDir), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* ① 缺 0x04 先擦零入站缓冲再返 -202004 */
  memset(au8PlainBad, 0, sizeof(au8PlainBad));
  memcpy(au8PlainBad, "TopSecret#9981", 14u);
  ASSERT_EQ_INT(
      gate_vault_submit_frame(0u, au8PlainBad, 14u, 1000000LL, acRefID1, sizeof(acRefID1)),
      BF_SEC_E_SENSITIVE_REQUIRED);
  for (uI = 0u; uI < 14u; uI++)
  {
    ASSERT_EQ_INT(au8PlainBad[uI], 0);
  }

  /* ② X25519 信封提交第 1 条口令 */
  ASSERT_EQ_INT(gate_ticket_issue(1, 2, "github.com", 1000000LL, &stTicket), DM_OK);
  ASSERT_EQ_INT(gate_vault_seal_envelope(stTicket.acTicketID, stTicket.acTargetPubHex, pcSecret1,
                                         strlen(pcSecret1), acEnvJson, sizeof(acEnvJson)),
                DM_OK);
  ASSERT_TRUE(NULL == strstr(acEnvJson, "TopSecret#9981"));

  uEnvLen = strlen(acEnvJson);
  memcpy(au8EnvBuf, acEnvJson, uEnvLen);
  ASSERT_EQ_INT(gate_vault_submit_frame(DM_FRAME_F_SENSITIVE, au8EnvBuf, uEnvLen, 1000500LL,
                                        acRefID1, sizeof(acRefID1)),
                DM_OK);
  for (uI = 0u; uI < uEnvLen; uI++)
  {
    ASSERT_EQ_INT(au8EnvBuf[uI], 0);
  }

  /* ③ 二次复用 ticket_id 必返 -202002 */
  memcpy(au8EnvBuf, acEnvJson, uEnvLen);
  ASSERT_EQ_INT(gate_vault_submit_frame(DM_FRAME_F_SENSITIVE, au8EnvBuf, uEnvLen, 1000600LL,
                                        acRefID1, sizeof(acRefID1)),
                BF_SEC_E_TICKET_USED);

  /* ④ 重启 M4 + DB：验证 isolated_secrets 自动解密恢复第 1 条，写入第 2 条不清空第 1 条（P0-5） */
  inspect_db(NULL, &stChk);
  ASSERT_EQ_INT(stChk.i64VaultCount, 1);
  ASSERT_EQ_INT(gate_vault_isolated_path(acIso, sizeof(acIso)), DM_OK);
  bf_svc_sec_fini();
  dm_db_close();

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ_INT(gate_vault_fetch_for_fill(acRefID1, acFetched, sizeof(acFetched), &uFetchedLen),
                DM_OK);
  ASSERT_EQ_INT(uFetchedLen, 14);
  ASSERT_TRUE(0 == strcmp(acFetched, "TopSecret#9981"));
  dm_crypto_zero(acFetched, sizeof(acFetched));

  /* 重启后再写入第 2 条，确认第 1 条仍在 */
  memcpy(au8EnvBuf, pcSecret2, strlen(pcSecret2));
  ASSERT_EQ_INT(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8EnvBuf, strlen(pcSecret2),
                                        acRefID2, sizeof(acRefID2)),
                DM_OK);
  ASSERT_EQ_INT(gate_vault_fetch_for_fill(acRefID1, acFetched, sizeof(acFetched), &uFetchedLen),
                DM_OK);
  ASSERT_TRUE(0 == strcmp(acFetched, "TopSecret#9981"));
  dm_crypto_zero(acFetched, sizeof(acFetched));

  /* ⑤ 全盘扫描 DB / WAL / isolated_secrets 零明文残留 */
  ASSERT_TRUE(DM_FALSE == file_contains_bytes(acDb, "TopSecret#9981"));
  ASSERT_TRUE(DM_FALSE == file_contains_bytes(acWal, "TopSecret#9981"));
  ASSERT_TRUE(DM_FALSE == file_contains_bytes(acIso, "TopSecret#9981"));

  /* ⑥ 损坏 isolated_secrets 时初始化必须报错并拒绝覆盖 */
  bf_svc_sec_fini();
  dm_db_close();
  ASSERT_EQ_INT(dm_fs_write_atomic(acIso, "CORRUPTED_VAULT_DATA", 20u, 0600), DM_OK);
  ASSERT_TRUE(DM_OK != bf_svc_sec_init(&stHooks));
  ASSERT_TRUE(DM_TRUE == file_contains_bytes(acIso, "CORRUPTED_VAULT_DATA"));
  bf_test_vault_fini();

  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-SVC-017 sensitive_0x04 + X25519 + P0-5 restart/corrupt guard\n");
}

/* ---------- TC-SVC-018 & TC-SVC-032: 令牌常时间校验、5min 过期与 HOST/ISOLATED 持久化 ----------
 */

static void test_tc_svc_018_and_032_token_and_backend(void)
{
  char acDir[512];
  char acIso[560];
  bf_svc_sec_hooks_st stHooks;
  char acTok[BF_SEC_TOKEN_LEN + 1u];
  char acBadTok[BF_SEC_TOKEN_LEN + 1u];
  bf_sec_token_info_st stInfo;
  bf_sec_ticket_out_st stTicket;
  char acEnvJson[2048];
  uint8 au8EnvBuf[2048];
  char acRefID[65];
  char acFetched[128];
  size_t uLen = 0u;
  const char *pcHostPayload = "{\"secret\":\"HostRestart#88\",\"scope\":\"host.test\"}";

  make_temp_dir("gate18", acDir, sizeof(acDir));

  /* HOST 模式写入 -> 重启后仍可解密恢复（P0-5） */
  (void)dm_os_unsetenv("BOTFLOW_NO_NMH_POINTER");
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  stHooks.bIsolatedSecrets = DM_FALSE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  bf_svc_sec_set_local_device_id("dev_bf1020_owner");
  ASSERT_EQ_INT(bf_test_vault_unlock(acDir), DM_OK);
  ASSERT_EQ_INT(gate_vault_backend_mode(), BF_SEC_VAULT_BACKEND_HOST);
  memcpy(au8EnvBuf, pcHostPayload, strlen(pcHostPayload));
  ASSERT_EQ_INT(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8EnvBuf, strlen(pcHostPayload),
                                        acRefID, sizeof(acRefID)),
                DM_OK);
  bf_svc_sec_fini();

  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  ASSERT_EQ_INT(gate_vault_fetch_for_fill(acRefID, acFetched, sizeof(acFetched), &uLen), DM_OK);
  ASSERT_TRUE(0 == strcmp(acFetched, "HostRestart#88"));
  dm_crypto_zero(acFetched, sizeof(acFetched));
  bf_svc_sec_fini();

  /* TC-SVC-032: 设 BOTFLOW_NO_NMH_POINTER=1 -> 自动切 ISOLATED 模式 */
  ASSERT_EQ_INT(dm_os_setenv("BOTFLOW_NO_NMH_POINTER", "1"), 0);
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  ASSERT_EQ_INT(gate_vault_backend_mode(), BF_SEC_VAULT_BACKEND_ISOLATED);
  ASSERT_EQ_INT(gate_vault_isolated_path(acIso, sizeof(acIso)), DM_OK);
  ASSERT_TRUE(NULL != strstr(acIso, "vault.bfvs"));

  /* TC-SVC-018: 签发/校验/篡改末位/撤销 Bot 内存令牌 */
  ASSERT_EQ_INT(gate_token_issue(42, 77, acTok, sizeof(acTok)), DM_OK);
  ASSERT_EQ_INT(strlen(acTok), BF_SEC_TOKEN_LEN);
  ASSERT_EQ_INT(gate_token_verify(acTok, &stInfo), DM_OK);
  ASSERT_EQ_INT(stInfo.i64ProjID, 42);
  ASSERT_EQ_INT(stInfo.i64BotID, 77);

  memcpy(acBadTok, acTok, sizeof(acTok));
  acBadTok[BF_SEC_TOKEN_LEN - 1u] = ('a' == acBadTok[BF_SEC_TOKEN_LEN - 1u]) ? 'b' : 'a';
  ASSERT_EQ_INT(gate_token_verify(acBadTok, &stInfo), BF_SEC_E_BAD_TOKEN);

  ASSERT_EQ_INT(gate_token_revoke(acTok), DM_OK);
  /* BF-530: 60s 宽限期内（+10s / +59s）旧令牌继续放行，+61s 超期擦零返 BAD_TOKEN */
  {
    extern void gate_token_set_clock_offset_ms(dm_in int64 i64OffsetMs);
    char acNewTok[BF_SEC_TOKEN_LEN + 1u];

    ASSERT_EQ_INT(gate_token_issue(42, 77, acNewTok, sizeof(acNewTok)), DM_OK);
    gate_token_set_clock_offset_ms(10000LL);
    ASSERT_EQ_INT(gate_token_verify(acTok, &stInfo), DM_OK);
    ASSERT_EQ_INT(gate_token_verify(acNewTok, &stInfo), DM_OK);
    gate_token_set_clock_offset_ms(59000LL);
    ASSERT_EQ_INT(gate_token_verify(acTok, &stInfo), DM_OK);
    ASSERT_EQ_INT(gate_token_verify(acNewTok, &stInfo), DM_OK);
    gate_token_set_clock_offset_ms(61000LL);
    ASSERT_EQ_INT(gate_token_verify(acTok, &stInfo), BF_SEC_E_BAD_TOKEN);
    ASSERT_EQ_INT(gate_token_verify(acNewTok, &stInfo), DM_OK);
    gate_token_set_clock_offset_ms(0LL);
  }

  /* TC-SVC-018: 超过 300s 过期票据提交返 -202002 */
  ASSERT_EQ_INT(gate_ticket_issue(1, 2, "expired.test", 1000000LL, &stTicket), DM_OK);
  ASSERT_EQ_INT(gate_vault_seal_envelope(stTicket.acTicketID, stTicket.acTargetPubHex,
                                         "{\"secret\":\"abc\"}", 16u, acEnvJson, sizeof(acEnvJson)),
                DM_OK);
  memcpy(au8EnvBuf, acEnvJson, strlen(acEnvJson));
  ASSERT_EQ_INT(gate_vault_submit_frame(DM_FRAME_F_SENSITIVE, au8EnvBuf, strlen(acEnvJson),
                                        1000000LL + BF_SEC_TICKET_TTL_MS + 1LL, acRefID,
                                        sizeof(acRefID)),
                BF_SEC_E_TICKET_USED);

  bf_svc_sec_fini();
  bf_test_vault_fini();
  (void)dm_os_unsetenv("BOTFLOW_NO_NMH_POINTER");
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-SVC-018 & TC-SVC-032 bot_token_const_eq + vault_backend_switch\n");
}

typedef struct bf364_sec_dig_ctx
{
  int iPending;
  int iRc;
  char acTodoID[65];
  bool_t bFoundInJson;
  uint32 u32LiveCount;
} bf364_sec_dig_ctx_st;

static int test__bf364_sec_dig_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf364_sec_dig_ctx_st *pstC = (bf364_sec_dig_ctx_st *)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("sec_gate_pending");
  bf_sync_digest_st stDig;
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  uint32 u32I = 0u;

  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfDigest))
  {
    return DM_NOT_FOUND;
  }
  memset(&stDig, 0, sizeof(stDig));
  if (DM_OK != pstEnt->stReg.pfDigest(pstDb, &stDig, pstEnt->stReg.pvCtx))
  {
    return DM_IO;
  }
  pstC->u32LiveCount = stDig.u32LiveCount;
  if (NULL == stDig.pcLiveUidsJson)
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read(stDig.pcLiveUidsJson, strlen(stDig.pcLiveUidsJson), 65536u, &iErr);
  dm_free_tag(stDig.pcLiveUidsJson);
  if (NULL == pstDoc)
  {
    return DM_JSON_SYNTAX;
  }
  pstR = dm_json_doc_root(pstDoc);
  for (u32I = 0u; u32I < 64u; u32I++)
  {
    char acPtr[32];
    const char *pcU = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/%u", (unsigned)u32I);
    pcU = dm_json_str(pstR, acPtr, NULL);
    if (NULL == pcU)
    {
      break;
    }
    if (0 == strcmp(pcU, pstC->acTodoID))
    {
      pstC->bFoundInJson = DM_TRUE;
    }
  }
  dm_json_doc_free(pstDoc);
  return DM_OK;
}

static void test__bf364_sec_dig_done(dm_in int iRc, dm_io void *pvUser)
{
  bf364_sec_dig_ctx_st *pstC = (bf364_sec_dig_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static void test_bf364_sec_sync_digest_live_uids(void)
{
  char acDir[320];
  char acDbPath[384];
  bf_svc_sec_hooks_st stHooks;
  bf_sec_todo_req_st stReq;
  bf364_sec_dig_ctx_st stDigCtx;
  char acTodoID[65];

  make_temp_dir("sec_dig364", acDir, sizeof(acDir));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stReq, 0, sizeof(stReq));
  stReq.eKind = BF_SEC_TODO_ACP_PERM;
  stReq.i64ProjID = 10;
  stReq.i64ConvID = 20;
  stReq.i64BotID = 30;
  stReq.i64TurnID = 40;
  stReq.pcTitle = "BF-364 Digest Check";
  stReq.pcScopePattern = "Run: ls -la";
  stReq.pcOptionsJson = "[]";
  stReq.pcOriginDeviceID = "dev_bf364";
  acTodoID[0] = '\0';
  ASSERT_EQ_INT(gate_todo_open(&stReq, acTodoID, sizeof(acTodoID)), DM_OK);
  ASSERT_TRUE('\0' != acTodoID[0]);

  memset(&stDigCtx, 0, sizeof(stDigCtx));
  stDigCtx.iPending = 1;
  (void)snprintf(stDigCtx.acTodoID, sizeof(stDigCtx.acTodoID), "%s", acTodoID);
  ASSERT_EQ_INT(dm_db_submit(test__bf364_sec_dig_db_job, test__bf364_sec_dig_done, &stDigCtx),
                DM_OK);
  wait_until_done(&stDigCtx.iPending);
  ASSERT_EQ_INT(stDigCtx.iRc, DM_OK);
  ASSERT_TRUE(stDigCtx.u32LiveCount >= 1u);
  ASSERT_TRUE(DM_TRUE == stDigCtx.bFoundInJson);

  bf_svc_sec_fini();
  bf_svc_sync_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] BF-364 sec_sync__dig_db populates valid pcLiveUidsJson\n");
}

typedef struct bf402_reply_rec
{
  uint32 u32Count;
  uint32 u32LastLinkID;
  char acLastTodoID[65];
  char acLastAction[32];
  char acLastAnswer[256];
} bf402_reply_rec_st;

static void on_bf402_todo_reply(dm_in uint32 u32ReplyLinkID, dm_in const char *pcTodoID,
                                dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                                dm_io void *pvUser)
{
  bf402_reply_rec_st *pstR = (bf402_reply_rec_st *)pvUser;
  if (NULL == pstR)
  {
    return;
  }
  pstR->u32Count++;
  pstR->u32LastLinkID = u32ReplyLinkID;
  (void)snprintf(pstR->acLastTodoID, sizeof(pstR->acLastTodoID), "%s",
                 (NULL != pcTodoID) ? pcTodoID : "");
  (void)snprintf(pstR->acLastAction, sizeof(pstR->acLastAction), "%s",
                 (NULL != pcAction) ? pcAction : "");
  (void)snprintf(pstR->acLastAnswer, sizeof(pstR->acLastAnswer), "%s",
                 (NULL != pcAnswerJson) ? pcAnswerJson : "");
}

static int bf402_noop_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pstDb;
  (void)pvUser;
  return DM_OK;
}

static void bf402_noop_db_done(dm_in int iRc, dm_io void *pvUser)
{
  int *piPending = (int *)pvUser;
  (void)iRc;
  if (NULL != piPending)
  {
    (*piPending)--;
  }
}

static void bf402_drain_db(void)
{
  int iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf402_noop_db_job, bf402_noop_db_done, &iPending), DM_OK);
  wait_until_done(&iPending);
}

static void test_bf402_open_kind_and_unified_lifecycle(void)
{
  char acDir[256];
  char acDb[320];
  bf_svc_sec_hooks_st stHooks;
  bf402_reply_rec_st stRec;
  bf_sec_todo_req_st stReq;
  bf_sec_todo_item_st *pastItems =
      (bf_sec_todo_item_st *)dm_calloc_tag(16u, sizeof(*pastItems), DM_MEM_TAG_SCENARIO);
  bf_sec_todo_cas_ans_st stAns;
  char acTakeoverID[65];
  char acSecretID[65];
  char acCustomID[65];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bSawCustom = DM_FALSE;
  bool_t bSawTakeover = DM_FALSE;
  bool_t bSawSecret = DM_FALSE;

  make_temp_dir("bf402_gate", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  stHooks.pfTodoReply = on_bf402_todo_reply;
  stHooks.pvUser = &stRec;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. 创建 takeover / secure_input / 开放自定义 kind="captcha_verify" */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKindStr = "takeover";
  stReq.i64ProjID = 42;
  stReq.i64ConvID = 100;
  stReq.i64BotID = 7;
  stReq.u32ReplyLinkID = BF_SEC_REPLY_LINK_MCP_INTERACTION;
  stReq.pcTitle = "接管远程电脑";
  stReq.pcOptionsJson = "{\"display_mode\":\"inline_card\",\"device_id\":\"win11-node\"}";
  stReq.pcOriginDeviceID = "win11-node";
  ASSERT_EQ_INT(gate_todo_open(&stReq, acTakeoverID, sizeof(acTakeoverID)), DM_OK);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKindStr = "secure_input";
  stReq.i64ProjID = 42;
  stReq.i64BotID = 7;
  stReq.u32ReplyLinkID = BF_SEC_REPLY_LINK_MCP_INTERACTION;
  stReq.pcTitle = "输入企业登录密码";
  stReq.pcOptionsJson = "{\"display_mode\":\"modal\",\"ticket_id\":\"tk_1\"}";
  ASSERT_EQ_INT(gate_todo_open(&stReq, acSecretID, sizeof(acSecretID)), DM_OK);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKindStr = "captcha_verify";
  stReq.i64ProjID = 42;
  stReq.i64BotID = 7;
  stReq.u32ReplyLinkID = BF_SEC_REPLY_LINK_MCP_INTERACTION;
  stReq.pcTitle = "请完成图形验证码";
  stReq.pcOptionsJson = "{\"display_mode\":\"modal\",\"payload_json\":\"{\\\"step\\\":1}\"}";
  ASSERT_EQ_INT(gate_todo_open(&stReq, acCustomID, sizeof(acCustomID)), DM_OK);

  bf402_drain_db();

  /* 2. 验证 gate_todo_list 精确保留所有开放字符串 kind */
  ASSERT_TRUE(NULL != pastItems);
  ASSERT_EQ_INT(gate_todo_list(42, "pending", pastItems, 16u, &u32Cnt), DM_OK);
  ASSERT_EQ_INT(u32Cnt, 3u);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(pastItems[u32I].acTodoID, acTakeoverID))
    {
      ASSERT_TRUE(0 == strcmp(pastItems[u32I].acKind, "takeover"));
      bSawTakeover = DM_TRUE;
    }
    else if (0 == strcmp(pastItems[u32I].acTodoID, acSecretID))
    {
      ASSERT_TRUE(0 == strcmp(pastItems[u32I].acKind, "secure_input"));
      bSawSecret = DM_TRUE;
    }
    else if (0 == strcmp(pastItems[u32I].acTodoID, acCustomID))
    {
      ASSERT_TRUE(0 == strcmp(pastItems[u32I].acKind, "captcha_verify"));
      bSawCustom = DM_TRUE;
    }
  }
  ASSERT_TRUE(DM_TRUE == bSawTakeover);
  ASSERT_TRUE(DM_TRUE == bSawSecret);
  ASSERT_TRUE(DM_TRUE == bSawCustom);

  /* 3. 验证重启 DB 恢复保留开放自定义 kind="captcha_verify" */
  bf_svc_sec_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);
  ASSERT_EQ_INT(gate_todo_list(42, "pending", pastItems, 16u, &u32Cnt), DM_OK);
  ASSERT_EQ_INT(u32Cnt, 3u);
  bSawCustom = DM_FALSE;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(pastItems[u32I].acTodoID, acCustomID))
    {
      ASSERT_TRUE(0 == strcmp(pastItems[u32I].acKind, "captcha_verify"));
      bSawCustom = DM_TRUE;
    }
  }
  ASSERT_TRUE(DM_TRUE == bSawCustom);

  /* 4. 验证 CAS 回执与取消清理闭环 */
  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = acTakeoverID;
  stAns.pcAction = "hand_back";
  stAns.pcAnswerJson = "{\"done\":true}";
  stAns.bIsHuman = DM_TRUE;
  ASSERT_EQ_INT(gate_todo_answer_cas(&stAns), DM_OK);
  bf402_drain_db();
  ASSERT_EQ_INT(stRec.u32Count, 1u);
  ASSERT_TRUE(0 == strcmp(stRec.acLastTodoID, acTakeoverID));
  ASSERT_TRUE(0 == strcmp(stRec.acLastAction, "hand_back"));

  ASSERT_EQ_INT(gate_todo_cancel(acCustomID, "user_abort"), DM_OK);
  ASSERT_EQ_INT(gate_todo_cancel(acSecretID, "cleanup"), DM_OK);
  bf402_drain_db();
  ASSERT_EQ_INT(gate_todo_list(42, "pending", pastItems, 16u, &u32Cnt), DM_OK);
  ASSERT_EQ_INT(u32Cnt, 0u);
  dm_free_tag(pastItems);

  bf_svc_sec_fini();
  bf_svc_sync_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] BF-402 open kind (takeover/secure_input/custom) + restart + CAS + cancel\n");
}

typedef struct p1_w5_large_reply_rec
{
  uint32 u32Count;
  char *pcAnswerJson;
} p1_w5_large_reply_rec_st;

static void on_p1_w5_large_todo_reply(dm_in uint32 u32ReplyLinkID, dm_in const char *pcTodoID,
                                      dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                                      dm_io void *pvUser)
{
  p1_w5_large_reply_rec_st *pstR = (p1_w5_large_reply_rec_st *)pvUser;
  size_t uLen = 0u;

  (void)u32ReplyLinkID;
  (void)pcTodoID;
  (void)pcAction;
  if ((NULL == pstR) || (NULL == pcAnswerJson))
  {
    return;
  }
  pstR->u32Count++;
  if (NULL != pstR->pcAnswerJson)
  {
    dm_free_tag(pstR->pcAnswerJson);
    pstR->pcAnswerJson = NULL;
  }
  uLen = strlen(pcAnswerJson);
  pstR->pcAnswerJson = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL != pstR->pcAnswerJson)
  {
    memcpy(pstR->pcAnswerJson, pcAnswerJson, uLen + 1u);
  }
}

static void test_p1_w5_large_payload_and_answer_16k(void)
{
  char acDir[256];
  char acDb[320];
  bf_svc_sec_hooks_st stHooks;
  p1_w5_large_reply_rec_st stRec;
  bf_sec_todo_req_st stReq;
  bf_sec_todo_cas_ans_st stAns;
  bf_sec_todo_item_st *pastItems = NULL;
  char *pcOptJson = NULL;
  char *pcAnsJson = NULL;
  char acTodoID[65];
  size_t uOff = 0u;
  uint32 u32G = 0u;
  uint32 u32Cnt = 0u;
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;

  make_temp_dir("p1w5_16k", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);

  pastItems = (bf_sec_todo_item_st *)dm_calloc_tag(8u, sizeof(*pastItems), DM_MEM_TAG_SCENARIO);
  pcOptJson = (char *)dm_calloc_tag(16384u, 1u, DM_MEM_TAG_SCENARIO);
  pcAnsJson = (char *)dm_calloc_tag(16384u, 1u, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE((NULL != pastItems) && (NULL != pcOptJson) && (NULL != pcAnsJson));

  /* 构造 >= 2.5 KiB 真实中文多分组 review_checklist 载荷 */
  uOff = (size_t)snprintf(
      pcOptJson, 16384u,
      "{\"display_mode\":\"inline_card\",\"payload\":{\"kind\":"
      "\"review_checklist\",\"summary\":\"W5 封版跨端总检评审清单\",\"sections\":[");
  for (u32G = 0u; u32G < 8u; u32G++)
  {
    uOff += (size_t)snprintf(
        pcOptJson + uOff, 16384u - uOff,
        "%s{\"title\":\"第%u组：安全与架构门禁核验\",\"items\":["
        "{\"id\":\"s%u_1\",\"title\":\"核验 C11 核心 0 警告与 0 "
        "泄漏\",\"detail\":\"确认所有新增路径通过 -Wall -Wextra -Werror 且 SLUB 泄漏为 0\"},"
        "{\"id\":\"s%u_2\",\"title\":\"核验多分组评审载荷无 512B "
        "截断\",\"detail\":\"确保中文描述、分组标题与自定义批注全链路完整送达前端卡片\"}]}",
        (u32G > 0u) ? "," : "", (unsigned)(u32G + 1u), (unsigned)(u32G + 1u),
        (unsigned)(u32G + 1u));
  }
  uOff += (size_t)snprintf(pcOptJson + uOff, 16384u - uOff,
                           "],\"tail_marker\":\"TAIL_OK_REVIEW_2K\"}}");
  ASSERT_TRUE(uOff >= 2400u);

  /* 构造 >= 2.5 KiB 带逐项中文批注的 answer_json 回执 */
  uOff = (size_t)snprintf(pcAnsJson, 16384u,
                          "{\"kind\":\"review_checklist\",\"decision\":\"changes_requested\","
                          "\"items\":[");
  for (u32G = 0u; u32G < 16u; u32G++)
  {
    uOff += (size_t)snprintf(
        pcAnsJson + uOff, 16384u - uOff,
        "%s{\"id\":\"s%u_1\",\"checked\":true,\"note\":\"第%u项已逐行复核：内存生命周期清晰、DB "
        "事务回滚路径无泄漏、前端 JSON 解析完整无截断\"}",
        (u32G > 0u) ? "," : "", (unsigned)(u32G + 1u), (unsigned)(u32G + 1u));
  }
  uOff += (size_t)snprintf(pcAnsJson + uOff, 16384u - uOff,
                           "],\"summary_note\":\"ANSWER_TAIL_OK_2K_批注完整送达\"}");
  ASSERT_TRUE(uOff >= 2400u);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  stHooks.pfTodoReply = on_p1_w5_large_todo_reply;
  stHooks.pvUser = &stRec;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcKindStr = "review_checklist";
  stReq.i64ProjID = 55;
  stReq.i64ConvID = 550;
  stReq.i64BotID = 9;
  stReq.u32ReplyLinkID = BF_SEC_REPLY_LINK_MCP_INTERACTION;
  stReq.pcTitle = "W5 大载荷中文分组评审";
  stReq.pcOptionsJson = pcOptJson;
  ASSERT_EQ_INT(gate_todo_open(&stReq, acTodoID, sizeof(acTodoID)), DM_OK);
  bf402_drain_db();

  /* 1. 内存态 gate_todo_list 必须完整无截断且合法 JSON */
  ASSERT_EQ_INT(gate_todo_list(55, "pending", pastItems, 8u, &u32Cnt), DM_OK);
  ASSERT_EQ_INT(u32Cnt, 1u);
  ASSERT_TRUE(strlen(pastItems[0].acDetailJson) >= 2400u);
  ASSERT_EQ_INT(strcmp(pastItems[0].acDetailJson, pcOptJson), 0);
  pstDoc =
      dm_json_read(pastItems[0].acDetailJson, strlen(pastItems[0].acDetailJson), 65536u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  ASSERT_EQ_INT(strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/payload/tail_marker", ""),
                       "TAIL_OK_REVIEW_2K"),
                0);
  dm_json_doc_free(pstDoc);

  /* 2. 重启 DB 恢复后 detail_json 依然完整无截断 */
  bf_svc_sec_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);
  ASSERT_EQ_INT(gate_todo_list(55, "pending", pastItems, 8u, &u32Cnt), DM_OK);
  ASSERT_EQ_INT(u32Cnt, 1u);
  ASSERT_EQ_INT(strcmp(pastItems[0].acDetailJson, pcOptJson), 0);

  /* 3. 提交 >= 2.5 KiB 中文批注 answer_json -> 回调与落库均完整无截断 */
  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = acTodoID;
  stAns.pcAction = "allow_once";
  stAns.pcAnswerJson = pcAnsJson;
  stAns.bIsHuman = DM_TRUE;
  ASSERT_EQ_INT(gate_todo_answer_cas(&stAns), DM_OK);
  bf402_drain_db();
  ASSERT_EQ_INT(stRec.u32Count, 1u);
  ASSERT_TRUE(NULL != stRec.pcAnswerJson);
  ASSERT_TRUE(strlen(stRec.pcAnswerJson) >= 2400u);
  ASSERT_EQ_INT(strcmp(stRec.pcAnswerJson, pcAnsJson), 0);
  pstDoc = dm_json_read(stRec.pcAnswerJson, strlen(stRec.pcAnswerJson), 65536u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  ASSERT_EQ_INT(strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/summary_note", ""),
                       "ANSWER_TAIL_OK_2K_批注完整送达"),
                0);
  dm_json_doc_free(pstDoc);

  if (NULL != stRec.pcAnswerJson)
  {
    dm_free_tag(stRec.pcAnswerJson);
  }
  dm_free_tag(pastItems);
  dm_free_tag(pcOptJson);
  dm_free_tag(pcAnsJson);
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf(
      "[PASS] P1-W5-1 large (>=2KiB) Chinese review_checklist detail_json + answer_json 16KiB\n");
}

/* ---------- TC-W7-575-L1-14: BF_SEC_TOKEN_MAX=512 + gate_token_is_active ---------- */

static void test_tc_w7_575_l1_14_token_512_and_is_active(void)
{
  char acDir[512];
  char acDb[560];
  bf_svc_sec_hooks_st stHooks;
  char (*pacToks)[BF_SEC_TOKEN_LEN + 1u] = NULL;
  char acExtra[BF_SEC_TOKEN_LEN + 1u];
  bf_sec_token_info_st stInfo;
  uint32 u32I = 0u;

  make_temp_dir("w7_tok512", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/sec.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  pacToks =
      (char (*)[BF_SEC_TOKEN_LEN + 1u]) dm_calloc_tag(512u, sizeof(*pacToks), DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pacToks);

  for (u32I = 0u; u32I < 512u; u32I++)
  {
    ASSERT_EQ_INT(gate_token_issue(10, (int64)(u32I + 1u), pacToks[u32I], sizeof(pacToks[0])),
                  DM_OK);
  }
  memset(acExtra, 0, sizeof(acExtra));
  ASSERT_EQ_INT(gate_token_issue(10, 999, acExtra, sizeof(acExtra)), DM_BUSY);

  ASSERT_EQ_INT(gate_token_is_active(pacToks[0], 10, 1), DM_TRUE);
  ASSERT_EQ_INT(gate_token_is_active(pacToks[0], 11, 1), DM_FALSE);
  ASSERT_EQ_INT(gate_token_is_active(pacToks[0], 10, 2), DM_FALSE);
  ASSERT_EQ_INT(gate_token_is_active(pacToks[511], 10, 512), DM_TRUE);

  ASSERT_EQ_INT(gate_token_revoke(pacToks[0]), DM_OK);
  memset(&stInfo, 0, sizeof(stInfo));
  ASSERT_EQ_INT(gate_token_verify(pacToks[0], &stInfo), DM_OK);
  ASSERT_EQ_INT(gate_token_is_active(pacToks[0], 10, 1), DM_FALSE);

  dm_free_tag(pacToks);
  bf_svc_sec_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-W7-575-L1-14 BF_SEC_TOKEN_MAX=512 & gate_token_is_active\n");
}

typedef struct bf618_sync_ctx
{
  int iPending;
  int iRc;
  char acTodoID[65];
  char *pcJsonIn;
  char *pcJsonOut;
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  int64 i64GrantCnt;
  char acOriginDev[64];
  char acStatus[24];
  bool_t bFoundRow;
} bf618_sync_ctx_st;

static uint32 g_u32Bf618ReplyCalls = 0u;
static uint32 g_u32Bf618ReplyLink = 0u;
static char g_acBf618ReplyAction[32] = "";
static char g_acBf618ReplyTodoID[65] = "";

static void test__bf618_on_todo_reply(dm_in uint32 u32ReplyLinkID, dm_in const char *pcTodoID,
                                      dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                                      dm_io void *pvUser)
{
  (void)pcAnswerJson;
  (void)pvUser;
  g_u32Bf618ReplyCalls++;
  g_u32Bf618ReplyLink = u32ReplyLinkID;
  (void)snprintf(g_acBf618ReplyTodoID, sizeof(g_acBf618ReplyTodoID), "%s",
                 (NULL != pcTodoID) ? pcTodoID : "");
  (void)snprintf(g_acBf618ReplyAction, sizeof(g_acBf618ReplyAction), "%s",
                 (NULL != pcAction) ? pcAction : "");
}

static void test__bf618_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf618_sync_ctx_st *pstC = (bf618_sync_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static int test__bf618_seed_ref_tables_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf618_sync_ctx_st *pstC = (bf618_sync_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_exec(pstDb, "CREATE TABLE IF NOT EXISTS chat_proj("
                              "id INTEGER PRIMARY KEY, proj_uid TEXT UNIQUE);"
                              "CREATE TABLE IF NOT EXISTS chat_conv("
                              "id INTEGER PRIMARY KEY, conv_uid TEXT UNIQUE);"
                              "CREATE TABLE IF NOT EXISTS chat_bot("
                              "id INTEGER PRIMARY KEY, bot_uid TEXT UNIQUE);");
  if (DM_OK != iRc)
    return iRc;
  if (DM_OK ==
      dm_db_prep(pstDb, "INSERT OR REPLACE INTO chat_proj(id, proj_uid) VALUES(?1,?2);", &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64ProjID);
    (void)dm_db_bind_text(pstS, 2, "proj_bf618_shared", -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) &&
      (DM_OK ==
       dm_db_prep(pstDb, "INSERT OR REPLACE INTO chat_conv(id, conv_uid) VALUES(?1,?2);", &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64ConvID);
    (void)dm_db_bind_text(pstS, 2, "conv_bf618_shared", -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) &&
      (DM_OK ==
       dm_db_prep(pstDb, "INSERT OR REPLACE INTO chat_bot(id, bot_uid) VALUES(?1,?2);", &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64BotID);
    (void)dm_db_bind_text(pstS, 2, "bot_bf618_shared", -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static int test__bf618_ser_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf618_sync_ctx_st *pstC = (bf618_sync_ctx_st *)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("sec_gate_pending");
  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfSerialize))
    return DM_NOT_FOUND;
  return pstEnt->stReg.pfSerialize(pstDb, pstC->acTodoID, &pstC->pcJsonOut, pstEnt->stReg.pvCtx);
}

static int test__bf618_apply_and_probe_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf618_sync_ctx_st *pstC = (bf618_sync_ctx_st *)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("sec_gate_pending");
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfApply))
    return DM_NOT_FOUND;
  iRc = pstEnt->stReg.pfApply(pstDb, pstC->acTodoID, pstC->pcJsonIn, pstEnt->stReg.pvCtx);
  if (DM_OK != iRc)
    return iRc;
  pstC->bFoundRow = DM_FALSE;
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT proj_id, conv_id, bot_id, turn_id, origin_device_id, status "
                          "FROM sec_gate_pending WHERE todo_id=?1;",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pstC->acTodoID, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      pstC->bFoundRow = DM_TRUE;
      pstC->i64ProjID = dm_db_col_int64(pstS, 0);
      pstC->i64ConvID = dm_db_col_int64(pstS, 1);
      pstC->i64BotID = dm_db_col_int64(pstS, 2);
      pstC->i64TurnID = dm_db_col_int64(pstS, 3);
      (void)snprintf(pstC->acOriginDev, sizeof(pstC->acOriginDev), "%s", dm_db_col_text(pstS, 4));
      (void)snprintf(pstC->acStatus, sizeof(pstC->acStatus), "%s", dm_db_col_text(pstS, 5));
    }
    dm_db_finalize(pstS);
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT COUNT(1) FROM sec_grant;", &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
      pstC->i64GrantCnt = dm_db_col_int64(pstS, 0);
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

extern bool_t bf_ws_sync_ref_proj_db(dm_db_st *pstDb, int iOp, int64 i64LocalID, const char *pcUid,
                                     char *pcUidOut, size_t uCap, int64 *pi64LocalIdOut);
extern bool_t bf_chat_sync_ref_db(dm_db_st *pstDb, bf_sync_ref_kind_et eKind, int iOp,
                                  int64 i64LocalID, const char *pcUid, char *pcUidOut, size_t uCap,
                                  int64 *pi64LocalIdOut);

static bool_t test__gate_ref_op(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                                dm_in int iOp, dm_in int64 i64Id, dm_in const char *pcUid,
                                dm_out char *pcUidOut, dm_in size_t uCap, dm_out int64 *pi64IdOut)
{
  if (BF_SYNC_REF_PROJ == eKind)
  {
    return bf_ws_sync_ref_proj_db(pstDb, iOp, i64Id, pcUid, pcUidOut, uCap, pi64IdOut);
  }
  return bf_chat_sync_ref_db(pstDb, eKind, iOp, i64Id, pcUid, pcUidOut, uCap, pi64IdOut);
}

static bool_t test__gate_ref_ready(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind)
{
  return test__gate_ref_op(pstDb, eKind, 0, 0, NULL, NULL, 0u, NULL);
}

static bool_t test__gate_ref_uid(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                                 dm_in int64 i64Id, dm_out char *pcUidOut, dm_in size_t uCap)
{
  return test__gate_ref_op(pstDb, eKind, 1, i64Id, NULL, pcUidOut, uCap, NULL);
}

static bool_t test__gate_ref_id(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                                dm_in const char *pcUid, dm_out int64 *pi64IdOut)
{
  return test__gate_ref_op(pstDb, eKind, 2, 0, pcUid, NULL, 0u, pi64IdOut);
}

static bool_t test__gate_ref_exists(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                                    dm_in int64 i64Id)
{
  return test__gate_ref_op(pstDb, eKind, 3, i64Id, NULL, NULL, 0u, NULL);
}

static const bf_sync_ref_resolver_vtbl_st g_stTestGateRefRes = {
    test__gate_ref_ready, test__gate_ref_uid, test__gate_ref_id, test__gate_ref_exists};

static void test_bf618_sec_sync_heterogeneous_uid_remap(void)
{
  char acWinDir[320], acMacDir[320], acWinDb[384], acMacDb[384];
  bf_svc_sec_hooks_st stHooks;
  bf_sec_todo_req_st stReq;
  bf_sec_todo_cas_ans_st stAns;
  bf_sec_todo_item_st astItems[8];
  bf618_sync_ctx_st stCtx;
  char acTodoID[65] = "";
  char acOrig[64] = "";
  char *pcWinToMacJson = NULL;
  char *pcMacToWinJson = NULL;
  uint32 u32Cnt = 0u;

  make_temp_dir("bf618_win", acWinDir, sizeof(acWinDir));
  make_temp_dir("bf618_mac", acMacDir, sizeof(acMacDir));
  (void)snprintf(acWinDb, sizeof(acWinDb), "%s/botflow.db", acWinDir);
  (void)snprintf(acMacDb, sizeof(acMacDb), "%s/botflow.db", acMacDir);

  /* === 1. Windows 发送端 (proj=2, conv=11, bot=16, turn=77) === */
  bf_svc_sec_set_ref_resolver(&g_stTestGateRefRes);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acWinDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acWinDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  stHooks.pfTodoReply = test__bf618_on_todo_reply;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  bf_svc_sec_set_local_device_id("dev_desktop_win");
  dm_set_init_phase(DM_FALSE);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  stCtx.i64ProjID = 2;
  stCtx.i64ConvID = 11;
  stCtx.i64BotID = 16;
  ASSERT_EQ_INT(dm_db_submit(test__bf618_seed_ref_tables_job, test__bf618_db_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);

  memset(&stReq, 0, sizeof(stReq));
  stReq.eKind = BF_SEC_TODO_ACP_PERM;
  stReq.i64ProjID = 2;
  stReq.i64ConvID = 11;
  stReq.i64BotID = 16;
  stReq.i64TurnID = 77;
  stReq.u32ReplyLinkID = BF_SEC_REPLY_LINK_ACP_PERM;
  stReq.pcTitle = "MCP Tool botflow_chat_mem_get";
  stReq.pcScopePattern = "botflow_chat_mem_get";
  stReq.pcOptionsJson = "{\"tool\":\"botflow_chat_mem_get\"}";
  /* 模拟真实 ACP 调用：不传 pcOriginDeviceID，应自动绑定为 dev_desktop_win */
  ASSERT_EQ_INT(gate_todo_open(&stReq, acTodoID, sizeof(acTodoID)), DM_OK);
  ASSERT_TRUE(DM_TRUE == gate_todo_origin_get(acTodoID, acOrig, sizeof(acOrig)));
  ASSERT_TRUE(0 == strcmp(acOrig, "dev_desktop_win"));

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  (void)snprintf(stCtx.acTodoID, sizeof(stCtx.acTodoID), "%s", acTodoID);
  ASSERT_EQ_INT(dm_db_submit(test__bf618_ser_job, test__bf618_db_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(NULL != stCtx.pcJsonOut);
  ASSERT_TRUE(NULL != strstr(stCtx.pcJsonOut, "\"proj_uid\":\"proj_bf618_shared\""));
  ASSERT_TRUE(NULL != strstr(stCtx.pcJsonOut, "\"conv_uid\":\"conv_bf618_shared\""));
  ASSERT_TRUE(NULL != strstr(stCtx.pcJsonOut, "\"bot_uid\":\"bot_bf618_shared\""));
  ASSERT_TRUE(NULL != strstr(stCtx.pcJsonOut, "\"origin_device_id\":\"dev_desktop_win\""));
  pcWinToMacJson = stCtx.pcJsonOut;

  bf_svc_sec_fini();
  bf_svc_sync_fini();
  dm_db_close();

  /* === 2. Mac 接收端 (proj=43432, conv=98369, bot=86896) === */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acMacDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acMacDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  bf_svc_sec_set_local_device_id("dev_mac_primary");
  dm_set_init_phase(DM_FALSE);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  stCtx.i64ProjID = 43432;
  stCtx.i64ConvID = 98369;
  stCtx.i64BotID = 86896;
  ASSERT_EQ_INT(dm_db_submit(test__bf618_seed_ref_tables_job, test__bf618_db_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);

  /* 2a. 缺 UID / 未知 UID 严禁把外机行号 (2,11,16) 写入 sec_gate_pending */
  {
    static const char s_acBadNoUid[] =
        "{\"todo_id\":\"todo_bad_nouid\",\"kind\":\"acp_perm\",\"status\":\"pending\","
        "\"proj_id\":2,\"conv_id\":11,\"bot_id\":16,\"version\":1}";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    (void)snprintf(stCtx.acTodoID, sizeof(stCtx.acTodoID), "todo_bad_nouid");
    stCtx.pcJsonIn = (char *)s_acBadNoUid;
    ASSERT_EQ_INT(dm_db_submit(test__bf618_apply_and_probe_job, test__bf618_db_done, &stCtx),
                  DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCtx.bFoundRow, DM_FALSE);
  }

  /* 2b. 正常同步落库 + 内存回放：全部重映射为 Mac 本机 (43432, 98369, 86896), turn_id=0 */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  (void)snprintf(stCtx.acTodoID, sizeof(stCtx.acTodoID), "%s", acTodoID);
  stCtx.pcJsonIn = pcWinToMacJson;
  ASSERT_EQ_INT(dm_db_submit(test__bf618_apply_and_probe_job, test__bf618_db_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stCtx.bFoundRow, DM_TRUE);
  ASSERT_EQ_INT(stCtx.i64ProjID, 43432);
  ASSERT_EQ_INT(stCtx.i64ConvID, 98369);
  ASSERT_EQ_INT(stCtx.i64BotID, 86896);
  ASSERT_EQ_INT(stCtx.i64TurnID, 0);
  ASSERT_TRUE(0 == strcmp(stCtx.acOriginDev, "dev_desktop_win"));

  bf_svc_sec_flush_synced_events();
  memset(astItems, 0, sizeof(astItems));
  ASSERT_EQ_INT(gate_todo_list(43432, "pending", astItems, 8u, &u32Cnt), DM_OK);
  ASSERT_EQ_INT(u32Cnt, 1);
  ASSERT_EQ_INT(astItems[0].i64ProjID, 43432);
  ASSERT_EQ_INT(astItems[0].i64ConvID, 98369);
  ASSERT_EQ_INT(astItems[0].i64BotID, 86896);
  ASSERT_TRUE(DM_TRUE == gate_todo_origin_get(acTodoID, acOrig, sizeof(acOrig)));
  ASSERT_TRUE(0 == strcmp(acOrig, "dev_desktop_win"));

  /* 2c. 模拟 Mac 重启：验证 origin_device_id 与映射后 ID 均完整恢复 */
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  dm_db_close();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acMacDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  bf_svc_sec_set_local_device_id("dev_mac_primary");
  dm_set_init_phase(DM_FALSE);
  ASSERT_TRUE(DM_TRUE == gate_todo_origin_get(acTodoID, acOrig, sizeof(acOrig)));
  ASSERT_TRUE(0 == strcmp(acOrig, "dev_desktop_win"));

  /* 2d. Mac 上点击 allow_always -> 序列化回传给 Windows */
  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = acTodoID;
  stAns.pcAction = "allow_always";
  stAns.pcAnswerJson = "{\"approved\":true}";
  stAns.bIsHuman = DM_TRUE;
  ASSERT_EQ_INT(gate_todo_answer_cas(&stAns), DM_OK);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  (void)snprintf(stCtx.acTodoID, sizeof(stCtx.acTodoID), "%s", acTodoID);
  ASSERT_EQ_INT(dm_db_submit(test__bf618_ser_job, test__bf618_db_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(NULL != stCtx.pcJsonOut);
  ASSERT_TRUE(NULL != strstr(stCtx.pcJsonOut, "\"action\":\"allow_always\""));
  pcMacToWinJson = stCtx.pcJsonOut;

  bf_svc_sec_fini();
  bf_svc_sync_fini();
  dm_db_close();

  /* === 3. 回放 Mac 的 allow_always 同步到 Windows：唤醒 pfTodoReply + 落 sec_grant + 保留
   * turn_id=77 === */
  g_u32Bf618ReplyCalls = 0u;
  g_u32Bf618ReplyLink = 0u;
  g_acBf618ReplyAction[0] = '\0';
  g_acBf618ReplyTodoID[0] = '\0';

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acWinDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acWinDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  stHooks.pfTodoReply = test__bf618_on_todo_reply;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  bf_svc_sec_set_local_device_id("dev_desktop_win");
  dm_set_init_phase(DM_FALSE);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  (void)snprintf(stCtx.acTodoID, sizeof(stCtx.acTodoID), "%s", acTodoID);
  stCtx.pcJsonIn = pcMacToWinJson;
  ASSERT_EQ_INT(dm_db_submit(test__bf618_apply_and_probe_job, test__bf618_db_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stCtx.i64ProjID, 2);
  ASSERT_EQ_INT(stCtx.i64ConvID, 11);
  ASSERT_EQ_INT(stCtx.i64BotID, 16);
  ASSERT_EQ_INT(stCtx.i64TurnID, 77);
  ASSERT_TRUE(0 == strcmp(stCtx.acStatus, "answered"));
  ASSERT_EQ_INT(stCtx.i64GrantCnt, 1);

  bf_svc_sec_flush_synced_events();
  ASSERT_EQ_INT(g_u32Bf618ReplyCalls, 1);
  ASSERT_TRUE(0 == strcmp(g_acBf618ReplyTodoID, acTodoID));
  ASSERT_TRUE(0 == strcmp(g_acBf618ReplyAction, "allow_always"));
  ASSERT_EQ_INT(gate_grant_match(2, 16, "botflow_chat_mem_get"), DM_TRUE);

  dm_free_tag(pcWinToMacJson);
  dm_free_tag(pcMacToWinJson);
  bf_svc_sec_fini();
  bf_svc_sec_set_ref_resolver(NULL);
  bf_svc_sync_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acWinDir);
  (void)dm_fs_rm_rf(acMacDir);
  printf("[PASS] TC-BF618 sec_gate_pending heterogeneous UID remap + remote allow_always sync\n");
}

typedef struct t2_orphan_ctx
{
  int iPending;
  int iRc;
  uint32 u32DigCount;
  char *pcDigJson;
  int iSerRealRc;
  int iSerOrphanAnsRc;
  int iSerOrphanExpRc;
  int iSerOrphanPendRc;
  bool_t bHasRealPend;
  bool_t bHasRealAns;
  bool_t bHasOrphanAns;
  bool_t bHasOrphanExp;
  bool_t bHasOrphanPend;
  bool_t bHasRxValidPend;
  bool_t bHasRxBadAns;
  bool_t bHasRxBadPend;
} t2_orphan_ctx_st;

static void test__t2_orphan_done(dm_in int iRc, dm_io void *pvUser)
{
  t2_orphan_ctx_st *pstC = (t2_orphan_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static bool_t test__t2_row_exists(dm_in dm_db_st *pstDb, dm_in const char *pcTodoID)
{
  dm_stmt_st *pstS = NULL;
  bool_t bFound = DM_FALSE;

  if (DM_OK == dm_db_prep(pstDb, "SELECT 1 FROM sec_gate_pending WHERE todo_id=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcTodoID, -1);
    bFound = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bFound;
}

static int test__t2_seed_and_check_export_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t2_orphan_ctx_st *pstC = (t2_orphan_ctx_st *)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("sec_gate_pending");
  bf_sync_digest_st stDig;
  char *pcJson = NULL;
  int iRc = DM_OK;

  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfDigest) || (NULL == pstEnt->stReg.pfSerialize))
  {
    return DM_NOT_FOUND;
  }
  iRc = dm_db_exec(
      pstDb, "CREATE TABLE IF NOT EXISTS chat_proj(id INTEGER PRIMARY KEY, proj_uid TEXT UNIQUE);"
             "CREATE TABLE IF NOT EXISTS chat_conv(id INTEGER PRIMARY KEY, conv_uid TEXT UNIQUE);"
             "CREATE TABLE IF NOT EXISTS chat_bot(id INTEGER PRIMARY KEY, bot_uid TEXT UNIQUE);"
             "INSERT OR REPLACE INTO chat_proj(id, proj_uid) VALUES(43432, 'proj_t2');"
             "INSERT OR REPLACE INTO chat_conv(id, conv_uid) VALUES(98369, 'conv_t2');"
             "INSERT OR REPLACE INTO chat_bot(id, bot_uid) VALUES(86896, 'bot_t2');"
             "INSERT INTO "
             "sec_gate_pending(todo_id,kind,status,proj_id,conv_id,bot_id,created_ms,updated_ms) "
             "VALUES('todo_t2_real_pend','acp_perm','pending',43432,98369,86896,1000,1000);"
             "INSERT INTO "
             "sec_gate_pending(todo_id,kind,status,proj_id,conv_id,bot_id,created_ms,updated_ms) "
             "VALUES('todo_t2_real_ans','acp_perm','answered',43432,98369,86896,1000,1001);"
             "INSERT INTO "
             "sec_gate_pending(todo_id,kind,status,proj_id,conv_id,bot_id,created_ms,updated_ms) "
             "VALUES('todo_t2_orphan_ans','acp_perm','answered',2,11,16,1000,1001);"
             "INSERT INTO "
             "sec_gate_pending(todo_id,kind,status,proj_id,conv_id,bot_id,created_ms,updated_ms) "
             "VALUES('todo_t2_orphan_exp','acp_perm','expired',43430,0,87178,1000,1001);"
             "INSERT INTO "
             "sec_gate_pending(todo_id,kind,status,proj_id,conv_id,bot_id,created_ms,updated_ms) "
             "VALUES('todo_t2_orphan_pend','acp_perm','pending',2,11,16,1000,1000);");
  if (DM_OK != iRc)
  {
    return iRc;
  }

  memset(&stDig, 0, sizeof(stDig));
  iRc = pstEnt->stReg.pfDigest(pstDb, &stDig, pstEnt->stReg.pvCtx);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstC->u32DigCount = stDig.u32LiveCount;
  pstC->pcDigJson = stDig.pcLiveUidsJson;

  pstC->iSerRealRc =
      pstEnt->stReg.pfSerialize(pstDb, "todo_t2_real_pend", &pcJson, pstEnt->stReg.pvCtx);
  if (NULL != pcJson)
  {
    dm_free_tag(pcJson);
    pcJson = NULL;
  }
  pstC->iSerOrphanAnsRc =
      pstEnt->stReg.pfSerialize(pstDb, "todo_t2_orphan_ans", &pcJson, pstEnt->stReg.pvCtx);
  if (NULL != pcJson)
  {
    dm_free_tag(pcJson);
    pcJson = NULL;
  }
  pstC->iSerOrphanExpRc =
      pstEnt->stReg.pfSerialize(pstDb, "todo_t2_orphan_exp", &pcJson, pstEnt->stReg.pvCtx);
  if (NULL != pcJson)
  {
    dm_free_tag(pcJson);
    pcJson = NULL;
  }
  pstC->iSerOrphanPendRc =
      pstEnt->stReg.pfSerialize(pstDb, "todo_t2_orphan_pend", &pcJson, pstEnt->stReg.pvCtx);
  if (NULL != pcJson)
  {
    dm_free_tag(pcJson);
    pcJson = NULL;
  }
  return DM_OK;
}

static int test__t2_apply_catchup_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t2_orphan_ctx_st *pstC = (t2_orphan_ctx_st *)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("sec_gate_pending");
  static const char s_acBadAns[] =
      "{\"todo_id\":\"todo_rx_unmapped_ans\",\"kind\":\"acp_perm\",\"status\":\"answered\","
      "\"proj_id\":43430,\"conv_id\":0,\"bot_id\":87178,\"version\":2}";
  static const char s_acBadPend[] =
      "{\"todo_id\":\"todo_rx_unmapped_pend\",\"kind\":\"acp_perm\",\"status\":\"pending\","
      "\"proj_id\":2,\"conv_id\":11,\"bot_id\":16,\"version\":1}";
  static const char s_acValidPend[] =
      "{\"todo_id\":\"todo_rx_valid_pend\",\"kind\":\"acp_perm\",\"status\":\"pending\","
      "\"proj_id\":2,\"proj_uid\":\"proj_t2\",\"conv_id\":11,\"conv_uid\":\"conv_t2\","
      "\"bot_id\":16,\"bot_uid\":\"bot_t2\",\"title\":\"Valid Remote Approval\","
      "\"origin_device_id\":\"dev_win_peer\",\"version\":1,\"created_ms\":2000,\"updated_ms\":"
      "2000}";
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfApply))
  {
    return DM_NOT_FOUND;
  }
  for (u32I = 0u; u32I < 5u; u32I++)
  {
    iRc = pstEnt->stReg.pfApply(pstDb, "todo_rx_unmapped_ans", s_acBadAns, pstEnt->stReg.pvCtx);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    iRc = pstEnt->stReg.pfApply(pstDb, "todo_rx_unmapped_pend", s_acBadPend, pstEnt->stReg.pvCtx);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  iRc = pstEnt->stReg.pfApply(pstDb, "todo_rx_valid_pend", s_acValidPend, pstEnt->stReg.pvCtx);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstC->bHasRxBadAns = test__t2_row_exists(pstDb, "todo_rx_unmapped_ans");
  pstC->bHasRxBadPend = test__t2_row_exists(pstDb, "todo_rx_unmapped_pend");
  pstC->bHasRxValidPend = test__t2_row_exists(pstDb, "todo_rx_valid_pend");
  return DM_OK;
}

static int test__t2_probe_rows_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t2_orphan_ctx_st *pstC = (t2_orphan_ctx_st *)pvUser;
  pstC->bHasRealPend = test__t2_row_exists(pstDb, "todo_t2_real_pend");
  pstC->bHasRealAns = test__t2_row_exists(pstDb, "todo_t2_real_ans");
  pstC->bHasOrphanAns = test__t2_row_exists(pstDb, "todo_t2_orphan_ans");
  pstC->bHasOrphanExp = test__t2_row_exists(pstDb, "todo_t2_orphan_exp");
  pstC->bHasOrphanPend = test__t2_row_exists(pstDb, "todo_t2_orphan_pend");
  pstC->bHasRxValidPend = test__t2_row_exists(pstDb, "todo_rx_valid_pend");
  return DM_OK;
}

static uint32 test__count_substr(dm_in const char *pcHay, dm_in const char *pcNeedle)
{
  const char *pcP = pcHay;
  size_t uLen = strlen(pcNeedle);
  uint32 u32Cnt = 0u;

  if ((NULL == pcHay) || (0u == uLen))
  {
    return 0u;
  }
  while (NULL != (pcP = strstr(pcP, pcNeedle)))
  {
    u32Cnt++;
    pcP += uLen;
  }
  return u32Cnt;
}

static void test_t2_sec_sync_orphan_no_warn_spam(void)
{
  char acDir[320];
  char acDb[384];
  char acLogPath[384];
  bf_svc_sec_hooks_st stHooks;
  t2_orphan_ctx_st stCtx;
  bf_sec_todo_item_st astItems[8];
  uint32 u32Cnt = 0u;
  char *pcLogBuf = NULL;
  size_t uLogLen = 0u;

  make_temp_dir("t2_orphan", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  (void)snprintf(acLogPath, sizeof(acLogPath), "%s/t2_sec.log", acDir);

  ASSERT_EQ_INT(dm_log_init(acDir, "t2_sec", DM_LOG_LEVEL_DEBUG, 1, 1), DM_OK);
  dm_log_set_console(0);

  bf_svc_sec_set_ref_resolver(&g_stTestGateRefRes);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  bf_svc_sec_set_local_device_id("dev_mac_primary");
  dm_set_init_phase(DM_FALSE);

  /* 1. 导出与摘要：过滤全部未映射外键孤儿行，仅保留可映射真实行 */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(test__t2_seed_and_check_export_job, test__t2_orphan_done, &stCtx),
                DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stCtx.u32DigCount, 2);
  ASSERT_TRUE(NULL != stCtx.pcDigJson);
  ASSERT_TRUE(NULL != strstr(stCtx.pcDigJson, "todo_t2_real_pend"));
  ASSERT_TRUE(NULL != strstr(stCtx.pcDigJson, "todo_t2_real_ans"));
  ASSERT_TRUE(NULL == strstr(stCtx.pcDigJson, "todo_t2_orphan_ans"));
  ASSERT_TRUE(NULL == strstr(stCtx.pcDigJson, "todo_t2_orphan_exp"));
  ASSERT_TRUE(NULL == strstr(stCtx.pcDigJson, "todo_t2_orphan_pend"));
  dm_free_tag(stCtx.pcDigJson);
  ASSERT_EQ_INT(stCtx.iSerRealRc, DM_OK);
  ASSERT_EQ_INT(stCtx.iSerOrphanAnsRc, DM_NOT_FOUND);
  ASSERT_EQ_INT(stCtx.iSerOrphanExpRc, DM_NOT_FOUND);
  ASSERT_EQ_INT(stCtx.iSerOrphanPendRc, DM_NOT_FOUND);

  /* 2. 入站重复 catchup：未映射行安全跳过且零 WARN 刷屏，真实待办正常同步 */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(test__t2_apply_catchup_job, test__t2_orphan_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stCtx.bHasRxBadAns, DM_FALSE);
  ASSERT_EQ_INT(stCtx.bHasRxBadPend, DM_FALSE);
  ASSERT_EQ_INT(stCtx.bHasRxValidPend, DM_TRUE);

  bf_svc_sec_flush_synced_events();
  memset(astItems, 0, sizeof(astItems));
  ASSERT_EQ_INT(gate_todo_list(43432, "pending", astItems, 8u, &u32Cnt), DM_OK);
  ASSERT_EQ_INT(u32Cnt, 1);
  ASSERT_TRUE(0 == strcmp(astItems[0].acTodoID, "todo_rx_valid_pend"));
  ASSERT_EQ_INT(astItems[0].i64ProjID, 43432);
  ASSERT_EQ_INT(astItems[0].i64ConvID, 98369);
  ASSERT_EQ_INT(astItems[0].i64BotID, 86896);

  /* 3. 重启启动清理：仅剪除孤儿非 pending 历史行，保留真实行与未到期 pending 行 */
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  dm_db_close();

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  bf_svc_sec_set_local_device_id("dev_mac_primary");
  dm_set_init_phase(DM_FALSE);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(test__t2_probe_rows_job, test__t2_orphan_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stCtx.bHasOrphanAns, DM_FALSE);
  ASSERT_EQ_INT(stCtx.bHasOrphanExp, DM_FALSE);
  ASSERT_EQ_INT(stCtx.bHasRealPend, DM_TRUE);
  ASSERT_EQ_INT(stCtx.bHasRealAns, DM_TRUE);
  ASSERT_EQ_INT(stCtx.bHasOrphanPend, DM_TRUE);
  ASSERT_EQ_INT(stCtx.bHasRxValidPend, DM_TRUE);

  bf_svc_sec_fini();
  bf_svc_sec_set_ref_resolver(NULL);
  bf_svc_sync_fini();
  dm_db_close();
  dm_log_close();
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  dm_log_set_console(1);

  /* 4. 校验日志：0 条 WARN 刷屏，每条未映射 todo 至多记录 1 次，重启剪枝有 1 条 INFO */
  ASSERT_EQ_INT(dm_fs_read_file(acLogPath, 0u, &pcLogBuf, &uLogLen), DM_OK);
  ASSERT_TRUE((NULL != pcLogBuf) && (uLogLen > 0u));
  ASSERT_EQ_INT(test__count_substr(pcLogBuf, "[WARN]"), 0);
  ASSERT_EQ_INT(test__count_substr(pcLogBuf, "WARN"), 0);
  ASSERT_EQ_INT(test__count_substr(pcLogBuf, "todo_rx_unmapped_ans"), 1);
  ASSERT_EQ_INT(test__count_substr(pcLogBuf, "todo_rx_unmapped_pend"), 1);
  ASSERT_TRUE(NULL != strstr(pcLogBuf, "pruned 2 orphaned non-pending"));
  dm_free(pcLogBuf);

  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-T2-SEC-GATE-WARN orphan filter/prune + zero WARN spam + valid sync intact\n");
}

typedef struct b1new05_vault_sync_ctx
{
  int iPending;
  int iRc;
  char acRefID[65];
  const char *pcJsonIn;
  char *pcJsonOut;
  bf_sync_digest_st stDig;
} b1new05_vault_sync_ctx_st;

static void test__b1new05_db_done(dm_in int iRc, dm_io void *pvUser)
{
  b1new05_vault_sync_ctx_st *pstC = (b1new05_vault_sync_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static int test__b1new05_ser_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  b1new05_vault_sync_ctx_st *pstC = (b1new05_vault_sync_ctx_st *)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("sec_vault_item");
  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfSerialize))
  {
    return DM_NOT_FOUND;
  }
  return pstEnt->stReg.pfSerialize(pstDb, pstC->acRefID, &pstC->pcJsonOut, pstEnt->stReg.pvCtx);
}

static int test__b1new05_apply_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  b1new05_vault_sync_ctx_st *pstC = (b1new05_vault_sync_ctx_st *)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("sec_vault_item");
  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfApply))
  {
    return DM_NOT_FOUND;
  }
  return pstEnt->stReg.pfApply(pstDb, pstC->acRefID, pstC->pcJsonIn, pstEnt->stReg.pvCtx);
}

static int test__b1new05_del_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  b1new05_vault_sync_ctx_st *pstC = (b1new05_vault_sync_ctx_st *)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("sec_vault_item");
  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfDelete))
  {
    return DM_NOT_FOUND;
  }
  return pstEnt->stReg.pfDelete(pstDb, pstC->acRefID, pstEnt->stReg.pvCtx);
}

static int test__b1new05_dig_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  b1new05_vault_sync_ctx_st *pstC = (b1new05_vault_sync_ctx_st *)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("sec_vault_item");
  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfDigest))
  {
    return DM_NOT_FOUND;
  }
  return pstEnt->stReg.pfDigest(pstDb, &pstC->stDig, pstEnt->stReg.pvCtx);
}

static void test_tc_b1new05_vault_meta_sync_zero_plaintext(void)
{
  char acDirA[320];
  char acDirB[320];
  char acDbA[384];
  char acDbB[384];
  char acEncB[384];
  bf_svc_sec_hooks_st stHooksA;
  bf_svc_sec_hooks_st stHooksB;
  b1new05_vault_sync_ctx_st stCtx;
  char acRefOut[65];
  char acPrimarySha[65];
  char *pcSyncedJson = NULL;
  bf_sec_vault_meta_st astMeta[8];
  uint32 u32Cnt = 0u;
  char acSecretBuf[128];
  size_t uSecLen = 0u;
  int64 i64OrigUpdMs = 0;

  make_temp_dir("b1new05_a", acDirA, sizeof(acDirA));
  make_temp_dir("b1new05_b", acDirB, sizeof(acDirB));
  (void)snprintf(acDbA, sizeof(acDbA), "%s/botflow.db", acDirA);
  (void)snprintf(acDbB, sizeof(acDbB), "%s/botflow.db", acDirB);
  (void)snprintf(acEncB, sizeof(acEncB), "%s/vault.bfvs", acDirB);

  /* 1. Node A (Primary): 写入含明文凭据的 vault 条目并序列化元数据（严格 5 列 0 明文） */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbA), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  memset(&stHooksA, 0, sizeof(stHooksA));
  stHooksA.pcDataDir = acDirA;
  stHooksA.bIsolatedSecrets = DM_FALSE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooksA), DM_OK);
  ASSERT_EQ_INT(bf_test_vault_unlock(acDirA), DM_OK);
  dm_set_init_phase(DM_FALSE);

  {
    char acPay[] = "{\"ref_id\":\"vault_b1new05_1\",\"scope\":\"github.com\","
                   "\"username\":\"alice\",\"note\":\"primary_pat\","
                   "\"secret\":\"TOP_SECRET_PLAIN_999\"}";
    memset(acRefOut, 0, sizeof(acRefOut));
    ASSERT_EQ_INT(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acPay, strlen(acPay),
                                          acRefOut, sizeof(acRefOut)),
                  DM_OK);
    ASSERT_TRUE(0 == strcmp(acRefOut, "vault_b1new05_1"));
  }
  bf402_drain_db();

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  (void)snprintf(stCtx.acRefID, sizeof(stCtx.acRefID), "vault_b1new05_1");
  ASSERT_EQ_INT(dm_db_submit(test__b1new05_ser_job, test__b1new05_db_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(NULL != stCtx.pcJsonOut);
  ASSERT_TRUE(NULL != strstr(stCtx.pcJsonOut, "\"ref_id\":\"vault_b1new05_1\""));
  ASSERT_TRUE(NULL != strstr(stCtx.pcJsonOut, "\"scope\":\"github.com\""));
  ASSERT_TRUE(NULL != strstr(stCtx.pcJsonOut, "\"username\":\"alice\""));
  ASSERT_TRUE(NULL != strstr(stCtx.pcJsonOut, "\"note\":\"primary_pat\""));
  ASSERT_TRUE(NULL != strstr(stCtx.pcJsonOut, "\"updated_ms\":"));
  ASSERT_TRUE(NULL == strstr(stCtx.pcJsonOut, "TOP_SECRET_PLAIN_999"));
  ASSERT_TRUE(NULL == strstr(stCtx.pcJsonOut, "\"secret\""));
  ASSERT_TRUE(NULL == strstr(stCtx.pcJsonOut, "\"password\""));
  pcSyncedJson = stCtx.pcJsonOut;

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(test__b1new05_dig_job, test__b1new05_db_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stCtx.stDig.u32LiveCount, 1);
  ASSERT_TRUE(NULL != stCtx.stDig.pcLiveUidsJson);
  ASSERT_TRUE(NULL != strstr(stCtx.stDig.pcLiveUidsJson, "vault_b1new05_1"));
  (void)snprintf(acPrimarySha, sizeof(acPrimarySha), "%s", stCtx.stDig.acSha256Hex);
  dm_free_tag(stCtx.stDig.pcLiveUidsJson);

  bf_svc_sec_fini();
  bf_test_vault_fini();
  bf_svc_sync_fini();
  dm_db_close();

  /* 2. Node B (Follower): 应用远端元数据 -> list_meta==1, fetch_for_fill==DM_NOT_FOUND, 0 密文盘写
   */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbB), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  memset(&stHooksB, 0, sizeof(stHooksB));
  stHooksB.pcDataDir = acDirB;
  stHooksB.bIsolatedSecrets = DM_FALSE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooksB), DM_OK);
  ASSERT_EQ_INT(bf_test_vault_unlock(acDirB), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  (void)snprintf(stCtx.acRefID, sizeof(stCtx.acRefID), "vault_b1new05_1");
  stCtx.pcJsonIn = pcSyncedJson;
  ASSERT_EQ_INT(dm_db_submit(test__b1new05_apply_job, test__b1new05_db_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  dm_free_tag(pcSyncedJson);

  memset(astMeta, 0, sizeof(astMeta));
  ASSERT_EQ_INT(gate_vault_list_meta(NULL, astMeta, 8u, &u32Cnt), DM_OK);
  ASSERT_EQ_INT(u32Cnt, 1);
  ASSERT_TRUE(0 == strcmp(astMeta[0].acRefID, "vault_b1new05_1"));
  ASSERT_TRUE(0 == strcmp(astMeta[0].acScope, "github.com"));
  ASSERT_TRUE(0 == strcmp(astMeta[0].acUsername, "alice"));
  ASSERT_TRUE(0 == strcmp(astMeta[0].acNote, "primary_pat"));
  i64OrigUpdMs = astMeta[0].i64UpdatedMs;
  ASSERT_TRUE(i64OrigUpdMs > 0);

  ASSERT_EQ_INT(
      gate_vault_fetch_for_fill("vault_b1new05_1", acSecretBuf, sizeof(acSecretBuf), &uSecLen),
      DM_NOT_FOUND);
  {
    char *pcTmp = NULL;
    size_t uTmpLen = 0u;
    ASSERT_EQ_INT(dm_fs_read_file(acEncB, 0u, &pcTmp, &uTmpLen), DM_NOT_FOUND);
  }

  /* 校验摘要与 Primary 完全一致 */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(test__b1new05_dig_job, test__b1new05_db_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stCtx.stDig.u32LiveCount, 1);
  ASSERT_TRUE(0 == strcmp(stCtx.stDig.acSha256Hex, acPrimarySha));
  dm_free_tag(stCtx.stDig.pcLiveUidsJson);

  /* 3. 乱序陈旧 updated_ms 帧 LWW 守卫：不得覆盖 RAM 或 DB */
  {
    char acStaleJson[256];
    char acNewerJson[256];
    (void)snprintf(acStaleJson, sizeof(acStaleJson),
                   "{\"ref_id\":\"vault_b1new05_1\",\"scope\":\"evil.com\","
                   "\"username\":\"stale\",\"note\":\"STALE_OVERWRITE\",\"updated_ms\":%lld}",
                   (long long)(i64OrigUpdMs - 1000LL));
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    (void)snprintf(stCtx.acRefID, sizeof(stCtx.acRefID), "vault_b1new05_1");
    stCtx.pcJsonIn = acStaleJson;
    ASSERT_EQ_INT(dm_db_submit(test__b1new05_apply_job, test__b1new05_db_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);

    ASSERT_EQ_INT(gate_vault_list_meta(NULL, astMeta, 8u, &u32Cnt), DM_OK);
    ASSERT_EQ_INT(u32Cnt, 1);
    ASSERT_TRUE(0 == strcmp(astMeta[0].acNote, "primary_pat"));
    ASSERT_TRUE(0 == strcmp(astMeta[0].acScope, "github.com"));

    (void)snprintf(acNewerJson, sizeof(acNewerJson),
                   "{\"ref_id\":\"vault_b1new05_1\",\"scope\":\"github.com\","
                   "\"username\":\"alice\",\"note\":\"UPDATED_NOTE\",\"updated_ms\":%lld}",
                   (long long)(i64OrigUpdMs + 5000LL));
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    (void)snprintf(stCtx.acRefID, sizeof(stCtx.acRefID), "vault_b1new05_1");
    stCtx.pcJsonIn = acNewerJson;
    ASSERT_EQ_INT(dm_db_submit(test__b1new05_apply_job, test__b1new05_db_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);

    ASSERT_EQ_INT(gate_vault_list_meta(NULL, astMeta, 8u, &u32Cnt), DM_OK);
    ASSERT_EQ_INT(u32Cnt, 1);
    ASSERT_TRUE(0 == strcmp(astMeta[0].acNote, "UPDATED_NOTE"));
  }

  /* 4. 重启加载：保留远端纯元数据槽，不写 vault_secrets.enc，fetch_for_fill 仍返 DM_NOT_FOUND */
  bf_svc_sec_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooksB), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ_INT(gate_vault_list_meta(NULL, astMeta, 8u, &u32Cnt), DM_OK);
  ASSERT_EQ_INT(u32Cnt, 1);
  ASSERT_TRUE(0 == strcmp(astMeta[0].acNote, "UPDATED_NOTE"));
  ASSERT_EQ_INT(
      gate_vault_fetch_for_fill("vault_b1new05_1", acSecretBuf, sizeof(acSecretBuf), &uSecLen),
      DM_NOT_FOUND);
  {
    char *pcTmp = NULL;
    size_t uTmpLen = 0u;
    ASSERT_EQ_INT(dm_fs_read_file(acEncB, 0u, &pcTmp, &uTmpLen), DM_NOT_FOUND);
  }

  /* 5. 远端删除同步：DB 与 RAM 同步清除 */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  (void)snprintf(stCtx.acRefID, sizeof(stCtx.acRefID), "vault_b1new05_1");
  ASSERT_EQ_INT(dm_db_submit(test__b1new05_del_job, test__b1new05_db_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);

  ASSERT_EQ_INT(gate_vault_list_meta(NULL, astMeta, 8u, &u32Cnt), DM_OK);
  ASSERT_EQ_INT(u32Cnt, 0);

  bf_svc_sec_fini();
  bf_test_vault_fini();
  bf_svc_sync_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDirA);
  (void)dm_fs_rm_rf(acDirB);
  printf("[PASS] TC-B1NEW-05 sec_vault_item meta sync 0 plaintext + LWW + restart + delete\n");
}

extern void gate_vault_unmount_account(void);

static void test_bf1020_vault_empty_secret_meta_update(void)
{
  char acDir[320];
  char acDb[384];
  char acStorePath[384];
  bf_svc_sec_hooks_st stHooks;
  bf_sec_vault_meta_st stMeta;
  bf_sec_vault_meta_st astList[8];
  uint32 u32Cnt = 0u;
  char acRefOut[65];
  char acSec[128];
  size_t uSecLen = 0u;
  char *pcStoreBefore = NULL;
  size_t uStoreBeforeLen = 0u;
  char *pcStoreAfter = NULL;
  size_t uStoreAfterLen = 0u;

  make_temp_dir("bf1020_vault", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  (void)snprintf(acStorePath, sizeof(acStorePath), "%s/vault.bfvs", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDir;
  stHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  bf_svc_sec_set_local_device_id("dev_bf1020_owner");
  ASSERT_EQ_INT(bf_test_vault_unlock(acDir), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* (a) New entry (omitted or empty ref_id) + empty secret -> DM_INVALID */
  {
    char acNewOmit[] = "{\"scope\":\"api.example.com\",\"username\":\"alice\",\"secret\":\"\"}";
    char acNewEmptyRef[] = "{\"ref_id\":\"\",\"scope\":\"api.example.com\",\"username\":\"alice\"}";
    memset(acRefOut, 0, sizeof(acRefOut));
    ASSERT_EQ_INT(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acNewOmit,
                                          strlen(acNewOmit), acRefOut, sizeof(acRefOut)),
                  DM_INVALID);
    ASSERT_EQ_INT(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acNewEmptyRef,
                                          strlen(acNewEmptyRef), acRefOut, sizeof(acRefOut)),
                  DM_INVALID);
  }

  /* (b) Nonexistent ref_id + empty secret -> DM_NOT_FOUND */
  {
    char acBadRef[] = "{\"ref_id\":\"vref_nonexistent_bf1020\",\"scope\":\"api.example.com\","
                      "\"username\":\"ghost\",\"secret\":\"\"}";
    memset(acRefOut, 0, sizeof(acRefOut));
    ASSERT_EQ_INT(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acBadRef, strlen(acBadRef),
                                          acRefOut, sizeof(acRefOut)),
                  DM_NOT_FOUND);
  }

  /* Seed existing credential with custom secret_kind and meta_json */
  {
    char acSeed[] = "{\"ref_id\":\"vref_bf1020_1\",\"scope\":\"api.example.com\","
                    "\"username\":\"old_user\",\"note\":\"old_note\","
                    "\"secret_kind\":\"api_token\",\"meta_json\":\"{\\\"env\\\":\\\"prod\\\"}\","
                    "\"secret\":\"ORIG_SECRET_BF1020_KEEP!\"}";
    memset(acRefOut, 0, sizeof(acRefOut));
    ASSERT_EQ_INT(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acSeed, strlen(acSeed),
                                          acRefOut, sizeof(acRefOut)),
                  DM_OK);
    ASSERT_TRUE(0 == strcmp(acRefOut, "vref_bf1020_1"));
  }
  bf402_drain_db();
  ASSERT_EQ_INT(dm_fs_read_file(acStorePath, 0u, &pcStoreBefore, &uStoreBeforeLen), DM_OK);
  ASSERT_TRUE((NULL != pcStoreBefore) && (uStoreBeforeLen > 0u));

  /* (c) Existing ref_id + empty secret + spoofed owner_device_id -> DM_OK, metadata updated,
   * owner_device_id spoof ignored (BF-660 R-3), secret_kind/meta_json preserved, vault.bfvs
   * untouched (including across store reload) */
  {
    char acEdit[] = "{\"ref_id\":\"vref_bf1020_1\",\"scope\":\"api.v2.example.com\","
                    "\"username\":\"new_user\",\"note\":\"updated_note\","
                    "\"owner_device_id\":\"spoofed_evil_dev\",\"secret\":\"\"}";
    memset(acRefOut, 0, sizeof(acRefOut));
    ASSERT_EQ_INT(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acEdit, strlen(acEdit),
                                          acRefOut, sizeof(acRefOut)),
                  DM_OK);
    ASSERT_TRUE(0 == strcmp(acRefOut, "vref_bf1020_1"));
  }
  bf402_drain_db();

  ASSERT_EQ_INT(dm_fs_read_file(acStorePath, 0u, &pcStoreAfter, &uStoreAfterLen), DM_OK);
  ASSERT_EQ_INT(uStoreAfterLen, uStoreBeforeLen);
  ASSERT_EQ_INT(memcmp(pcStoreBefore, pcStoreAfter, uStoreBeforeLen), 0);
  dm_free(pcStoreBefore);
  dm_free(pcStoreAfter);

  memset(&stMeta, 0, sizeof(stMeta));
  ASSERT_EQ_INT(gate_vault_fetch_meta("vref_bf1020_1", &stMeta), DM_OK);
  ASSERT_TRUE(0 == strcmp(stMeta.acScope, "api.v2.example.com"));
  ASSERT_TRUE(0 == strcmp(stMeta.acUsername, "new_user"));
  ASSERT_TRUE(0 == strcmp(stMeta.acNote, "updated_note"));
  ASSERT_TRUE(0 == strcmp(stMeta.acSecretKind, "api_token"));
  ASSERT_TRUE(0 == strcmp(stMeta.acOwnerDeviceID, "dev_bf1020_owner"));
  ASSERT_TRUE(0 != strcmp(stMeta.acOwnerDeviceID, "spoofed_evil_dev"));
  ASSERT_TRUE(0 == strcmp(stMeta.acMetaJson, "{\"env\":\"prod\"}"));
  ASSERT_EQ_INT(stMeta.bHasLocalSecret, DM_TRUE);

  /* Omitted /scope preserves existing scope instead of wiping it to "" */
  {
    char acKeepScope[] = "{\"ref_id\":\"vref_bf1020_1\",\"username\":\"new_user\","
                         "\"note\":\"updated_note_keep_scope\",\"secret\":\"\"}";
    memset(acRefOut, 0, sizeof(acRefOut));
    ASSERT_EQ_INT(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acKeepScope,
                                          strlen(acKeepScope), acRefOut, sizeof(acRefOut)),
                  DM_OK);
  }
  bf402_drain_db();
  memset(&stMeta, 0, sizeof(stMeta));
  ASSERT_EQ_INT(gate_vault_fetch_meta("vref_bf1020_1", &stMeta), DM_OK);
  ASSERT_TRUE(0 == strcmp(stMeta.acScope, "api.v2.example.com"));
  ASSERT_TRUE(0 == strcmp(stMeta.acNote, "updated_note_keep_scope"));
  ASSERT_TRUE(0 == strcmp(stMeta.acOwnerDeviceID, "dev_bf1020_owner"));

  memset(astList, 0, sizeof(astList));
  ASSERT_EQ_INT(gate_vault_list_meta(NULL, astList, 8u, &u32Cnt), DM_OK);
  ASSERT_EQ_INT(u32Cnt, 1);
  ASSERT_TRUE(0 == strcmp(astList[0].acScope, "api.v2.example.com"));
  ASSERT_TRUE(0 == strcmp(astList[0].acUsername, "new_user"));
  ASSERT_TRUE(0 == strcmp(astList[0].acNote, "updated_note_keep_scope"));
  ASSERT_TRUE(0 == strcmp(astList[0].acSecretKind, "api_token"));
  ASSERT_TRUE(0 == strcmp(astList[0].acOwnerDeviceID, "dev_bf1020_owner"));

  memset(acSec, 0, sizeof(acSec));
  ASSERT_EQ_INT(gate_vault_fetch_for_fill("vref_bf1020_1", acSec, sizeof(acSec), &uSecLen), DM_OK);
  ASSERT_TRUE(0 == strcmp(acSec, "ORIG_SECRET_BF1020_KEEP!"));
  dm_crypto_zero(acSec, sizeof(acSec));

  /* Verify metadata update + original owner + original secret survive store reload */
  bf_svc_sec_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_svc_sec_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stMeta, 0, sizeof(stMeta));
  ASSERT_EQ_INT(gate_vault_fetch_meta("vref_bf1020_1", &stMeta), DM_OK);
  ASSERT_TRUE(0 == strcmp(stMeta.acScope, "api.v2.example.com"));
  ASSERT_TRUE(0 == strcmp(stMeta.acUsername, "new_user"));
  ASSERT_TRUE(0 == strcmp(stMeta.acNote, "updated_note_keep_scope"));
  ASSERT_TRUE(0 == strcmp(stMeta.acSecretKind, "api_token"));
  ASSERT_TRUE(0 == strcmp(stMeta.acOwnerDeviceID, "dev_bf1020_owner"));
  ASSERT_TRUE(0 == strcmp(stMeta.acMetaJson, "{\"env\":\"prod\"}"));
  memset(acSec, 0, sizeof(acSec));
  ASSERT_EQ_INT(gate_vault_fetch_for_fill("vref_bf1020_1", acSec, sizeof(acSec), &uSecLen), DM_OK);
  ASSERT_TRUE(0 == strcmp(acSec, "ORIG_SECRET_BF1020_KEEP!"));
  dm_crypto_zero(acSec, sizeof(acSec));

  /* (d) Existing ref_id + non-empty new secret -> DM_OK, secret rotated cleanly */
  {
    char acRotate[] = "{\"ref_id\":\"vref_bf1020_1\",\"scope\":\"api.v2.example.com\","
                      "\"username\":\"new_user\",\"note\":\"rotated_note\","
                      "\"secret_kind\":\"api_token\",\"secret\":\"ROTATED_SECRET_BF1020_NEW!\"}";
    memset(acRefOut, 0, sizeof(acRefOut));
    ASSERT_EQ_INT(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acRotate, strlen(acRotate),
                                          acRefOut, sizeof(acRefOut)),
                  DM_OK);
    ASSERT_TRUE(0 == strcmp(acRefOut, "vref_bf1020_1"));
  }
  bf402_drain_db();

  memset(&stMeta, 0, sizeof(stMeta));
  ASSERT_EQ_INT(gate_vault_fetch_meta("vref_bf1020_1", &stMeta), DM_OK);
  ASSERT_TRUE(0 == strcmp(stMeta.acNote, "rotated_note"));
  memset(acSec, 0, sizeof(acSec));
  ASSERT_EQ_INT(gate_vault_fetch_for_fill("vref_bf1020_1", acSec, sizeof(acSec), &uSecLen), DM_OK);
  ASSERT_TRUE(0 == strcmp(acSec, "ROTATED_SECRET_BF1020_NEW!"));
  dm_crypto_zero(acSec, sizeof(acSec));

  /* (e) Locked vault rejects empty-secret metadata-only update with BF_SEC_E_VAULT_LOCKED */
  gate_vault_unmount_account();
  {
    char acLocked[] = "{\"ref_id\":\"vref_bf1020_1\",\"note\":\"locked_attempt\",\"secret\":\"\"}";
    memset(acRefOut, 0, sizeof(acRefOut));
    ASSERT_EQ_INT(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acLocked, strlen(acLocked),
                                          acRefOut, sizeof(acRefOut)),
                  BF_SEC_E_VAULT_LOCKED);
  }

  bf_svc_sec_fini();
  bf_test_vault_fini();
  bf_svc_sync_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] BF-1020 vault empty-secret metadata-only update (4 cases + reload + rotate)\n");
}

int main(int argc, char **argv)
{
  const char *pcCase = NULL;
  int i = 0;

  for (i = 1; i < argc; i++)
  {
    if (0 == strncmp(argv[i], "--case=", 7u))
    {
      pcCase = argv[i] + 7u;
    }
  }

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  if ((NULL == pcCase) || (0 == strcmp(pcCase, "concurrent_cas_answer")))
  {
    test_tc_svc_014_concurrent_cas_and_restart();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "23_dangerous_blacklist_norm")))
  {
    test_tc_svc_015_dangerous_blacklist();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "delegate_no_always")))
  {
    test_tc_svc_016_delegate_no_always();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "sensitive_0x04_and_x25519_envelope")))
  {
    test_tc_svc_017_sensitive_and_x25519();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bot_token_const_eq")) ||
      (0 == strcmp(pcCase, "vault_backend_switch")))
  {
    test_tc_svc_018_and_032_token_and_backend();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf364_sec_sync_digest_live_uids")))
  {
    test_bf364_sec_sync_digest_live_uids();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf402_open_kind_unified_lifecycle")))
  {
    test_bf402_open_kind_and_unified_lifecycle();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "p1_w5_large_payload_16k")))
  {
    test_p1_w5_large_payload_and_answer_16k();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "w7_token_512")))
  {
    test_tc_w7_575_l1_14_token_512_and_is_active();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf618_heterogeneous_uid_remap")))
  {
    test_bf618_sec_sync_heterogeneous_uid_remap();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "t2_sec_sync_orphan_no_warn_spam")))
  {
    test_t2_sec_sync_orphan_no_warn_spam();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "b1new05_vault_meta_sync")))
  {
    test_tc_b1new05_vault_meta_sync_zero_plaintext();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf1020_vault_empty_secret_meta_update")))
  {
    test_bf1020_vault_empty_secret_meta_update();
  }

  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("[OK] test_svc_gate all passed (leaked_bytes=0)\n");
  return 0;
}
