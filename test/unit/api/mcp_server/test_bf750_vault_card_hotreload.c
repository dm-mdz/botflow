/**
 ******************************************************************************
 * @file    test_bf750_vault_card_hotreload.c
 * @brief   BF-750 Unit & Integration Test:
 *          1) Zero-config tools/list exposure (CORE vault_list + VAULT_RUN default on standard
 *             bot, <mcp_no_vault_run> opt-out, 0 NULL schemas across all 9 sec/vault/term/exec);
 *          2) 32-slot BF_VAULT_APPROVAL_WAIT_MAX cap (33rd -> DM_BUSY) + timeout sweep +
 *             MCP disconnect cancel (0 UAF / 0 leak);
 *          3) Concurrent dual-device 4610 sec.todo.answer CAS single-winner;
 *          4) Runtime allow_once (2nd call re-prompts) + allow_bot (persists sec_vault_grant
 *             mode="always", 2nd call 0-popup 0-restart hot-reload) + deny -> HTTP 403.
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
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
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sec/bf_svc_sec_priv.h"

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

static const char *get_tmp_root(void)
{
  const char *pcT = getenv("TEMP");
  if ((NULL != pcT) && ('\0' != pcT[0]))
    return pcT;
  pcT = getenv("TMPDIR");
  if ((NULL != pcT) && ('\0' != pcT[0]))
    return pcT;
  return "/tmp";
}

typedef struct bf750_env
{
  int64 i64ProjID;
  int64 i64WorkerBot;
  int64 i64OptOutBot;
  uint64 u64MonoMs;
  bool_t bAsyncDone;
  int iAsyncRc;
  int64 i64AsyncID;
} bf750_env_st;

static bf750_env_st g_stE;

static uint64 hook_mono_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stE.u64MonoMs;
}

typedef struct http_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  dm_timer_st stTimer;
  char *pcReq;
  size_t uReqLen;
  char acRaw[65536];
  size_t uRawLen;
  char acBody[65536];
  size_t uBodyLen;
  int iHttpStatus;
  int iErr;
  bool_t bDone;
} http_cli_st;

static void cli_on_close(dm_io dm_handle_st *pstH)
{
  (void)pstH;
}

static void cli_finish(dm_io http_cli_st *pstC, dm_in int iErr)
{
  const char *pcSep = NULL;
  if (DM_TRUE == pstC->bDone)
    return;
  pstC->bDone = DM_TRUE;
  pstC->iErr = iErr;
  pstC->acRaw[pstC->uRawLen] = '\0';
  if (0 == strncmp(pstC->acRaw, "HTTP/1.", 7u))
  {
    const char *pcSp = strchr(pstC->acRaw, ' ');
    if (NULL != pcSp)
      pstC->iHttpStatus = (int)strtol(pcSp + 1, NULL, 10);
  }
  pcSep = strstr(pstC->acRaw, "\r\n\r\n");
  if (NULL != pcSep)
  {
    size_t uOff = (size_t)(pcSep - pstC->acRaw) + 4u;
    size_t uLen = (pstC->uRawLen > uOff) ? (pstC->uRawLen - uOff) : 0u;
    if (uLen >= sizeof(pstC->acBody))
      uLen = sizeof(pstC->acBody) - 1u;
    memcpy(pstC->acBody, pstC->acRaw + uOff, uLen);
    pstC->acBody[uLen] = '\0';
    pstC->uBodyLen = uLen;
  }
  (void)dm_timer_stop(&pstC->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTimer))
    dm_close((dm_handle_st *)&pstC->stTimer, cli_on_close);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
    dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
  dm_stop(dm_default_loop());
}

static void cli_on_timeout(dm_io dm_timer_st *pstT)
{
  http_cli_st *pstC = (http_cli_st *)((char *)pstT - offsetof(http_cli_st, stTimer));
  cli_finish(pstC, DM_TIMEOUT);
}

static void cli_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  *pstB = dm_buf_init((char *)dm_malloc_tag(4096u, BF_MEM_TAG_HTTP), 4096u);
}

static void cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB)
{
  http_cli_st *pstC = (http_cli_st *)((char *)pstS - offsetof(http_cli_st, stTcp));
  if (nRead > 0)
  {
    size_t uAvail = sizeof(pstC->acRaw) - 1u - pstC->uRawLen;
    size_t uCopy = ((size_t)nRead < uAvail) ? (size_t)nRead : uAvail;
    if (uCopy > 0u)
    {
      memcpy(pstC->acRaw + pstC->uRawLen, pstB->base, uCopy);
      pstC->uRawLen += uCopy;
    }
  }
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
  if (nRead < 0)
    cli_finish(pstC, (nRead == DM_EOF) ? DM_OK : DM_IO);
}

static void cli_on_write(dm_io dm_write_st *pstW, dm_in int iStatus)
{
  http_cli_st *pstC = (http_cli_st *)((char *)pstW - offsetof(http_cli_st, stWrite));
  if (0 != iStatus)
    cli_finish(pstC, DM_IO);
}

static void cli_on_connect(dm_io dm_connect_st *pstConn, dm_in int iStatus)
{
  http_cli_st *pstC = (http_cli_st *)((char *)pstConn - offsetof(http_cli_st, stConn));
  dm_buf_st stBuf;
  if (0 != iStatus)
  {
    cli_finish(pstC, DM_IO);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read);
  stBuf = dm_buf_init(pstC->pcReq, (unsigned int)pstC->uReqLen);
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stBuf, 1u, cli_on_write);
}

static void stop_timer_cb(dm_io dm_timer_st *pstT)
{
  (void)pstT;
  dm_stop(dm_default_loop());
}

static void pump_loop_ms(dm_in uint64 u64Ms)
{
  dm_timer_st stT;
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, stop_timer_cb, u64Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  if (!dm_is_closing((dm_handle_st *)&stT))
    dm_close((dm_handle_st *)&stT, cli_on_close);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct auto_ans_ctx
{
  const char *pcAction;
  uint32 u32Answered;
  bool_t bDualDeviceRace;
  bool_t bDispatched;
  int iFirstRc;
  int iSecondRc;
  bool_t bSecondDone;
} auto_ans_ctx_st;

static auto_ans_ctx_st g_stAns;

static void on_cas_first_done(dm_in int iRc, dm_in const char *pcTodoID, dm_io void *pvUser)
{
  (void)pcTodoID;
  (void)pvUser;
  g_stAns.iFirstRc = iRc;
}

static void on_cas_second_done(dm_in int iRc, dm_in const char *pcTodoID, dm_io void *pvUser)
{
  (void)pcTodoID;
  (void)pvUser;
  g_stAns.iSecondRc = iRc;
  g_stAns.bSecondDone = DM_TRUE;
}

typedef struct neg_cas_wait
{
  bool_t bDone;
  int iRc;
} neg_cas_wait_st;

static void on_rpc_4610_done(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen,
                             dm_io void *pvUser)
{
  (void)pcResp;
  (void)uLen;
  if (NULL != pvUser)
    *(int *)pvUser = iRc;
}

static void on_cas_neg_done(dm_in int iRc, dm_in const char *pcTodoID, dm_io void *pvUser)
{
  neg_cas_wait_st *pstW = (neg_cas_wait_st *)pvUser;
  (void)pcTodoID;
  if (NULL != pstW)
  {
    pstW->iRc = iRc;
    pstW->bDone = DM_TRUE;
  }
  dm_stop(dm_default_loop());
}

static void on_auto_answer_timer(dm_io dm_timer_st *pstT)
{
  bf_sec_todo_item_st astTodos[8];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  char acAns[128];

  (void)pstT;
  if (DM_TRUE == g_stAns.bDispatched)
    return;
  memset(astTodos, 0, sizeof(astTodos));
  if (DM_OK != gate_todo_list(0, "pending", astTodos, 8u, &u32Cnt))
    return;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(astTodos[u32I].acKind, "vault_grant_card"))
    {
      bf_sec_todo_cas_ans_st stAns;
      snprintf(acAns, sizeof(acAns), "{\"action\":\"%s\"}", g_stAns.pcAction);
      memset(&stAns, 0, sizeof(stAns));
      stAns.pcTodoID = astTodos[u32I].acTodoID;
      stAns.pcAction = g_stAns.pcAction;
      stAns.pcAnswerJson = acAns;
      stAns.pcNote = "boss_desktop";
      stAns.bIsHuman = DM_TRUE;
      if (DM_OK == gate_todo_answer_cas_async(&stAns, on_cas_first_done, NULL))
      {
        g_stAns.u32Answered++;
        g_stAns.bDispatched = DM_TRUE;
        if (DM_TRUE == g_stAns.bDualDeviceRace)
        {
          bf_sec_todo_cas_ans_st stAns2;
          memset(&stAns2, 0, sizeof(stAns2));
          stAns2.pcTodoID = astTodos[u32I].acTodoID;
          stAns2.pcAction = "deny";
          stAns2.pcAnswerJson = "{\"action\":\"deny\"}";
          stAns2.pcNote = "boss_phone";
          stAns2.bIsHuman = DM_TRUE;
          (void)gate_todo_answer_cas_async(&stAns2, on_cas_second_done, NULL);
        }
        break;
      }
    }
  }
}

static int http_post_mcp(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                         dm_in const char *pcAutoActionOpt, dm_in bool_t bDualRace,
                         dm_out int *piStatusOut, dm_out char *pcRespOut, dm_in size_t uRespCap)
{
  http_cli_st *pstC = (http_cli_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  struct sockaddr_in stAddr;
  size_t uBLen = strlen(pcBody);
  char *pcReq = NULL;
  int iReqLen = 0;
  int iRc = DM_OK;
  dm_timer_st stAnsT;
  bool_t bHasAnsT = DM_FALSE;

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

  if (NULL != pcAutoActionOpt)
  {
    memset(&g_stAns, 0, sizeof(g_stAns));
    g_stAns.pcAction = pcAutoActionOpt;
    g_stAns.bDualDeviceRace = bDualRace;
    (void)dm_timer_init(dm_default_loop(), &stAnsT);
    (void)dm_timer_start(&stAnsT, on_auto_answer_timer, 35u, 35u);
    bHasAnsT = DM_TRUE;
  }

  (void)dm_tcp_init(dm_default_loop(), &pstC->stTcp);
  (void)dm_timer_init(dm_default_loop(), &pstC->stTimer);
  (void)dm_timer_start(&pstC->stTimer, cli_on_timeout, 5000u, 0u);
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_connect(&pstC->stConn, &pstC->stTcp, (const struct sockaddr *)&stAddr,
                       cli_on_connect);
  while (DM_FALSE == pstC->bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);

  if (DM_TRUE == bHasAnsT)
  {
    (void)dm_timer_stop(&stAnsT);
    if (!dm_is_closing((dm_handle_st *)&stAnsT))
      dm_close((dm_handle_st *)&stAnsT, cli_on_close);
  }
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

static void on_proj_created(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstP,
                            dm_io void *pvU)
{
  (void)pvU;
  g_stE.iAsyncRc = iRc;
  g_stE.i64AsyncID = (NULL != pstP) ? pstP->i64ID : 0;
  g_stE.bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_role_id(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcU, dm_io void *pvU)
{
  (void)pcU;
  (void)pvU;
  g_stE.iAsyncRc = iRc;
  g_stE.i64AsyncID = i64ID;
  g_stE.bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstO,
                           dm_io void *pvU)
{
  (void)pvU;
  g_stE.iAsyncRc = iRc;
  g_stE.i64AsyncID = (NULL != pstO) ? pstO->i64BotID : 0;
  g_stE.bAsyncDone = DM_TRUE;
  dm_stop(dm_default_loop());
}

static void wait_async(void)
{
  int iG = 0;
  while ((DM_FALSE == g_stE.bAsyncDone) && (iG < 100))
  {
    pump_loop_ms(10u);
    iG++;
  }
}

static int create_bot(dm_in int64 i64ProjID, dm_in const char *pcName, dm_in const char *pcPrompt,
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
  ASSERT_EQ(bf_chat_role_upsert(&stR, on_role_id, NULL), DM_OK);
  wait_async();
  ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
  i64RoleID = g_stE.i64AsyncID;

  memset(&stB, 0, sizeof(stB));
  stB.i64ProjID = i64ProjID;
  stB.pcName = pcName;
  stB.i64RoleID = i64RoleID;
  stB.pcVendor = "agy";
  stB.pcExecDeviceID = "local";
  g_stE.bAsyncDone = DM_FALSE;
  ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_created, NULL), DM_OK);
  wait_async();
  ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
  *pi64BotOut = g_stE.i64AsyncID;
  return 0;
}

typedef struct slot_probe
{
  uint32 u32Called;
  int iLastRc;
  bf_vault_card_decision_et eLastDec;
} slot_probe_st;

static void on_slot_probe(dm_in int iRc, dm_in bf_vault_card_decision_et eDec,
                          dm_in const char *pcG, dm_io void *pvUser)
{
  slot_probe_st *pstP = (slot_probe_st *)pvUser;
  (void)pcG;
  pstP->u32Called++;
  pstP->iLastRc = iRc;
  pstP->eLastDec = eDec;
}

static int run_bf750_tests(void)
{
  char acDir[320];
  char acWorkDir[360];
  char acDb[384];
  char acRefID[65];
  char acTokWork[128];
  char acTokOptOut[128];
  char acReq[1024];
  char *pcResp = NULL;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_api_mcp_opt_st stMcpOpt;
  bf_mcp_tool_meta_st astTools[64];
  uint32 u32ToolCnt = 0u;
  uint32 u32I = 0u;
  uint16 u16Port = 0u;
  int iTry = 0;
  int iRc = DM_OK;
  int iHttp = 0;

  memset(&g_stE, 0, sizeof(g_stE));
  g_stE.u64MonoMs = 200000ull;
  snprintf(acDir, sizeof(acDir), "%s/bf750_test_%llu", get_tmp_root(),
           (unsigned long long)dm_hrtime());
  snprintf(acWorkDir, sizeof(acWorkDir), "%s/ws", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acWorkDir, 0700), DM_OK);
  snprintf(acDb, sizeof(acDb), "%s/core.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_proc_init(NULL), DM_OK);

  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ(bf_test_vault_unlock(acDir), DM_OK);
  bf_svc_sec_set_local_device_id("dev_bf750");

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_bf750";
  stWsHooks.pcLocalOs = dm_os_platform_tag();
  stWsHooks.pcBackupDir = acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_bf750";
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);
  ASSERT_EQ(bf_biz_tool_migrate_db(dm_db_init_handle()), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_bf750";
  stClOpt.pcLocalName = "Host";
  stClOpt.pcLocalOs = dm_os_platform_tag();
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = 20u;
  stClOpt.pcLocalHarnessesJson = "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\"}]";
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_bf750";
  stRpcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Verify 0 NULL schemas across all 9 security/vault/term/exec tools */
  ASSERT_EQ(bf_mcp_tools_list(astTools, 64u, &u32ToolCnt), DM_OK);
  ASSERT_EQ(u32ToolCnt, BF_MCP_BUILTIN_TOOL_COUNT);
  {
    static const char *const s_apcNine[9] = {
        "botflow_sec_vault_list",   "botflow_sec_request_credential", "botflow_sec_vault_run",
        "botflow_browser_autofill", "botflow_tool_term_write_secret", "botflow_tool_term_open",
        "botflow_tool_term_write",  "botflow_tool_term_read",         "botflow_tool_exec"};
    uint32 u32Found = 0u;
    uint32 u32K = 0u;
    for (u32K = 0u; u32K < 9u; u32K++)
    {
      for (u32I = 0u; u32I < u32ToolCnt; u32I++)
      {
        if (0 == strcmp(astTools[u32I].pcName, s_apcNine[u32K]))
        {
          ASSERT_TRUE(NULL != astTools[u32I].pcInputSchemaJson);
          ASSERT_TRUE('\0' != astTools[u32I].pcInputSchemaJson[0]);
          u32Found++;
          break;
        }
      }
    }
    ASSERT_EQ(u32Found, 9u);
  }

  /* Create project + standard worker (NO <mcp_tools:vault>) + opt-out worker (<mcp_no_vault_run>)
   */
  {
    bf_ws_proj_create_req_st stPR;
    memset(&stPR, 0, sizeof(stPR));
    stPR.pcName = "BF750Proj";
    stPR.pcWorkDir = acWorkDir;
    g_stE.bAsyncDone = DM_FALSE;
    ASSERT_EQ(bf_ws_proj_create(&stPR, on_proj_created, NULL), DM_OK);
    wait_async();
    ASSERT_EQ(g_stE.iAsyncRc, DM_OK);
    g_stE.i64ProjID = g_stE.i64AsyncID;
  }
  ASSERT_EQ(create_bot(g_stE.i64ProjID, "StdWorker", "Plain Worker", &g_stE.i64WorkerBot), 0);
  ASSERT_EQ(
      create_bot(g_stE.i64ProjID, "NoVaultBot", "Worker <mcp_no_vault_run>", &g_stE.i64OptOutBot),
      0);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64WorkerBot, acTokWork, sizeof(acTokWork)),
            DM_OK);
  ASSERT_EQ(gate_token_issue(g_stE.i64ProjID, g_stE.i64OptOutBot, acTokOptOut, sizeof(acTokOptOut)),
            DM_OK);

  /* Seed isolated vault secret */
  {
    char acPay[256];
    snprintf(
        acPay, sizeof(acPay),
        "{\"scope\":\"https://app.example.com\",\"username\":\"u1\",\"secret\":\"BF750_S3CR3T\"}");
    ASSERT_EQ(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acPay, strlen(acPay), acRefID,
                                      sizeof(acRefID)),
              DM_OK);
  }

  for (iTry = 0; iTry < 16; iTry++)
  {
    u16Port = (uint16)(31000u + (uint16)((dm_hrtime() + (uint64)iTry * 43ull) % 10000ull));
    memset(&stMcpOpt, 0, sizeof(stMcpOpt));
    stMcpOpt.u16Port = u16Port;
    stMcpOpt.u32RateLimitPerSec = 200u;
    stMcpOpt.pfNowMonoMs = hook_mono_ms;
    iRc = bf_api_mcp_start(&stMcpOpt);
    if (DM_OK == iRc)
      break;
  }
  ASSERT_EQ(iRc, DM_OK);
  pcResp = (char *)dm_malloc_tag(65536u, BF_MEM_TAG_HTTP);
  ASSERT_TRUE(NULL != pcResp);

  /* 1. Zero-config tools/list on standard worker vs <mcp_no_vault_run> opt-out */
  ASSERT_EQ(http_post_mcp(u16Port, acTokWork,
                          "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}", NULL,
                          DM_FALSE, &iHttp, pcResp, 65536u),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_sec_vault_list\""));
  ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_sec_vault_run\""));
  ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_browser_autofill\""));
  ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_tool_term_write_secret\""));

  ASSERT_EQ(http_post_mcp(u16Port, acTokOptOut,
                          "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}", NULL,
                          DM_FALSE, &iHttp, pcResp, 65536u),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_sec_vault_list\""));
  ASSERT_TRUE(NULL == strstr(pcResp, "\"botflow_sec_vault_run\""));
  printf("  [PASS] Case 1: Zero-config tools/list + 9 non-NULL schemas + <mcp_no_vault_run>\n");

  /* 2. 32-slot wait cap + timeout sweep + disconnect cancel (0 UAF / 0 leak) */
  {
    slot_probe_st stProbe;
    bf_vault_card_req_st stCR;
    uint32 u32S = 0u;

    memset(&stProbe, 0, sizeof(stProbe));
    memset(&stCR, 0, sizeof(stCR));
    stCR.i64ProjID = g_stE.i64ProjID;
    stCR.i64BotID = g_stE.i64WorkerBot;
    stCR.pcRefID = acRefID;
    stCR.pcUsageKind = "browser_autofill";
    stCR.pcScopePattern = "https://app.example.com";

    for (u32S = 0u; u32S < BF_VAULT_APPROVAL_WAIT_MAX; u32S++)
    {
      stCR.u64McpConnID = 9000ull + (uint64)u32S;
      ASSERT_EQ(gate_vault_card_request(&stCR, on_slot_probe, &stProbe, NULL, 0u), DM_OK);
    }
    ASSERT_EQ(gate_vault_card_active_count(), BF_VAULT_APPROVAL_WAIT_MAX);
    /* 33rd -> DM_BUSY */
    stCR.u64McpConnID = 9999ull;
    ASSERT_EQ(gate_vault_card_request(&stCR, on_slot_probe, &stProbe, NULL, 0u), DM_BUSY);

    /* Cancel half via disconnect */
    for (u32S = 0u; u32S < 16u; u32S++)
      gate_vault_card_cancel_conn(9000ull + (uint64)u32S);
    ASSERT_EQ(gate_vault_card_active_count(), 16u);
    ASSERT_EQ(stProbe.u32Called, 16u);
    ASSERT_EQ(stProbe.iLastRc, DM_CANCELLED);

    /* Expire remaining 16 via sweep */
    gate_vault_card_sweep_timeouts(bf_now_utc_ms() + 200000);
    ASSERT_EQ(gate_vault_card_active_count(), 0u);
    ASSERT_EQ(stProbe.u32Called, 32u);
    ASSERT_EQ(stProbe.iLastRc, DM_TIMEOUT);
  }
  printf("  [PASS] Case 2: 32-slot cap (33rd=DM_BUSY) + conn cancel + timeout sweep\n");

  /* 3. Runtime card: deny -> 403; allow_once (+ dual-device CAS race); allow_bot -> hot reload */
  snprintf(acReq, sizeof(acReq),
           "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\","
           "\"params\":{\"name\":\"botflow_browser_autofill\","
           "\"arguments\":{\"expected_origin\":\"https://app.example.com\",\"ref_id\":\"%s\"}}}",
           acRefID);

  /* 3a: deny -> HTTP 403 */
  ASSERT_EQ(http_post_mcp(u16Port, acTokWork, acReq, "deny", DM_FALSE, &iHttp, pcResp, 65536u),
            DM_OK);
  ASSERT_EQ(iHttp, 403);
  ASSERT_EQ(g_stAns.u32Answered, 1u);

  /* 3b: allow_once + dual-device CAS race (2nd device must NOT win) -> HTTP 200 */
  ASSERT_EQ(http_post_mcp(u16Port, acTokWork, acReq, "allow_once", DM_TRUE, &iHttp, pcResp, 65536u),
            DM_OK);
  pump_loop_ms(60u);
  ASSERT_EQ(iHttp, 200);
  ASSERT_EQ(g_stAns.u32Answered, 1u);
  ASSERT_EQ(g_stAns.iFirstRc, DM_OK);
  ASSERT_TRUE(DM_TRUE == g_stAns.bSecondDone);
  ASSERT_TRUE(DM_OK != g_stAns.iSecondRc);
  ASSERT_TRUE(NULL == strstr(pcResp, "BF750_S3CR3T"));

  /* 3c: 2nd call after allow_once STILL prompts -> answer allow_bot -> persists always grant */
  ASSERT_EQ(http_post_mcp(u16Port, acTokWork, acReq, "allow_bot", DM_FALSE, &iHttp, pcResp, 65536u),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_EQ(g_stAns.u32Answered, 1u);

  /* 3d: 3rd call (NO auto-answer timer!) succeeds IMMEDIATELY with 0 popup & 0 restart! */
  ASSERT_EQ(http_post_mcp(u16Port, acTokWork, acReq, NULL, DM_FALSE, &iHttp, pcResp, 65536u),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL == strstr(pcResp, "BF750_S3CR3T"));
  printf(
      "  [PASS] Case 3: deny=403 + allow_once CAS single-winner + allow_bot 0-popup hot-reload\n");

  /* 4. R-1 & R-4 negative tests:
   *    (a) MCP botflow_sec_vault_run with 1st ref granted + 2nd ref ungranted + CURL.EXE
   *        must prompt for 2nd ref (deny -> 403, NOT bypassed!);
   *    (b) vault_grant_card TTL == 120000ms (NOT 10m) & non-empty bot_name;
   *    (c) 4610 with actor_bot_id>0 (even is_human:true) -> DM_PERM;
   *    (d) DB-fallback sec__verify_in_db rejects non-human & invalid action on vault_grant_card;
   *    (e) bf_api_mcp_stop -> bf_mcp__exec_vault_clear cancels pending cards with 0B leak. */
  {
    char acRefID2[65];
    char acPay2[256];
    char acMultiReq[1024];
    bf_sec_vault_grant_req_st stGR;
    char acCardTodo[65];
    bf_vault_card_req_st stCR;
    slot_probe_st stProbe;
    bf_sec_todo_item_st astTodos[8];
    uint32 u32TCnt = 0u;
    uint32 u32K = 0u;
    bool_t bCheckedTtlAndName = DM_FALSE;
    int iNegRc = DM_OK;
    char acRpcAns[256];

    snprintf(acPay2, sizeof(acPay2),
             "{\"scope\":\"s2\",\"username\":\"u2\",\"secret\":\"BF750_SECOND_SECRET\"}");
    ASSERT_EQ(gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acPay2, strlen(acPay2),
                                      acRefID2, sizeof(acRefID2)),
              DM_OK);

    /* Grant ONLY acRefID for normalized "curl", NOT acRefID2 */
    memset(&stGR, 0, sizeof(stGR));
    stGR.pcRefID = acRefID;
    stGR.i64BotID = g_stE.i64WorkerBot;
    stGR.pcCallerDeviceID = "*";
    stGR.pcTargetDeviceID = "*";
    stGR.pcUsageKind = "vault_run";
    stGR.pcScopePattern = "curl";
    stGR.pcMode = "always";
    ASSERT_EQ(gate_vault_grant_set(&stGR, NULL, 0u), DM_OK);

    /* Call MCP botflow_sec_vault_run with CURL.EXE + injections[0]=acRefID, [1]=acRefID2 ->
     * must open card for acRefID2; denying card returns HTTP 403! */
    snprintf(acMultiReq, sizeof(acMultiReq),
             "{\"jsonrpc\":\"2.0\",\"id\":40,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"botflow_sec_vault_run\","
             "\"arguments\":{\"exe\":\"CURL.EXE\",\"args\":[\"--version\"],"
             "\"ref_id\":\"%s\",\"injections\":["
             "{\"env\":\"K1\",\"ref_id\":\"%s\"},"
             "{\"env\":\"K2\",\"ref_id\":\"%s\"}]}}}",
             acRefID, acRefID, acRefID2);
    ASSERT_EQ(
        http_post_mcp(u16Port, acTokWork, acMultiReq, "deny", DM_FALSE, &iHttp, pcResp, 65536u),
        DM_OK);
    ASSERT_EQ(iHttp, 403);
    ASSERT_EQ(g_stAns.u32Answered, 1u);

    /* Open a fresh vault_grant_card to inspect 120s TTL, non-empty bot_name, 4610 actor_bot_id>0,
     * and DB-fallback sec__verify_in_db guards */
    memset(&stProbe, 0, sizeof(stProbe));
    memset(&stCR, 0, sizeof(stCR));
    acCardTodo[0] = '\0';
    stCR.i64ProjID = g_stE.i64ProjID;
    stCR.i64BotID = g_stE.i64WorkerBot;
    stCR.pcBotName = "StdWorker";
    stCR.pcRefID = acRefID2;
    stCR.pcUsageKind = "vault_run";
    stCR.pcScopePattern = "curl";
    stCR.u64McpConnID = 8801ull;
    ASSERT_EQ(
        gate_vault_card_request(&stCR, on_slot_probe, &stProbe, acCardTodo, sizeof(acCardTodo)),
        DM_OK);
    pump_loop_ms(60u);

    ASSERT_EQ(gate_todo_list(g_stE.i64ProjID, "pending", astTodos, 8u, &u32TCnt), DM_OK);
    for (u32K = 0u; u32K < u32TCnt; u32K++)
    {
      if (0 == strcmp(astTodos[u32K].acTodoID, acCardTodo))
      {
        ASSERT_EQ(astTodos[u32K].i64ExpireMs - astTodos[u32K].i64CreatedMs,
                  (int64)BF_VAULT_APPROVAL_TIMEOUT_MS);
        ASSERT_TRUE(NULL != strstr(astTodos[u32K].acDetailJson, "\"bot_name\":\"StdWorker\""));
        bCheckedTtlAndName = DM_TRUE;
        break;
      }
    }
    ASSERT_EQ(bCheckedTtlAndName, DM_TRUE);

    /* 4610 with actor_bot_id>0 even when is_human:true -> DM_PERM */
    snprintf(acRpcAns, sizeof(acRpcAns),
             "{\"todo_id\":\"%s\",\"action\":\"allow_once\",\"is_human\":true,"
             "\"actor_bot_id\":%lld}",
             acCardTodo, (long long)g_stE.i64WorkerBot);
    iNegRc = DM_OK;
    ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_SEC_TODO_ANSWER, acRpcAns,
                                              strlen(acRpcAns), on_rpc_4610_done, &iNegRc),
              DM_PERM);

    /* Evict in-memory todo slot to force DB-fallback sec__verify_in_db path */
    {
      bf_sec_todo_slot_st *pstS = sec__todo_find(acCardTodo);
      bf_sec_todo_cas_ans_st stAns;
      neg_cas_wait_st stNW;
      int iG = 0;
      ASSERT_TRUE(NULL != pstS);
      sec__free_str(&pstS->pcDetailHeap);
      pstS->acTodoID[0] = '\0';
      pstS->eState = BF_SEC_TODO_ST_EMPTY;

      memset(&stAns, 0, sizeof(stAns));
      stAns.pcTodoID = acCardTodo;
      stAns.pcAction = "allow_once";
      stAns.pcAnswerJson = "{}";
      stAns.bIsHuman = DM_FALSE;
      stAns.i64ActorBotID = g_stE.i64WorkerBot;
      memset(&stNW, 0, sizeof(stNW));
      ASSERT_EQ(gate_todo_answer_cas_async(&stAns, on_cas_neg_done, &stNW), DM_OK);
      for (iG = 0; (DM_FALSE == stNW.bDone) && (iG < 50); iG++)
        pump_loop_ms(10u);
      ASSERT_EQ(stNW.bDone, DM_TRUE);
      ASSERT_EQ(stNW.iRc, DM_PERM);

      stAns.bIsHuman = DM_TRUE;
      stAns.i64ActorBotID = 0;
      stAns.pcAction = "allow_always";
      memset(&stNW, 0, sizeof(stNW));
      ASSERT_EQ(gate_todo_answer_cas_async(&stAns, on_cas_neg_done, &stNW), DM_OK);
      for (iG = 0; (DM_FALSE == stNW.bDone) && (iG < 50); iG++)
        pump_loop_ms(10u);
      ASSERT_EQ(stNW.bDone, DM_TRUE);
      ASSERT_EQ(stNW.iRc, DM_INVALID);
    }

    /* Pending card still active; bf_api_mcp_stop calls bf_mcp__exec_vault_clear -> 0 active! */
    ASSERT_EQ(gate_vault_card_active_count(), 1u);
    bf_api_mcp_stop();
    ASSERT_EQ(gate_vault_card_active_count(), 0u);
    ASSERT_EQ(stProbe.u32Called, 1u);
    ASSERT_EQ(stProbe.iLastRc, DM_CANCELLED);
  }
  printf(
      "  [PASS] Case 4: R-1 multi-inject + R-4 120s TTL/actor_bot_id/DB-verify/mcp_stop clear\n");

  dm_free_tag(pcResp);
  bf_api_local_rpc_fini();
  bf_svc_proc_fini();
  pump_loop_ms(30u);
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
  pump_loop_ms(40u);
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
  printf("[TEST] test_bf750_vault_card_hotreload start\n");
  if (0 != run_bf750_tests())
    return 1;
  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[TEST] test_bf750_vault_card_hotreload ALL PASS (0 bytes leaked)\n");
  return 0;
}
