/**
 ******************************************************************************
 * @file    test_bf663_664_mcp_task_and_idle_wake.c
 * @brief   BF-663 (botflow_task_create / batch_create 完整 Schema、description/desc &
 *          stage/stage_name 兼容、键序无关未知字段扫描与 768B 合法 JSON 响应) +
 *          BF-664 (一线 Worker 持有未提审 TODO/DOING 落 IDLE 五重护栏单次唤醒、
 *          DFX 0 正文泄密、LIMIT 4 前置 upstream 过滤与快速 fini 0 UAF / 0B 泄漏)
 *          L1 回归单测（6 场景 + 0B 内存泄漏）。
 ******************************************************************************
 */

#include "../../common/bf_test_seams.h"
#include "api/mcp_server/bf_api_mcp.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/screen.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf663_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf663_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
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
    bf663_sleep_ms(3u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf663_sleep_ms(5u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

/* ======================== DFX 捕获 ======================== */

typedef struct dfx_cap
{
  uint32 u32Cnt;
  char aacLines[32][512];
} dfx_cap_st;

static void on_dfx_line(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvUser)
{
  dfx_cap_st *pstC = (dfx_cap_st *)pvUser;
  (void)eLevel;
  if ((NULL != pstC) && (NULL != pcLine) && (pstC->u32Cnt < 32u))
  {
    bf_str_copy(pstC->aacLines[pstC->u32Cnt], sizeof(pstC->aacLines[0]), pcLine);
    pstC->u32Cnt++;
  }
}

static bool_t dfx_has(dm_in const dfx_cap_st *pstC, dm_in const char *pcA, dm_in const char *pcB)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstC->u32Cnt; u32I++)
  {
    if ((NULL != strstr(pstC->aacLines[u32I], pcA)) &&
        ((NULL == pcB) || (NULL != strstr(pstC->aacLines[u32I], pcB))))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t dfx_contains_any(dm_in const dfx_cap_st *pstC, dm_in const char *pcNeedle)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstC->u32Cnt; u32I++)
  {
    if (NULL != strstr(pstC->aacLines[u32I], pcNeedle))
      return DM_TRUE;
  }
  return DM_FALSE;
}

/* ======================== 回环 MCP HTTP 客户端 ======================== */

typedef struct mcp_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  dm_timer_st stTimer;
  char *pcReq;
  size_t uReqLen;
  char acResp[65536];
  size_t uRespLen;
  bool_t bDone;
  uint32 u32ClosePend;
  int iErr;
} mcp_cli_st;

static void cli_on_close(dm_io dm_handle_st *pstH)
{
  mcp_cli_st *pstC = (mcp_cli_st *)pstH->data;
  if (pstC->u32ClosePend > 0u)
    pstC->u32ClosePend--;
}

static void cli_finish(dm_io mcp_cli_st *pstC)
{
  if (DM_TRUE == pstC->bDone)
    return;
  pstC->bDone = DM_TRUE;
  (void)dm_timer_stop(&pstC->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    pstC->u32ClosePend++;
    dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
  }
  if (!dm_is_closing((dm_handle_st *)&pstC->stTimer))
  {
    pstC->u32ClosePend++;
    dm_close((dm_handle_st *)&pstC->stTimer, cli_on_close);
  }
  dm_stop(dm_default_loop());
}

static void cli_on_tmo(dm_io dm_timer_st *pstT)
{
  mcp_cli_st *pstC = (mcp_cli_st *)pstT->data;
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

static void cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                        dm_in const dm_buf_st *pstBuf)
{
  mcp_cli_st *pstC = (mcp_cli_st *)pstS->data;
  if (nRead > 0)
  {
    size_t uAdd = (size_t)nRead;
    if (pstC->uRespLen + uAdd >= sizeof(pstC->acResp))
      uAdd = sizeof(pstC->acResp) - 1u - pstC->uRespLen;
    if (uAdd > 0u)
    {
      memcpy(pstC->acResp + pstC->uRespLen, pstBuf->base, uAdd);
      pstC->uRespLen += uAdd;
      pstC->acResp[pstC->uRespLen] = '\0';
    }
  }
  if (NULL != pstBuf->base)
    dm_free_tag(pstBuf->base);
  if (nRead < 0)
    cli_finish(pstC);
}

static void cli_on_write(dm_io dm_write_st *pstW, dm_in int iSt)
{
  mcp_cli_st *pstC = (mcp_cli_st *)pstW->data;
  if (0 != iSt)
  {
    pstC->iErr = DM_IO;
    cli_finish(pstC);
  }
}

static void cli_on_conn(dm_io dm_connect_st *pstReq, dm_in int iSt)
{
  mcp_cli_st *pstC = (mcp_cli_st *)pstReq->data;
  dm_buf_st stB;
  if (0 != iSt)
  {
    pstC->iErr = DM_IO;
    cli_finish(pstC);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read);
  stB.base = pstC->pcReq;
  stB.len = pstC->uReqLen;
  pstC->stWrite.data = pstC;
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, cli_on_write);
}

static int mcp_post_json(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                         dm_out int *piStatus, dm_out char *pcOut, dm_in size_t uOutCap)
{
  mcp_cli_st *pstC = (mcp_cli_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  struct sockaddr_in stAddr;
  char acReq[4096];
  const char *pcSep = NULL;
  int iRc = DM_OK;

  if (NULL == pstC)
    return DM_ALLOC;
  (void)snprintf(acReq, sizeof(acReq),
                 "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                 "Connection: close\r\nContent-Length: %zu\r\n\r\n%s",
                 (unsigned)u16Port, pcTok, strlen(pcBody), pcBody);
  pstC->pcReq = acReq;
  pstC->uReqLen = strlen(acReq);
  (void)dm_tcp_init(dm_default_loop(), &pstC->stTcp);
  (void)dm_timer_init(dm_default_loop(), &pstC->stTimer);
  pstC->stTcp.data = pstC;
  pstC->stTimer.data = pstC;
  pstC->stConn.data = pstC;
  (void)dm_timer_start(&pstC->stTimer, cli_on_tmo, 5000u, 0u);
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_connect(&pstC->stConn, &pstC->stTcp, (const struct sockaddr *)&stAddr, cli_on_conn);
  while (DM_FALSE == pstC->bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  while (pstC->u32ClosePend > 0u)
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  iRc = pstC->iErr;
  if (DM_OK == iRc)
  {
    if (NULL != piStatus)
    {
      int iSt = 0;
      (void)sscanf(pstC->acResp, "HTTP/1.%*d %d", &iSt);
      *piStatus = iSt;
    }
    pcSep = strstr(pstC->acResp, "\r\n\r\n");
    bf_str_copy(pcOut, uOutCap, (NULL != pcSep) ? (pcSep + 4) : pstC->acResp);
  }
  dm_free_tag(pstC);
  return iRc;
}

/* ======================== DB 辅助 ======================== */

typedef struct db_job_ctx
{
  int iPending;
  int iRc;
  const char *pcSql;
  int64 i64Out;
  char acOut1[256];
  char acOut2[256];
} db_job_ctx_st;

static int db_exec_fn(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  db_job_ctx_st *pstJ = (db_job_ctx_st *)pvUser;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static int db_query_two_fn(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  db_job_ctx_st *pstJ = (db_job_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    bf_str_copy(pstJ->acOut1, sizeof(pstJ->acOut1), dm_db_col_text(pstS, 0));
    bf_str_copy(pstJ->acOut2, sizeof(pstJ->acOut2), dm_db_col_text(pstS, 1));
    iRc = DM_OK;
  }
  else
  {
    iRc = DM_NOT_FOUND;
  }
  dm_db_finalize(pstS);
  return iRc;
}

static int db_query_count_fn(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  db_job_ctx_st *pstJ = (db_job_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    pstJ->i64Out = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}

static void db_done_fn(dm_in int iRc, dm_io void *pvUser)
{
  db_job_ctx_st *pstJ = (db_job_ctx_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int run_sql(dm_in const char *pcSql)
{
  db_job_ctx_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  if (DM_OK != dm_db_submit(db_exec_fn, db_done_fn, &stJ))
    return DM_FAILD;
  pump_until(&stJ.iPending, 2000u);
  return stJ.iRc;
}

static int64 query_i64(dm_in const char *pcSql)
{
  db_job_ctx_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  if (DM_OK != dm_db_submit(db_query_count_fn, db_done_fn, &stJ))
    return -1;
  pump_until(&stJ.iPending, 2000u);
  return stJ.i64Out;
}

static int query_two_str(dm_in const char *pcSql, dm_out char *pcA, dm_in size_t uACap,
                         dm_out char *pcB, dm_in size_t uBCap)
{
  db_job_ctx_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  if (DM_OK != dm_db_submit(db_query_two_fn, db_done_fn, &stJ))
    return DM_FAILD;
  pump_until(&stJ.iPending, 2000u);
  bf_str_copy(pcA, uACap, stJ.acOut1);
  bf_str_copy(pcB, uBCap, stJ.acOut2);
  return stJ.iRc;
}

static bool_t hook_is_mgr(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)i64ProjID;
  (void)pvUser;
  return (10 == i64BotID) ? DM_TRUE : DM_FALSE;
}

static bool_t hook_is_foreman(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)i64ProjID;
  (void)pvUser;
  return (11 == i64BotID) ? DM_TRUE : DM_FALSE;
}

static bool_t g_bTestRetiring = DM_FALSE;
static bool_t mock_retiring(dm_in int64 i64BotID)
{
  return ((DM_TRUE == g_bTestRetiring) && (12 == i64BotID)) ? DM_TRUE : DM_FALSE;
}

static void trigger_settled_idle(dm_in int64 i64ConvID, dm_in int64 i64BotID)
{
  (void)bf_chat_dispatch_queued(i64ConvID, i64BotID, "turn_finish", NULL, NULL);
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  char acSql[4096];
  char acTokDir[128] = "";
  char *pcResp = NULL;
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stChat;
  bf_api_mcp_opt_st stMcp;
  dfx_cap_st stDfx;
  uint16 u16Port = 0u;
  int iStatus = 0;
  int64 i64Now = bf_now_utc_ms();
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf663_664_test_%d", (int)getpid());
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755u), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/task.db", acDir);

  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(
      bf_svc_sec_init(&(bf_svc_sec_hooks_st){.pcDataDir = acDir, .bIsolatedSecrets = DM_TRUE}),
      DM_OK);
  ASSERT_EQ(
      bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-local", .u32DebounceMs = 50u}),
      DM_OK);
  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev-local";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acDir;
  bf_ws_wire_default_hooks(&stWs);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);
  memset(&stChat, 0, sizeof(stChat));
  stChat.pcLocalDeviceID = "dev-local";
  bf_chat_wire_default_hooks(&stChat);
  ASSERT_EQ(bf_biz_chat_init(&stChat), DM_OK);
  ASSERT_EQ(bf_biz_task_init_with_defaults(NULL, NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stDfx, 0, sizeof(stDfx));
  bf_dfx_log_set_sink(on_dfx_line, &stDfx);

  /* 构造项目与角色: 10=Director, 11=Foreman, 12=WorkerA, 13=RetiredWorker, 14=WorkerWithOpenDec,
   * 15=WorkerUpstream */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id, proj_uid, name, manager_bot_id, created_ms, updated_ms) "
      "VALUES(1, 'proj-663', 'Proj663', 10, %lld, %lld);"
      "INSERT INTO chat_bot(id, bot_uid, proj_id, name, exec_device_id, org_role, retired_ms, "
      "created_ms, updated_ms) VALUES "
      "(10, 'bot-dir-10', 1, 'Director', 'dev-local', 'foreman', 0, %lld, %lld),"
      "(11, 'bot-fm-11', 1, 'Foreman', 'dev-local', 'foreman', 0, %lld, %lld),"
      "(12, 'bot-wk-12', 1, 'WorkerA', 'dev-local', 'worker', 0, %lld, %lld),"
      "(13, 'bot-wk-13', 1, 'WorkerRet', 'dev-local', 'worker', 123456, %lld, %lld),"
      "(14, 'bot-wk-14', 1, 'WorkerDec', 'dev-local', 'worker', 0, %lld, %lld),"
      "(15, 'bot-wk-15', 1, 'WorkerUp', 'dev-local', 'worker', 0, %lld, %lld);"
      "INSERT INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, updated_ms) VALUES "
      "(200, 'conv-200', 1, 'dm_bot', 'FM-WK12', %lld, %lld),"
      "(201, 'conv-201', 1, 'dm_bot', 'DIR-FM11', %lld, %lld),"
      "(202, 'conv-202', 1, 'dm_bot', 'FM-WK15', %lld, %lld);"
      "INSERT INTO chat_conv_member(conv_id, bot_id, joined_ms) VALUES "
      "(200, 11, %lld), (200, 12, %lld), (201, 10, %lld), (201, 11, %lld), "
      "(202, 11, %lld), (202, 15, %lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now);
  ASSERT_EQ(run_sql(acSql), DM_OK);
  bf_chat__cache_upsert(10, "bot-dir-10", 1, "dev-local", 1, "codex");
  bf_chat__cache_upsert(11, "bot-fm-11", 1, "dev-local", 1, "codex");
  bf_chat__cache_set_org_role(11, "foreman");
  bf_chat__cache_upsert(12, "bot-wk-12", 1, "dev-local", 1, "codex");
  bf_chat__cache_upsert(15, "bot-wk-15", 1, "dev-local", 1, "codex");

  memset(&stMcp, 0, sizeof(stMcp));
  stMcp.u16Port = 0u;
  stMcp.pfIsManagerBot = hook_is_mgr;
  stMcp.pfIsForemanBot = hook_is_foreman;
  ASSERT_EQ(bf_api_mcp_start(&stMcp), DM_OK);
  u16Port = bf_api_mcp_port();
  ASSERT_TRUE(u16Port > 0u);
  ASSERT_EQ(gate_token_issue(1, 10, acTokDir, sizeof(acTokDir)), DM_OK);

  pcResp = (char *)dm_malloc_tag(65536u, BF_MEM_TAG_HTTP);
  ASSERT_TRUE(NULL != pcResp);

  /* TC-BF663-01: task_create & task_batch_create description/desc 与 stage/stage_name 兼容 */
  {
    char acDesc[256] = "";
    char acStage[256] = "";
    const char *pcReq1 =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"botflow_task_create\",\"arguments\":{"
        "\"title\":\"TC663-Single\",\"desc\":\"\",\"description\":\"详设正文Single\","
        "\"stage_name\":\"S4\",\"assignee_bot_id\":12}}}";
    const char *pcReq2 =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"botflow_task_batch_create\",\"arguments\":{"
        "\"title\":\"TC663-Batch\",\"mode\":\"ALL\",\"tasks\":[{"
        "\"title\":\"TC663-BatchSub\",\"assignee_bot_id\":12,"
        "\"desc\":\"\",\"description\":\"详设正文Batch\",\"stage_name\":\"S4B\"}]}}}";

    ASSERT_EQ(mcp_post_json(u16Port, acTokDir, pcReq1, &iStatus, pcResp, 65536u), DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(query_two_str("SELECT description, stage FROM task_item WHERE title='TC663-Single';",
                            acDesc, sizeof(acDesc), acStage, sizeof(acStage)),
              DM_OK);
    ASSERT_EQ(strcmp(acDesc, "详设正文Single"), 0);
    ASSERT_EQ(strcmp(acStage, "S4"), 0);

    ASSERT_EQ(mcp_post_json(u16Port, acTokDir, pcReq2, &iStatus, pcResp, 65536u), DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_EQ(
        query_two_str("SELECT description, stage FROM task_item WHERE title='TC663-BatchSub';",
                      acDesc, sizeof(acDesc), acStage, sizeof(acStage)),
        DM_OK);
    ASSERT_EQ(strcmp(acDesc, "详设正文Batch"), 0);
    ASSERT_EQ(strcmp(acStage, "S4B"), 0);
  }

  /* TC-BF663-02: tools/list 双 Schema 非空 + arguments 先于 name + 8 未知字段完整合法 JSON */
  {
    const char *pcList = "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\",\"params\":{}}";
    const char *pcUnknown =
        "{\"id\":4,\"params\":{\"arguments\":{"
        "\"title\":\"TC663-Unknown\",\"u1\":1,\"u2\":\"v\",\"u3\":true,\"u4\":[1,2],"
        "\"u5\":{\"a\":1},\"u6\":null,\"u7\":\"x\",\"u8\":\"y\"},"
        "\"name\":\"botflow_task_create\"},\"method\":\"tools/call\",\"jsonrpc\":\"2.0\"}";
    dm_json_doc_t *pstDoc = NULL;
    dm_json_doc_t *pstInner = NULL;
    const char *pcText = NULL;

    ASSERT_EQ(mcp_post_json(u16Port, acTokDir, pcList, &iStatus, pcResp, 65536u), DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_task_create\""));
    ASSERT_TRUE(NULL != strstr(pcResp, "\"stage_name\""));
    ASSERT_TRUE(NULL != strstr(pcResp, "\"botflow_task_batch_create\""));
    ASSERT_TRUE(NULL != strstr(pcResp, "\"timeout_sec\""));

    stDfx.u32Cnt = 0u;
    ASSERT_EQ(mcp_post_json(u16Port, acTokDir, pcUnknown, &iStatus, pcResp, 65536u), DM_OK);
    ASSERT_EQ(iStatus, 200);
    pstDoc = dm_json_read(pcResp, strlen(pcResp), 0u, NULL);
    ASSERT_TRUE(NULL != pstDoc);
    pcText = dm_json_str(dm_json_doc_root(pstDoc), "/result/content/0/text", NULL);
    ASSERT_TRUE(NULL != pcText);
    pstInner = dm_json_read(pcText, strlen(pcText), 0u, NULL);
    ASSERT_TRUE(NULL != pstInner);
    ASSERT_EQ(strcmp(dm_json_str(dm_json_doc_root(pstInner), "/ignored_fields/0", ""), "u1"), 0);
    ASSERT_EQ(strcmp(dm_json_str(dm_json_doc_root(pstInner), "/ignored_fields/7", ""), "u8"), 0);
    ASSERT_TRUE(NULL != strstr(dm_json_str(dm_json_doc_root(pstInner), "/warning", ""), "unknown"));
    ASSERT_TRUE(DM_TRUE == dfx_has(&stDfx, "MCP/4/TASK_CREATE_UNKNOWN_ARGS", "ignored="));
    dm_json_doc_free(pstInner);
    dm_json_doc_free(pstDoc);
  }

  /* 清理前面 BF-663 建单，单独精准测 BF-664 四场景 */
  ASSERT_EQ(run_sql("DELETE FROM task_item; DELETE FROM chat_msg; DELETE FROM chat_turn; "
                    "DELETE FROM chat_unread_pending;"),
            DM_OK);
  bf_chat_mailbox_mark_idle(12, 0);
  bf_chat_mailbox_mark_idle(11, 0);
  bf_chat_mailbox_mark_idle(15, 0);

  /* TC-BF664-01: 一线 Worker 持有未提审 DOING 落 IDLE 单次唤醒 + DFX 0 正文泄密 */
  {
    int64 i64AlertCnt = 0;
    (void)snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO task_item(id, task_uid, proj_id, creator_bot_id, assignee_bot_id, title, "
        "status, reject_count, created_ms, updated_ms) "
        "VALUES(501, 'tsk-501', 1, 11, 12, 'BF664-ActiveTask', 'DOING', 0, %lld, %lld);"
        "INSERT INTO chat_msg(msg_uid, conv_id, conv_seq, sender_type, sender_bot_id, msg_kind, "
        "body_text, card_json, attachments_json, queue_state, status, created_ms, updated_ms) "
        "VALUES('msg-snip-12', 200, 1, 'bot', 12, 'text', 'SECRET_SNIPPET_BODY_999', '{}', '[]', "
        "'SENT', 'done', %lld, %lld);",
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now);
    ASSERT_EQ(run_sql(acSql), DM_OK);
    stDfx.u32Cnt = 0u;
    trigger_settled_idle(200, 12);
    pump_ms(1750u);
    i64AlertCnt = query_i64("SELECT COUNT(*) FROM chat_msg WHERE conv_id=200 "
                            "AND body_text LIKE '%任务未提审落IDLE提醒 #501%';");
    ASSERT_EQ(i64AlertCnt, 1);
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_msg WHERE conv_id=200 "
                        "AND body_text LIKE '%SECRET_SNIPPET_BODY_999%';"),
              2);
    ASSERT_TRUE(DM_TRUE == dfx_has(&stDfx, "%%01TASK/4/WORKER_IDLE_UNSUBMITTED", "task_id=501"));
    ASSERT_EQ(dfx_contains_any(&stDfx, "SECRET_SNIPPET_BODY_999"), DM_FALSE);

    /* 同版本再次落 IDLE -> 去重 0 重复提醒 */
    trigger_settled_idle(200, 12);
    pump_ms(1700u);
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_msg WHERE conv_id=200 "
                        "AND body_text LIKE '%任务未提审落IDLE提醒 #501%';"),
              1);
  }

  /* TC-BF664-02: Foreman / 退休分身 / OPEN task_decision / handoff_busy 全零误唤 */
  {
    (void)snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO task_item(id, task_uid, proj_id, creator_bot_id, assignee_bot_id, title, "
        "status, reject_count, created_ms, updated_ms) VALUES "
        "(502, 'tsk-502', 1, 10, 11, 'ForemanTask', 'DOING', 0, %lld, %lld),"
        "(503, 'tsk-503', 1, 11, 13, 'RetiredTask', 'DOING', 0, %lld, %lld),"
        "(504, 'tsk-504', 1, 11, 14, 'OpenDecTask', 'DOING', 0, %lld, %lld);"
        "INSERT INTO task_decision(id, decision_uid, proj_id, bot_id, conv_id, title, "
        "options_json, status, created_ms, updated_ms) "
        "VALUES(901, 'dec-901', 1, 14, 200, 'NeedApprove', '[\"A\"]', 'OPEN', %lld, %lld);",
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
        (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now);
    ASSERT_EQ(run_sql(acSql), DM_OK);
    bf_chat_set_bot_retiring_hook(mock_retiring);
    g_bTestRetiring = DM_TRUE;
    ASSERT_EQ(run_sql("UPDATE task_item SET updated_ms=updated_ms+10 WHERE id=501;"), DM_OK);
    stDfx.u32Cnt = 0u;
    trigger_settled_idle(201, 11);
    trigger_settled_idle(200, 13);
    trigger_settled_idle(200, 14);
    trigger_settled_idle(200, 12);
    pump_ms(1750u);
    ASSERT_EQ(dfx_has(&stDfx, "WORKER_IDLE_UNSUBMITTED", NULL), DM_FALSE);
    g_bTestRetiring = DM_FALSE;
    bf_chat_set_bot_retiring_hook(NULL);
  }

  /* TC-BF664-03: 4 条被 upstream_id 阻塞的新 TODO + 1 条未阻塞旧 DOING -> LIMIT 4 前过滤精准检出 */
  {
    (void)snprintf(acSql, sizeof(acSql),
                   "INSERT INTO task_item(id, task_uid, proj_id, creator_bot_id, assignee_bot_id, "
                   "upstream_id, title, status, reject_count, created_ms, updated_ms) VALUES "
                   "(600, 'tsk-600', 1, 10, 11, 0, 'UnfinishedUpstream', 'DOING', 0, %lld, %lld),"
                   "(601, 'tsk-601', 1, 11, 15, 0, 'UnblockedOlderDoing', 'DOING', 0, %lld, %lld),"
                   "(602, 'tsk-602', 1, 11, 15, 600, 'BlockedNew1', 'TODO', 0, %lld, %lld),"
                   "(603, 'tsk-603', 1, 11, 15, 600, 'BlockedNew2', 'TODO', 0, %lld, %lld),"
                   "(604, 'tsk-604', 1, 11, 15, 600, 'BlockedNew3', 'TODO', 0, %lld, %lld),"
                   "(605, 'tsk-605', 1, 11, 15, 600, 'BlockedNew4', 'TODO', 0, %lld, %lld);",
                   (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)(i64Now + 1),
                   (long long)i64Now, (long long)(i64Now + 10), (long long)i64Now,
                   (long long)(i64Now + 20), (long long)i64Now, (long long)(i64Now + 30),
                   (long long)i64Now, (long long)(i64Now + 40));
    ASSERT_EQ(run_sql(acSql), DM_OK);
    stDfx.u32Cnt = 0u;
    trigger_settled_idle(202, 15);
    pump_ms(1750u);
    ASSERT_TRUE(DM_TRUE == dfx_has(&stDfx, "%%01TASK/4/WORKER_IDLE_UNSUBMITTED", "task_id=601"));
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_msg WHERE conv_id=202 "
                        "AND body_text LIKE '%任务未提审落IDLE提醒 #601%';"),
              1);
  }

  /* TC-BF664-04: 触发 1500ms 延迟后 100ms 内快速 bf_biz_task_fini -> 0 UAF / 0B leaked */
  trigger_settled_idle(200, 12);
  pump_ms(80u);
  dm_free_tag(pcResp);
  bf_api_mcp_stop();
  bf_dfx_log_set_sink(NULL, NULL);
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_link_fini();
  dm_db_close();
  pump_ms(30u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
    dm_mem_dump();
  ASSERT_EQ(uLeak, 0u);
  (void)printf("[PASS] test_bf663_664_mcp_task_and_idle_wake (6/6 TCs, leaked_bytes=%zu)\n", uLeak);
  return 0;
}
