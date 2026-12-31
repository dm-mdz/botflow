/**
 ******************************************************************************
 * @file    test_bf715_vault_perm.c
 * @brief   BF-715 Unit & Integration Test:
 *          1) Atomic Migration #13 (PRAGMA table_info + BEGIN IMMEDIATE +
 *             exact <mcp_profile:all>/<mcp_tools:...vault...> parser + rollback/retry +
 *             idempotent reboot preserving revocations);
 *          2) Local RPC 5898/5899/5900 (0..3 validation, independent masked toggles,
 *             M4 sec_audit_log grant/update/revoke);
 *          3) MCP tools/list & tools/call across all 4 mask states (0/1/2/3) for
 *             both Worker (even with <mcp_profile:all><mcp_tools:vault>) and Director,
 *             0 plaintext leakage, M4 vault_term_fill/vault_browser_fill/vault_fill_denied;
 *          4) Strict MCP no-write 403 on botflow_bot_create/update/worker_spawn +
 *             M4 vault_perm_mcp_denied;
 *          5) Ephemeral worker spawn child_mask = req & parent_mask (0 escalation).
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/link_http.h>
#include <dm/mem.h>
#include "../../common/bf_test_vault_helper.h"

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/mcp_server/bf_api_mcp.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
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

static const char *g_pcSecretPlain = "Sup3r$ecretBF715!";

typedef struct bf715_env
{
  int64 i64ProjID;
  int64 i64DirBot;
  int64 i64WorkerBot;
  uint64 u64FakeMonoMs;
  bool_t bAsyncDone;
  int iAsyncRc;
  int64 i64AsyncID;
  uint32 u32AsyncMask;
  char acRespJson[16384];
  size_t uRespLen;
} bf715_env_st;

static bf715_env_st g_stE;

typedef struct http_cli_ctx
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  dm_timer_st stTimer;
  char *pcReq;
  size_t uReqLen;
  char acResp[65536];
  size_t uRespLen;
  int iHttpStatus;
  char acBody[60000];
  size_t uBodyLen;
  bool_t bDone;
  int iErr;
} http_cli_ctx_st;

static void cli_on_close(dm_io dm_handle_st *pstH)
{
  (void)pstH;
}

static void cli_finish(dm_io http_cli_ctx_st *pstC)
{
  if (DM_TRUE == pstC->bDone)
    return;
  pstC->bDone = DM_TRUE;
  (void)dm_timer_stop(&pstC->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
  }
  if (!dm_is_closing((dm_handle_st *)&pstC->stTimer))
    dm_close((dm_handle_st *)&pstC->stTimer, cli_on_close);
  dm_stop(dm_default_loop());
}

static void cli_on_timeout(dm_io dm_timer_st *pstT)
{
  http_cli_ctx_st *pstC = container_of(pstT, http_cli_ctx_st, stTimer);
  pstC->iErr = DM_TIMEOUT;
  cli_finish(pstC);
}

static void cli_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstBuf)
{
  (void)pstH;
  (void)uSug;
  pstBuf->base = (char *)dm_malloc_tag(4096u, BF_MEM_TAG_HTTP);
  pstBuf->len = (NULL != pstBuf->base) ? 4096u : 0u;
}

static void cli_try_parse_http(dm_io http_cli_ctx_st *pstC)
{
  char *pcHdrEnd = strstr(pstC->acResp, "\r\n\r\n");
  size_t uHdrBytes = 0u;
  size_t uBodyAvail = 0u;
  const char *pcCL = NULL;
  long lCL = -1;

  if (NULL == pcHdrEnd)
    return;
  (void)sscanf(pstC->acResp, "HTTP/1.%*d %d", &pstC->iHttpStatus);
  uHdrBytes = (size_t)((pcHdrEnd + 4) - pstC->acResp);
  uBodyAvail = pstC->uRespLen - uHdrBytes;
  pcCL = strstr(pstC->acResp, "Content-Length:");
  if (NULL == pcCL)
    pcCL = strstr(pstC->acResp, "content-length:");
  if ((NULL != pcCL) && (pcCL < pcHdrEnd))
    lCL = strtol(pcCL + 15, NULL, 10);
  if ((lCL >= 0) && (uBodyAvail >= (size_t)lCL))
  {
    size_t uCopy =
        ((size_t)lCL < (sizeof(pstC->acBody) - 1u)) ? (size_t)lCL : (sizeof(pstC->acBody) - 1u);
    if (uCopy > 0u)
      memcpy(pstC->acBody, pstC->acResp + uHdrBytes, uCopy);
    pstC->acBody[uCopy] = '\0';
    pstC->uBodyLen = uCopy;
    cli_finish(pstC);
  }
}

static void cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                        dm_in const dm_buf_st *pstBuf)
{
  http_cli_ctx_st *pstC = container_of((dm_tcp_st *)pstS, http_cli_ctx_st, stTcp);
  if (nRead > 0)
  {
    size_t uAvail = (sizeof(pstC->acResp) - 1u) - pstC->uRespLen;
    size_t uCopy = ((size_t)nRead < uAvail) ? (size_t)nRead : uAvail;
    if (uCopy > 0u)
    {
      memcpy(pstC->acResp + pstC->uRespLen, pstBuf->base, uCopy);
      pstC->uRespLen += uCopy;
      pstC->acResp[pstC->uRespLen] = '\0';
    }
    cli_try_parse_http(pstC);
  }
  else if (nRead < 0)
  {
    cli_finish(pstC);
  }
  if (NULL != pstBuf->base)
    dm_free_tag(pstBuf->base);
}

static void cli_on_write(dm_io dm_write_st *pstReq, dm_in int iStatus)
{
  http_cli_ctx_st *pstC = container_of(pstReq, http_cli_ctx_st, stWrite);
  if (0 != iStatus)
  {
    pstC->iErr = DM_FAILD;
    cli_finish(pstC);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read);
}

static void cli_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  http_cli_ctx_st *pstC = container_of(pstReq, http_cli_ctx_st, stConn);
  dm_buf_st stB;
  if (0 != iStatus)
  {
    pstC->iErr = DM_FAILD;
    cli_finish(pstC);
    return;
  }
  stB.base = pstC->pcReq;
  stB.len = pstC->uReqLen;
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, cli_on_write);
}

static int http_post_mcp(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                         dm_out int *piStatusOut, dm_out char *pcRespOut, dm_in size_t uRespCap)
{
  http_cli_ctx_st *pstC = (http_cli_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  struct sockaddr_in stAddr;
  size_t uBLen = strlen(pcBody);
  char *pcReq = NULL;
  int iReqLen = 0;
  int iRc = DM_OK;

  if (NULL == pstC)
    return DM_ALLOC;
  pcReq = (char *)dm_malloc_tag(uBLen + 512u, BF_MEM_TAG_HTTP);
  if (NULL == pcReq)
  {
    dm_free_tag(pstC);
    return DM_ALLOC;
  }
  iReqLen = snprintf(pcReq, uBLen + 512u,
                     "POST /mcp HTTP/1.1\r\n"
                     "Host: 127.0.0.1:%u\r\n"
                     "Authorization: Bearer %s\r\n"
                     "Content-Type: application/json\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n\r\n%s",
                     (unsigned)u16Port, pcTok, uBLen, pcBody);
  pstC->pcReq = pcReq;
  pstC->uReqLen = (size_t)iReqLen;

  (void)dm_tcp_init(dm_default_loop(), &pstC->stTcp);
  (void)dm_timer_init(dm_default_loop(), &pstC->stTimer);
  (void)dm_timer_start(&pstC->stTimer, cli_on_timeout, 5000u, 0u);
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_connect(&pstC->stConn, &pstC->stTcp, (const struct sockaddr *)&stAddr,
                       cli_on_connect);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);

  *piStatusOut = pstC->iHttpStatus;
  if ((NULL != pcRespOut) && (uRespCap > 0u))
  {
    size_t uCopy = (pstC->uBodyLen < (uRespCap - 1u)) ? pstC->uBodyLen : (uRespCap - 1u);
    if (uCopy > 0u)
      memcpy(pcRespOut, pstC->acBody, uCopy);
    pcRespOut[uCopy] = '\0';
  }
  iRc = pstC->iErr;
  dm_free_tag(pcReq);
  dm_free_tag(pstC);
  return iRc;
}

static void auto_deny_vault_card_cb(dm_io dm_timer_st *pstT)
{
  bf_sec_todo_item_st astTodos[8];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  (void)pstT;
  memset(astTodos, 0, sizeof(astTodos));
  if (DM_OK == gate_todo_list(0, "pending", astTodos, 8u, &u32Cnt))
  {
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (0 == strcmp(astTodos[u32I].acKind, "vault_grant_card"))
      {
        bf_sec_todo_cas_ans_st stAns;
        memset(&stAns, 0, sizeof(stAns));
        stAns.pcTodoID = astTodos[u32I].acTodoID;
        stAns.pcAction = "deny";
        stAns.pcAnswerJson = "{\"action\":\"deny\"}";
        stAns.pcNote = "test_deny";
        stAns.bIsHuman = DM_TRUE;
        (void)gate_todo_answer_cas(&stAns);
      }
    }
  }
}

static int http_post_mcp_auto_deny(dm_in uint16 u16Port, dm_in const char *pcTok,
                                   dm_in const char *pcBody, dm_out int *piStatusOut,
                                   dm_out char *pcRespOut, dm_in size_t uRespCap)
{
  dm_timer_st stDenyT;
  int iRc = DM_OK;

  (void)dm_timer_init(dm_default_loop(), &stDenyT);
  (void)dm_timer_start(&stDenyT, auto_deny_vault_card_cb, 40u, 40u);
  iRc = http_post_mcp(u16Port, pcTok, pcBody, piStatusOut, pcRespOut, uRespCap);
  (void)dm_timer_stop(&stDenyT);
  if (!dm_is_closing((dm_handle_st *)&stDenyT))
    dm_close((dm_handle_st *)&stDenyT, cli_on_close);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  return iRc;
}

static void stop_timer_cb(dm_io dm_timer_st *pstT)
{
  (void)pstT;
  dm_stop(dm_default_loop());
}

static void run_loop_ms(dm_in uint64 u64Ms)
{
  dm_timer_st stT;
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, stop_timer_cb, u64Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  if (!dm_is_closing((dm_handle_st *)&stT))
    dm_close((dm_handle_st *)&stT, cli_on_close);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void wait_async(dm_io bf715_env_st *pstE)
{
  int iGuard = 0;
  while ((DM_FALSE == pstE->bAsyncDone) && (iGuard < 200))
  {
    run_loop_ms(10u);
    iGuard++;
  }
}

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstProj,
                            dm_io void *pvUser)
{
  bf715_env_st *pstE = (bf715_env_st *)pvUser;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = (NULL != pstProj) ? pstProj->i64ID : 0;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_role_id(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid,
                       dm_io void *pvUser)
{
  bf715_env_st *pstE = (bf715_env_st *)pvUser;
  (void)pcUid;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = i64ID;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                           dm_io void *pvUser)
{
  bf715_env_st *pstE = (bf715_env_st *)pvUser;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = (NULL != pstOut) ? pstOut->i64BotID : 0;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_worker_spawned(dm_in int iRc, dm_in const bf_chat_worker_spawn_out_st *pstOut,
                              dm_io void *pvUser)
{
  bf715_env_st *pstE = (bf715_env_st *)pvUser;
  pstE->iAsyncRc = iRc;
  pstE->i64AsyncID = (NULL != pstOut) ? pstOut->stBot.i64ID : 0;
  pstE->u32AsyncMask = (NULL != pstOut) ? pstOut->stBot.u32VaultFillMask : 0u;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                        dm_io void *pvUser)
{
  bf715_env_st *pstE = (bf715_env_st *)pvUser;
  size_t uCopy =
      (uRespLen < (sizeof(pstE->acRespJson) - 1u)) ? uRespLen : (sizeof(pstE->acRespJson) - 1u);
  pstE->iAsyncRc = iRc;
  if ((NULL != pcRespJson) && (uCopy > 0u))
    memcpy(pstE->acRespJson, pcRespJson, uCopy);
  pstE->acRespJson[uCopy] = '\0';
  pstE->uRespLen = uCopy;
  pstE->bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static int call_local_rpc(dm_in uint32 u32LinkID, dm_in const char *pcReqJson)
{
  int iRc = DM_OK;
  g_stE.bAsyncDone = DM_FALSE;
  g_stE.iAsyncRc = DM_FAILD;
  g_stE.acRespJson[0] = '\0';
  g_stE.uRespLen = 0u;
  iRc = bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, u32LinkID, pcReqJson, strlen(pcReqJson),
                                        on_rpc_done, &g_stE);
  if (DM_OK != iRc)
    return iRc;
  wait_async(&g_stE);
  return g_stE.iAsyncRc;
}

static int create_bot_with_prompt(dm_in int64 i64ProjID, dm_in const char *pcName,
                                  dm_in const char *pcPrompt, dm_in uint32 u32Mask,
                                  dm_out int64 *pi64BotOut)
{
  bf_chat_role_st stR;
  bf_chat_bot_create_in_st stB;
  int64 i64RoleID = 0;

  memset(&stR, 0, sizeof(stR));
  stR.i64ProjID = i64ProjID;
  snprintf(stR.acName, sizeof(stR.acName), "%sRole", pcName);
  snprintf(stR.acRolePrompt, sizeof(stR.acRolePrompt), "%s", pcPrompt);
  g_stE.bAsyncDone = DM_FALSE;
  ASSERT_EQ(bf_chat_role_upsert(&stR, on_role_id, &g_stE), DM_OK);
  wait_async(&g_stE);
  ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
  i64RoleID = g_stE.i64AsyncID;

  memset(&stB, 0, sizeof(stB));
  stB.i64ProjID = i64ProjID;
  stB.pcName = pcName;
  stB.i64RoleID = i64RoleID;
  stB.pcVendor = "agy";
  stB.pcExecDeviceID = "local";
  stB.u32VaultFillMask = u32Mask;
  g_stE.bAsyncDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_created, &g_stE), DM_OK);
  wait_async(&g_stE);
  ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
  *pi64BotOut = g_stE.i64AsyncID;
  return 0;
}

typedef struct audit_cnt_job
{
  const char *pcAction;
  int64 i64BotID;
  int64 i64Count;
  bool_t bDone;
} audit_cnt_job_st;

static int audit_cnt_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  audit_cnt_job_st *pstJ = (audit_cnt_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc =
      dm_db_prep(pstDb, "SELECT COUNT(*) FROM sec_audit_log WHERE action=?1 AND bot_id=?2;", &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_text(pstS, 1, pstJ->pcAction, -1);
  (void)dm_db_bind_int64(pstS, 2, pstJ->i64BotID);
  if (DM_DB_ROW == dm_db_step(pstS))
    pstJ->i64Count = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}

static void audit_cnt_done(dm_in int iRc, dm_io void *pvUser)
{
  audit_cnt_job_st *pstJ = (audit_cnt_job_st *)pvUser;
  (void)iRc;
  pstJ->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static int64 count_audit_rows(dm_in const char *pcAction, dm_in int64 i64BotID)
{
  audit_cnt_job_st stJ;
  int iGuard = 0;

  /* Wait briefly for async sec_audit_log writes queued on DB thread to drain */
  run_loop_ms(30u);
  memset(&stJ, 0, sizeof(stJ));
  stJ.pcAction = pcAction;
  stJ.i64BotID = i64BotID;
  if (DM_OK != dm_db_submit(audit_cnt_db_job, audit_cnt_done, &stJ))
    return -1;
  while ((DM_FALSE == stJ.bDone) && (iGuard < 100))
  {
    run_loop_ms(10u);
    iGuard++;
  }
  return stJ.i64Count;
}

static bool_t hook_is_manager(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  bf715_env_st *pstE = (bf715_env_st *)pvUser;
  return ((i64ProjID == pstE->i64ProjID) && (i64BotID == pstE->i64DirBot)) ? DM_TRUE : DM_FALSE;
}

static uint64 hook_mono_ms(dm_io void *pvUser)
{
  bf715_env_st *pstE = (bf715_env_st *)pvUser;
  pstE->u64FakeMonoMs += 10u;
  return pstE->u64FakeMonoMs;
}

/* ======================== Case 1: Atomic Migration #13 ======================== */

static int test_migration_v13(void)
{
  char acDir[256];
  char acDbPath[320];
  dm_db_st *pstDb = NULL;
  dm_stmt_st *pstS = NULL;
  int64 ai64Masks[6];
  int iRc = DM_OK;
  int iIdx = 0;

  /* Exact tag parser unit assertions */
  ASSERT_EQ(bf_chat__legacy_role_prompt_had_vault_tag("<mcp_profile:all>"), DM_TRUE);
  ASSERT_EQ(bf_chat__legacy_role_prompt_had_vault_tag("intro <mcp_profile: ALL > tail"), DM_TRUE);
  ASSERT_EQ(bf_chat__legacy_role_prompt_had_vault_tag("<mcp_tools:term,vault>"), DM_TRUE);
  ASSERT_EQ(bf_chat__legacy_role_prompt_had_vault_tag("<mcp_tools:git; VAULT | browser>"), DM_TRUE);
  ASSERT_EQ(
      bf_chat__legacy_role_prompt_had_vault_tag("<mcp_tools:term> never touch password vault"),
      DM_FALSE);
  ASSERT_EQ(bf_chat__legacy_role_prompt_had_vault_tag("plain prose mentioning vault secret"),
            DM_FALSE);
  ASSERT_EQ(bf_chat__legacy_role_prompt_had_vault_tag("<mcp_tools:vaulted>"), DM_FALSE);
  ASSERT_EQ(bf_chat__legacy_role_prompt_had_vault_tag("<mcp_profile:qa>"), DM_FALSE);
  ASSERT_EQ(bf_chat__legacy_role_prompt_had_vault_tag("<mcp_tools:vault"), DM_FALSE);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf715_mig13", acDir, sizeof(acDir)), DM_OK);
  snprintf(acDbPath, sizeof(acDbPath), "%s/mig13.db", acDir);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  pstDb = dm_db_init_handle();
  ASSERT_TRUE(NULL != pstDb);

  /* Create pre-v13 chat_role & chat_bot tables (WITHOUT vault_fill_mask column) */
  ASSERT_EQ(dm_db_exec(pstDb,
                       "CREATE TABLE chat_role (id INTEGER PRIMARY KEY, role_prompt TEXT NOT NULL);"
                       "CREATE TABLE chat_bot (id INTEGER PRIMARY KEY, role_id INTEGER NOT NULL);"
                       "INSERT INTO chat_role (id, role_prompt) VALUES"
                       "  (1, 'Ops <mcp_profile:all>'),"
                       "  (2, 'Sec <mcp_tools:term,vault>'),"
                       "  (3, '<mcp_tools:term> never touch password vault'),"
                       "  (4, 'plain prose mentioning vault secret'),"
                       "  (5, 'QA <mcp_profile:qa>');"
                       "INSERT INTO chat_bot (id, role_id) VALUES"
                       "  (101, 1), (102, 2), (103, 3), (104, 4), (105, 5);"),
            DM_OK);

  /* Inject DB error during UPDATE -> MUST atomically rollback ALTER TABLE too! */
  ASSERT_EQ(dm_db_exec(pstDb, "CREATE TRIGGER trg_fail_v13 BEFORE UPDATE ON chat_bot "
                              "BEGIN SELECT RAISE(ABORT, 'inject_v13_fail'); END;"),
            DM_OK);
  iRc = bf_chat__migrate_vault_fill_v13_init(pstDb);
  ASSERT_TRUE(DM_OK != iRc);

  /* Confirm column does NOT exist after atomic rollback */
  ASSERT_EQ(dm_db_prep(pstDb, "PRAGMA table_info(chat_bot);", &pstS), DM_OK);
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    ASSERT_TRUE(0 != strcmp(dm_db_col_text(pstS, 1), "vault_fill_mask"));
  }
  dm_db_finalize(pstS);
  pstS = NULL;

  /* Drop injected trigger -> retry MUST succeed cleanly */
  ASSERT_EQ(dm_db_exec(pstDb, "DROP TRIGGER trg_fail_v13;"), DM_OK);
  ASSERT_EQ(bf_chat__migrate_vault_fill_v13_init(pstDb), DM_OK);

  memset(ai64Masks, 0, sizeof(ai64Masks));
  ASSERT_EQ(dm_db_prep(pstDb, "SELECT id, vault_fill_mask FROM chat_bot ORDER BY id ASC;", &pstS),
            DM_OK);
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    ai64Masks[iIdx++] = dm_db_col_int64(pstS, 1);
  }
  dm_db_finalize(pstS);
  pstS = NULL;
  ASSERT_EQ(iIdx, 5);
  ASSERT_EQ(ai64Masks[0], 3);
  ASSERT_EQ(ai64Masks[1], 3);
  ASSERT_EQ(ai64Masks[2], 0);
  ASSERT_EQ(ai64Masks[3], 0);
  ASSERT_EQ(ai64Masks[4], 0);

  /* Revoke bot 101 to 0, re-run migration (simulated reboot) -> MUST NOT re-grant! */
  ASSERT_EQ(dm_db_exec(pstDb, "UPDATE chat_bot SET vault_fill_mask = 0 WHERE id = 101;"), DM_OK);
  ASSERT_EQ(bf_chat__migrate_vault_fill_v13_init(pstDb), DM_OK);
  ASSERT_EQ(dm_db_prep(pstDb, "SELECT vault_fill_mask FROM chat_bot WHERE id = 101;", &pstS),
            DM_OK);
  ASSERT_EQ(dm_db_step(pstS), DM_DB_ROW);
  ASSERT_EQ(dm_db_col_int64(pstS, 0), 0);
  dm_db_finalize(pstS);

  dm_set_init_phase(DM_FALSE);
  dm_db_close();
  run_loop_ms(20u);
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] Case 1: Atomic Migration #13 (exact parser + rollback/retry + reboot "
         "idempotent)\n");
  return 0;
}

/* ======================== Case 2-5: Full Stack Runtime ======================== */

static int test_full_stack_vault_perm(void)
{
  char acDir[256];
  char acDbPath[320];
  char acWorkDir[320];
  char acTokDir[128];
  char acTokWorker[128];
  char acRefID[96];
  char acReq[1024];
  char acResp[60000];
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_api_mcp_opt_st stMcpOpt;
  bf_tool_term_open_req_st stTermReq;
  bf_tool_term_info_st stTermInfo;
  uint16 u16Port = 0u;
  int iHttp = 0;
  int iRc = DM_OK;
  int iTry = 0;

  memset(&g_stE, 0, sizeof(g_stE));
  g_stE.u64FakeMonoMs = 100000ull;
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf715_full", acDir, sizeof(acDir)), DM_OK);
  snprintf(acWorkDir, sizeof(acWorkDir), "%s/ws", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acWorkDir, 0700), DM_OK);
  snprintf(acDbPath, sizeof(acDbPath), "%s/core.db", acDir);

  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_proc_init(NULL), DM_OK);

  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ(bf_test_vault_unlock(acDir), DM_OK);

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "local";
  stWsHooks.pcLocalOs = "mac";
  stWsHooks.pcBackupDir = acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "local";
  stChatHooks.pfIsManagerBot = hook_is_manager;
  stChatHooks.pvUser = &g_stE;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);
  ASSERT_EQ(bf_biz_tool_migrate_db(dm_db_init_handle()), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "local";
  stClOpt.pcLocalName = "Mac";
  stClOpt.pcLocalOs = "mac";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = 20u;
  stClOpt.pcLocalHarnessesJson = "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\"}]";
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "local";
  stRpcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Create project */
  {
    bf_ws_proj_create_req_st stPR;
    memset(&stPR, 0, sizeof(stPR));
    stPR.pcName = "BF715Proj";
    stPR.pcWorkDir = acWorkDir;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64ProjID = g_stE.i64AsyncID;
  }

  /* Seed isolated vault secret via sensitive frame */
  {
    uint8 au8Pay[512];
    int iPLen = snprintf((char *)au8Pay, sizeof(au8Pay),
                         "{\"scope\":\"https://example.com\",\"username\":\"alice\","
                         "\"secret\":\"%s\",\"note\":\"bf715\"}",
                         g_pcSecretPlain);
    ASSERT_TRUE(iPLen > 0);
    acRefID[0] = '\0';
    ASSERT_EQ(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, (size_t)iPLen, acRefID,
                                      sizeof(acRefID)),
              DM_OK);
    ASSERT_TRUE('\0' != acRefID[0]);
  }

  /* Create Director (mask=0) and Worker with <mcp_profile:all><mcp_tools:vault> (mask=0!) */
  ASSERT_EQ(create_bot_with_prompt(g_stE.i64ProjID, "Director", "Director <mcp_profile:all>", 0u,
                                   &g_stE.i64DirBot),
            0);
  ASSERT_EQ(create_bot_with_prompt(g_stE.i64ProjID, "Worker",
                                   "Worker <mcp_profile:all> <mcp_tools:vault>", 0u,
                                   &g_stE.i64WorkerBot),
            0);

  /* Case 2: Local RPC 5899/5898/5900 validation + independent masked toggles + M4 audit */
  snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld,\"name\":\"BadMask1\",\"vault_fill_mask\":4}",
           (long long)g_stE.i64ProjID);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_CREATE, acReq), DM_INVALID);

  snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld,\"name\":\"BadMask2\",\"vault_fill_mask\":-1}",
           (long long)g_stE.i64ProjID);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_CREATE, acReq), DM_INVALID);

  snprintf(acReq, sizeof(acReq),
           "{\"proj_id\":%lld,\"name\":\"BadMask3\",\"vault_fill_mask\":\"all\"}",
           (long long)g_stE.i64ProjID);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_CREATE, acReq), DM_INVALID);

  snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"vault_fill_mask\":4}",
           (long long)g_stE.i64WorkerBot);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_UPDATE, acReq), DM_INVALID);

  /* 0 -> term=true -> 1 (grant audit) */
  snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"vault_fill_term\":true}",
           (long long)g_stE.i64WorkerBot);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_UPDATE, acReq), DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stE.acRespJson, "\"vault_fill_mask\":1"));
  ASSERT_TRUE(NULL != strstr(g_stE.acRespJson, "\"vault_fill_term\":true"));
  ASSERT_TRUE(NULL != strstr(g_stE.acRespJson, "\"vault_fill_browser\":false"));
  ASSERT_EQ(bf_chat_bot_get_vault_mask_cached(g_stE.i64WorkerBot), 1u);
  ASSERT_TRUE(count_audit_rows("grant", g_stE.i64WorkerBot) >= 1);

  /* 1 -> 2 swap (simultaneous add browser + remove term -> update audit) */
  snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"vault_fill_mask\":2}",
           (long long)g_stE.i64WorkerBot);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_UPDATE, acReq), DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stE.acRespJson, "\"vault_fill_mask\":2"));
  ASSERT_TRUE(count_audit_rows("update", g_stE.i64WorkerBot) >= 1);

  /* 2 -> term=true -> 3 */
  snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"vault_fill_term\":true}",
           (long long)g_stE.i64WorkerBot);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_UPDATE, acReq), DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stE.acRespJson, "\"vault_fill_mask\":3"));
  ASSERT_EQ(bf_chat_bot_get_vault_mask_cached(g_stE.i64WorkerBot), 3u);

  /* Name-only update MUST preserve mask=3 */
  snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"name\":\"WorkerRenamed\"}",
           (long long)g_stE.i64WorkerBot);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_UPDATE, acReq), DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stE.acRespJson, "\"vault_fill_mask\":3"));
  ASSERT_EQ(bf_chat_bot_get_vault_mask_cached(g_stE.i64WorkerBot), 3u);

  /* 3 -> term=false -> 2, then browser=false -> 0 (revoke audit) */
  snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"vault_fill_term\":false}",
           (long long)g_stE.i64WorkerBot);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_UPDATE, acReq), DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stE.acRespJson, "\"vault_fill_mask\":2"));

  snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"vault_fill_browser\":false}",
           (long long)g_stE.i64WorkerBot);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_UPDATE, acReq), DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stE.acRespJson, "\"vault_fill_mask\":0"));
  ASSERT_TRUE(count_audit_rows("revoke", g_stE.i64WorkerBot) >= 1);

  /* 5898 chat.bot.list emits vault_fill_mask / vault_fill_term / vault_fill_browser */
  snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)g_stE.i64ProjID);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_LIST, acReq), DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stE.acRespJson, "\"vault_fill_mask\":0"));
  ASSERT_TRUE(NULL != strstr(g_stE.acRespJson, "\"vault_fill_term\":false"));
  ASSERT_TRUE(NULL != strstr(g_stE.acRespJson, "\"vault_fill_browser\":false"));
  printf("  [PASS] Case 2: Local RPC 5898/5899/5900 validation + independent toggles + M4 audit\n");

  /* Start real HTTP MCP server */
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64DirBot, acTokDir, sizeof(acTokDir)), DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64WorkerBot, acTokWorker, sizeof(acTokWorker)),
            DM_OK);
  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(29000u + (uint16)((dm_hrtime() + (uint64)iTry * 41ull) % 10000ull));
    memset(&stMcpOpt, 0, sizeof(stMcpOpt));
    stMcpOpt.u16Port = u16Port;
    stMcpOpt.u32RateLimitPerSec = 200u;
    stMcpOpt.pfIsManagerBot = hook_is_manager;
    stMcpOpt.pfNowMonoMs = hook_mono_ms;
    stMcpOpt.pvUser = &g_stE;
    iRc = bf_api_mcp_start(&stMcpOpt);
    if (DM_OK == iRc)
      break;
  }
  ASSERT_EQ(iRc, DM_OK);

  /* Open real PTY terminal in project for term_write_secret test */
  memset(&stTermReq, 0, sizeof(stTermReq));
  memset(&stTermInfo, 0, sizeof(stTermInfo));
  stTermReq.i64ProjID = g_stE.i64ProjID;
  stTermReq.pcProgram = (0 == strcmp(dm_os_platform_tag(), "windows")) ? "cmd.exe" : "/bin/cat";
  stTermReq.pcCwd = acWorkDir;
  stTermReq.u16Cols = 80u;
  stTermReq.u16Rows = 24u;
  stTermReq.bPty = DM_TRUE;
  ASSERT_EQ(bf_biz_tool_term_open(&stTermReq, &stTermInfo), DM_OK);
  ASSERT_TRUE(stTermInfo.u32TermID > 0u);

  /* Case 3a: BF-750 mask=0 -> vault_list is CORE metadata-only (0 plaintext), fill tools gated by
   * runtime vault_grant_card (human deny -> 403 + vault_fill_denied audit) */
  ASSERT_EQ(http_post_mcp(u16Port, acTokWorker,
                          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{}}",
                          &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_sec_vault_list\""));
  ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_sec_vault_run\""));
  ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_tool_term_write_secret\""));
  ASSERT_TRUE(NULL != strstr(acResp, "\"botflow_browser_autofill\""));

  /* Director with mask=0 gets metadata-only vault_list (0 plaintext), runtime card on fill */
  ASSERT_EQ(http_post_mcp(u16Port, acTokDir,
                          "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_sec_vault_list\",\"arguments\":{}}}",
                          &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL != strstr(acResp, acRefID));
  ASSERT_TRUE(NULL == strstr(acResp, g_pcSecretPlain));

  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_tool_term_write_secret\","
           "\"arguments\":{\"term_id\":%u,\"ref_id\":\"%s\"}}}",
           (unsigned)stTermInfo.u32TermID, acRefID);
  ASSERT_EQ(http_post_mcp_auto_deny(u16Port, acTokWorker, acReq, &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 403);

  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_browser_autofill\","
           "\"arguments\":{\"expected_origin\":\"https://example.com\",\"ref_id\":\"%s\"}}}",
           acRefID);
  ASSERT_EQ(http_post_mcp_auto_deny(u16Port, acTokWorker, acReq, &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 403);
  ASSERT_TRUE(count_audit_rows("vault_fill_denied", g_stE.i64WorkerBot) >= 2);

  /* Case 3b (S1226-200321): legacy vault_fill_mask=1/2/3 MUST NOT bypass runtime approval cards;
   * role-agnostic 30m lease via vault_grant_card governs access instead (0 plaintext). */
  snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"vault_fill_mask\":1}",
           (long long)g_stE.i64WorkerBot);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_UPDATE, acReq), DM_OK);

  ASSERT_EQ(http_post_mcp(u16Port, acTokWorker,
                          "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_sec_vault_list\",\"arguments\":{}}}",
                          &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL != strstr(acResp, acRefID));
  ASSERT_TRUE(NULL == strstr(acResp, g_pcSecretPlain));

  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_tool_term_write_secret\","
           "\"arguments\":{\"term_id\":%u,\"ref_id\":\"%s\"}}}",
           (unsigned)stTermInfo.u32TermID, acRefID);
  ASSERT_EQ(http_post_mcp_auto_deny(u16Port, acTokWorker, acReq, &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 403);

  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_browser_autofill\","
           "\"arguments\":{\"expected_origin\":\"https://example.com\",\"ref_id\":\"%s\"}}}",
           acRefID);
  ASSERT_EQ(http_post_mcp_auto_deny(u16Port, acTokWorker, acReq, &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 403);

  /* Case 3c (S1226-200321): mask=3 STILL requires 30m lease; grant 30m lease -> 0-popup pass */
  snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"vault_fill_mask\":3}",
           (long long)g_stE.i64WorkerBot);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_UPDATE, acReq), DM_OK);
  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_browser_autofill\","
           "\"arguments\":{\"expected_origin\":\"https://example.com\",\"ref_id\":\"%s\"}}}",
           acRefID);
  ASSERT_EQ(http_post_mcp_auto_deny(u16Port, acTokWorker, acReq, &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 403);
  {
    bf_sec_vault_grant_req_st stGR;
    char acGid[65];
    char acBrowserGid[65];
    memset(&stGR, 0, sizeof(stGR));
    stGR.pcRefID = acRefID;
    stGR.i64BotID = g_stE.i64WorkerBot;
    stGR.pcUsageKind = "*";
    stGR.pcScopePattern = "*";
    stGR.pcMode = "lease";
    ASSERT_EQ(gate_vault_grant_set(&stGR, acGid, sizeof(acGid)), DM_OK);
    /* GAP-SEC-01: wildcard '*' grant must NOT authorize browser_autofill -> prompts & deny=403 */
    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_browser_autofill\","
             "\"arguments\":{\"expected_origin\":\"https://example.com\",\"ref_id\":\"%s\"}}}",
             acRefID);
    ASSERT_EQ(http_post_mcp_auto_deny(u16Port, acTokWorker, acReq, &iHttp, acResp, sizeof(acResp)),
              DM_OK);
    ASSERT_EQ(iHttp, 403);

    /* Concrete origin browser_autofill 30m lease -> 0-popup pass */
    stGR.pcUsageKind = "browser_autofill";
    stGR.pcScopePattern = "https://example.com";
    ASSERT_EQ(gate_vault_grant_set(&stGR, acBrowserGid, sizeof(acBrowserGid)), DM_OK);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorker, acReq, &iHttp, acResp, sizeof(acResp)), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_TRUE(NULL == strstr(acResp, g_pcSecretPlain));
    ASSERT_TRUE(count_audit_rows("vault_browser_fill", g_stE.i64WorkerBot) >= 1);

    snprintf(acReq, sizeof(acReq),
             "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_tool_term_write_secret\","
             "\"arguments\":{\"term_id\":%u,\"ref_id\":\"%s\"}}}",
             (unsigned)stTermInfo.u32TermID, acRefID);
    ASSERT_EQ(http_post_mcp(u16Port, acTokWorker, acReq, &iHttp, acResp, sizeof(acResp)), DM_OK);
    ASSERT_EQ(iHttp, 200);
    ASSERT_TRUE(NULL == strstr(acResp, g_pcSecretPlain));
    ASSERT_TRUE(count_audit_rows("vault_term_fill", g_stE.i64WorkerBot) >= 1);

    ASSERT_EQ(gate_vault_grant_revoke(acBrowserGid), DM_OK);
    ASSERT_EQ(gate_vault_grant_revoke(acGid), DM_OK);
  }

  /* Case 3d: after lease revoke (even with mask=3 or 0), autofill prompts & deny -> 403 */
  snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"vault_fill_mask\":0}",
           (long long)g_stE.i64WorkerBot);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_UPDATE, acReq), DM_OK);
  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_browser_autofill\","
           "\"arguments\":{\"expected_origin\":\"https://example.com\",\"ref_id\":\"%s\"}}}",
           acRefID);
  ASSERT_EQ(http_post_mcp_auto_deny(u16Port, acTokWorker, acReq, &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 403);
  printf("  [PASS] Case 3: S1226-200321 role-agnostic 30m lease (no static mask bypass) + 0 "
         "plaintext + M4 audit\n");

  /* Case 4: Strict MCP no-write 403 on bot_create / bot_update / worker_spawn */
  ASSERT_EQ(http_post_mcp(u16Port, acTokDir,
                          "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_bot_create\","
                          "\"arguments\":{\"name\":\"EvilBot\",\"vault_fill_mask\":3}}}",
                          &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 403);

  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_bot_update\","
           "\"arguments\":{\"bot_id\":%lld,\"vault_fill_term\":true}}}",
           (long long)g_stE.i64WorkerBot);
  ASSERT_EQ(http_post_mcp(u16Port, acTokDir, acReq, &iHttp, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iHttp, 403);

  ASSERT_EQ(http_post_mcp(u16Port, acTokDir,
                          "{\"jsonrpc\":\"2.0\",\"id\":22,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"botflow_worker_spawn\","
                          "\"arguments\":{\"name\":\"EvilWorker\",\"vault_fill_browser\":true}}}",
                          &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 403);
  ASSERT_TRUE(count_audit_rows("vault_perm_mcp_denied", g_stE.i64DirBot) >= 3);
  printf("  [PASS] Case 4: Strict MCP no-write 403 + M4 vault_perm_mcp_denied audit\n");

  /* Case 5: Ephemeral worker spawn mask <= parent_mask (0 escalation) */
  snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"vault_fill_mask\":1}", (long long)g_stE.i64DirBot);
  ASSERT_EQ(call_local_rpc(BF_RPC_CHAT_BOT_UPDATE, acReq), DM_OK);
  {
    bf_chat_worker_spawn_in_st stW;

    /* Default 0 -> child 0 */
    memset(&stW, 0, sizeof(stW));
    stW.i64CallerProjID = g_stE.i64ProjID;
    stW.i64ParentBotID = g_stE.i64DirBot;
    stW.pcLabel = "SubZero";
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_worker_spawn(&stW, on_worker_spawned, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    ASSERT_EQ(g_stE.u32AsyncMask, 0u);
    ASSERT_EQ(bf_chat_bot_get_vault_mask_cached(g_stE.i64AsyncID), 0u);

    /* Request 3 against parent 1 -> clamped to 1 (3 & 1) */
    memset(&stW, 0, sizeof(stW));
    stW.i64CallerProjID = g_stE.i64ProjID;
    stW.i64ParentBotID = g_stE.i64DirBot;
    stW.pcLabel = "SubClamp";
    stW.u32VaultFillMask = 3u;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_worker_spawn(&stW, on_worker_spawned, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    ASSERT_EQ(g_stE.u32AsyncMask, 1u);
    ASSERT_EQ(bf_chat_bot_get_vault_mask_cached(g_stE.i64AsyncID), 1u);

    /* Request 2 against parent 1 -> clamped to 0 (2 & 1, 0 escalation) */
    memset(&stW, 0, sizeof(stW));
    stW.i64CallerProjID = g_stE.i64ProjID;
    stW.i64ParentBotID = g_stE.i64DirBot;
    stW.pcLabel = "SubNoEsc";
    stW.u32VaultFillMask = 2u;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_chat_worker_spawn(&stW, on_worker_spawned, &g_stE), DM_OK);
    wait_async(&g_stE);
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    ASSERT_EQ(g_stE.u32AsyncMask, 0u);
    ASSERT_EQ(bf_chat_bot_get_vault_mask_cached(g_stE.i64AsyncID), 0u);
  }
  printf("  [PASS] Case 5: Ephemeral worker spawn child_mask = req & parent_mask (0 escalation)\n");

  (void)bf_biz_tool_term_close(stTermInfo.u32TermID);
  bf_api_mcp_stop();
  bf_api_local_rpc_fini();
  bf_svc_proc_fini();
  run_loop_ms(30u);
  bf_biz_cluster_fini();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_test_vault_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_link_fini();
  dm_db_close();
  run_loop_ms(50u);
  {
    int iD = 0;
    for (iD = 0; iD < 8; iD++)
      (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

int main(void)
{
  size_t uLeak = 0u;
  dm_set_loop_thread();
  dm_mem_tag_init();
  printf("[TEST] test_bf715_vault_perm start\n");
  if (0 != test_migration_v13())
    return 1;
  if (0 != test_full_stack_vault_perm())
    return 1;
  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[TEST] test_bf715_vault_perm ALL PASS (0 bytes leaked)\n");
  return 0;
}
