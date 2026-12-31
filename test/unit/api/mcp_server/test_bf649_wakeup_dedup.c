/**
 ******************************************************************************
 * @file    test_bf649_wakeup_dedup.c
 * @brief   BF-649 (原 BF-685 / #369801) 多 Bot 高上下文无效唤醒引擎级精准去重
 *          L1 回归单测（TC-BF649-01 .. TC-BF649-11 + BF-658 60s RL 0-PII + 0B 泄漏）。
 ******************************************************************************
 */

#include "api/mcp_server/bf_api_mcp.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/chat/bf_biz_chat_wake_dedup.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/db.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf649_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf649_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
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
    long long _va = (long long)(a), _vb = (long long)(b);                                          \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, \
                    #b, _vb);                                                                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static void pump_until(dm_in const int *piPend, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while ((0 != *piPend) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf649_sleep_ms(3u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf649_sleep_ms(5u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct dfx_cap
{
  uint32 u32Cnt, u32DedupCnt;
  char aacLines[32][512];
} dfx_cap_st;
static void on_dfx_line(dm_in dm_log_level_et eLvl, dm_in const char *pcLine, dm_io void *pvU)
{
  dfx_cap_st *pstC = (dfx_cap_st *)pvU;
  (void)eLvl;
  if ((NULL == pstC) || (NULL == pcLine))
    return;
  if (NULL != strstr(pcLine, "WAKE_DEDUP_COALESCED"))
    pstC->u32DedupCnt++;
  if (pstC->u32Cnt < 32u)
    bf_str_copy(pstC->aacLines[pstC->u32Cnt++], sizeof(pstC->aacLines[0]), pcLine);
}
static bool_t dfx_contains_any(dm_in const dfx_cap_st *pstC, dm_in const char *pcNeedle)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstC->u32Cnt; u32I++)
    if (NULL != strstr(pstC->aacLines[u32I], pcNeedle))
      return DM_TRUE;
  return DM_FALSE;
}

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
  ((mcp_cli_st *)pstT->data)->iErr = DM_TIMEOUT;
  cli_finish((mcp_cli_st *)pstT->data);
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
    if ((pstC->uRespLen + uAdd) >= sizeof(pstC->acResp))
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
  if (0 != iSt)
  {
    ((mcp_cli_st *)pstW->data)->iErr = DM_IO;
    cli_finish((mcp_cli_st *)pstW->data);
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

static int mcp_chat_send_json(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in int64 i64ConvID,
                              dm_in const char *pcTextJsonEsc, dm_in bool_t bWake,
                              dm_out char *pcToolText, dm_in size_t uCap)
{
  mcp_cli_st *pstC = (mcp_cli_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_MEM_TAG_HTTP);
  struct sockaddr_in stAddr;
  char acBody[4096], acReq[6144];
  const char *pcSep = NULL;
  int iSt = 0, iRc = DM_OK;

  if (NULL == pstC)
    return DM_ALLOC;
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"botflow_chat_send\",\"arguments\":{"
                 "\"conv_id\":%lld,\"text\":\"%s\",\"wake\":%s}}}",
                 (long long)i64ConvID, pcTextJsonEsc, (DM_TRUE == bWake) ? "true" : "false");
  (void)snprintf(acReq, sizeof(acReq),
                 "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer %s\r\n"
                 "Content-Type: application/json\r\nConnection: close\r\n"
                 "Content-Length: %zu\r\n\r\n%s",
                 (unsigned)u16Port, pcTok, strlen(acBody), acBody);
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
    (void)sscanf(pstC->acResp, "HTTP/1.%*d %d", &iSt);
    pcSep = strstr(pstC->acResp, "\r\n\r\n");
    if (200 == iSt)
    {
      const char *pcRaw = (NULL != pcSep) ? (pcSep + 4) : pstC->acResp;
      dm_json_doc_t *pstDoc = dm_json_read(pcRaw, strlen(pcRaw), 0u, NULL);
      const char *pcTxt =
          (NULL != pstDoc) ? dm_json_str(dm_json_doc_root(pstDoc), "/result/content/0/text", NULL)
                           : NULL;
      bf_str_copy(pcToolText, uCap, (NULL != pcTxt) ? pcTxt : pcRaw);
      if (NULL != pstDoc)
        dm_json_doc_free(pstDoc);
    }
    else
    {
      bf_str_copy(pcToolText, uCap, pstC->acResp);
      iRc = DM_FAILD;
    }
  }
  dm_free_tag(pstC);
  return iRc;
}

typedef struct db_ctx
{
  int iPend, iRc;
  const char *pcSql;
  int64 i64Out;
} db_ctx_st;
static int db_exec_cb(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  return dm_db_exec(pstDb, ((db_ctx_st *)pvU)->pcSql);
}
static int db_i64_cb(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  db_ctx_st *pstJ = (db_ctx_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    pstJ->i64Out = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}
static void db_done_cb(dm_in int iRc, dm_io void *pvU)
{
  ((db_ctx_st *)pvU)->iRc = iRc;
  ((db_ctx_st *)pvU)->iPend = 0;
}
static int run_sql(dm_in const char *pcSql)
{
  db_ctx_st stJ = {1, DM_OK, pcSql, 0};
  if (DM_OK != dm_db_submit(db_exec_cb, db_done_cb, &stJ))
    return DM_FAILD;
  pump_until(&stJ.iPend, 2000u);
  return stJ.iRc;
}
static int64 query_i64(dm_in const char *pcSql)
{
  db_ctx_st stJ = {1, DM_OK, pcSql, 0};
  if (DM_OK != dm_db_submit(db_i64_cb, db_done_cb, &stJ))
    return -1;
  pump_until(&stJ.iPend, 2000u);
  return stJ.i64Out;
}

typedef struct wake_sync
{
  int iPend, iRc;
  bf_chat_wake_res_st stRes;
} wake_sync_st;
static void on_wake_sync(dm_in int iRc, dm_in const bf_chat_wake_res_st *pstRes, dm_io void *pvU)
{
  wake_sync_st *pstW = (wake_sync_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstRes)
    pstW->stRes = *pstRes;
  pstW->iPend = 0;
}
static int send_wake_sync(dm_in int64 i64ConvID, dm_in int64 i64SenderBotID,
                          dm_in const char *pcSenderType, dm_in const char *pcBody,
                          dm_in bool_t bWake, dm_out bf_chat_wake_res_st *pstOut)
{
  bf_chat_wake_req_st stReq;
  wake_sync_st stS;
  memset(&stReq, 0, sizeof(stReq));
  memset(&stS, 0, sizeof(stS));
  stS.iPend = 1;
  stReq.i64ConvID = i64ConvID;
  stReq.i64SenderBotID = i64SenderBotID;
  stReq.pcSenderType = pcSenderType;
  stReq.pcBodyText = pcBody;
  stReq.bTriggerWake = bWake;
  if (DM_OK != bf_chat_bot_send_and_wake(&stReq, on_wake_sync, &stS))
    return DM_FAILD;
  pump_until(&stS.iPend, 2000u);
  if (NULL != pstOut)
    *pstOut = stS.stRes;
  return stS.iRc;
}

typedef struct op_sync
{
  int iPend, iRc;
  int64 i64Val;
} op_sync_st;
static void on_disp_sync(dm_in int iRc, dm_in const bf_chat_dispatch_out_st *pstO, dm_io void *p)
{
  op_sync_st *s = (op_sync_st *)p;
  s->iRc = iRc;
  s->i64Val = (NULL != pstO) ? (int64)pstO->u32FedCount : 0;
  s->iPend = 0;
}
static void on_msg_sync(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstO, dm_io void *p)
{
  op_sync_st *s = (op_sync_st *)p;
  s->iRc = iRc;
  s->i64Val = (NULL != pstO) ? pstO->i64MsgID : 0;
  s->iPend = 0;
}
static void on_task_op(dm_in int iRc, dm_io void *p)
{
  ((op_sync_st *)p)->iRc = iRc;
  ((op_sync_st *)p)->iPend = 0;
}
static void on_task_create(dm_in int iRc, dm_in const bf_task_create_res_st *pstR, dm_io void *p)
{
  op_sync_st *s = (op_sync_st *)p;
  s->iRc = iRc;
  s->i64Val = (NULL != pstR) ? pstR->i64ID : 0;
  s->iPend = 0;
}
static void on_task_pause(dm_in int iRc, dm_in const bf_task_pause_res_st *pstR, dm_io void *p)
{
  (void)pstR;
  ((op_sync_st *)p)->iRc = iRc;
  ((op_sync_st *)p)->iPend = 0;
}
static void on_task_reject(dm_in int iRc, dm_in const bf_task_reject_res_st *pstR, dm_io void *p)
{
  (void)pstR;
  ((op_sync_st *)p)->iRc = iRc;
  ((op_sync_st *)p)->iPend = 0;
}
static bool_t hook_is_mgr(dm_in int64 i64P, dm_in int64 i64B, dm_io void *p)
{
  (void)i64P;
  (void)p;
  return (10 == i64B) ? DM_TRUE : DM_FALSE;
}
static bool_t hook_is_foreman(dm_in int64 i64P, dm_in int64 i64B, dm_io void *p)
{
  (void)i64P;
  (void)p;
  return (11 == i64B) ? DM_TRUE : DM_FALSE;
}
static int clear_pending_and_turns(void)
{
  bf_chat_mailbox_reset();
  return run_sql("DELETE FROM chat_unread_pending; DELETE FROM chat_turn;");
}

int main(void)
{
  char acDir[256], acDb[320], acSql[4096], acTokFm[128] = "", acTokWk[128] = "", acTool[4096] = "";
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stChat;
  bf_api_mcp_opt_st stMcp;
  bf_chat_wake_res_st stRes;
  dfx_cap_st stDfx;
  uint16 u16Port = 0u;
  int64 i64Now = bf_now_utc_ms();
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf649_dedup", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/dedup.db", acDir);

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

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id, proj_uid, name, manager_bot_id, created_ms, updated_ms) "
      "VALUES(1, 'proj-649', 'Proj649', 10, %lld, %lld);"
      "INSERT INTO chat_bot(id, bot_uid, proj_id, name, exec_device_id, org_role, retired_ms, "
      "created_ms, updated_ms) VALUES "
      "(10, 'bot-dir-10', 1, 'Director', 'dev-local', 'foreman', 0, %lld, %lld),"
      "(11, 'bot-fm-11', 1, 'Foreman', 'dev-local', 'foreman', 0, %lld, %lld),"
      "(12, 'bot-wk-12', 1, 'WorkerA', 'dev-local', 'worker', 0, %lld, %lld),"
      "(13, 'bot-wk-13', 1, 'WorkerB', 'dev-local', 'worker', 0, %lld, %lld);"
      "INSERT INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, updated_ms) VALUES "
      "(200, 'conv-200', 1, 'dm_bot', 'FM-WK12', %lld, %lld),"
      "(201, 'conv-201', 1, 'named_group', 'TeamGroup', %lld, %lld),"
      "(202, 'conv-202', 1, 'dm_human', 'Human-WK12', %lld, %lld);"
      "INSERT INTO chat_conv_member(conv_id, bot_id, joined_ms) VALUES "
      "(200, 11, %lld), (200, 12, %lld), (201, 11, %lld), (201, 12, %lld), (201, 13, %lld), "
      "(202, 12, %lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(run_sql(acSql), DM_OK);
  bf_chat__cache_upsert(10, "bot-dir-10", 1, "dev-local", 1, "codex");
  bf_chat__cache_upsert(11, "bot-fm-11", 1, "dev-local", 1, "codex");
  bf_chat__cache_set_org_role(11, "foreman");
  bf_chat__cache_upsert(12, "bot-wk-12", 1, "dev-local", 1, "codex");
  bf_chat__cache_upsert(13, "bot-wk-13", 1, "dev-local", 1, "codex");

  memset(&stMcp, 0, sizeof(stMcp));
  stMcp.u16Port = 0u;
  stMcp.pfIsManagerBot = hook_is_mgr;
  stMcp.pfIsForemanBot = hook_is_foreman;
  ASSERT_EQ(bf_api_mcp_start(&stMcp), DM_OK);
  u16Port = bf_api_mcp_port();
  ASSERT_TRUE(u16Port > 0u);
  ASSERT_EQ(gate_token_issue(1, 11, acTokFm, sizeof(acTokFm)), DM_OK);
  ASSERT_EQ(gate_token_issue(1, 12, acTokWk, sizeof(acTokWk)), DM_OK);

  /* TC-BF649-01: R1 新鲜突发合并 + 0 pingpong 递增 + 1 轮合并喂入 */
  {
    op_sync_st stD = {1, DM_OK, 0};
    ASSERT_EQ(send_wake_sync(200, 11, "bot", "r1-msg-1", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(
        mcp_chat_send_json(u16Port, acTokFm, 200, "r1-msg-2", DM_TRUE, acTool, sizeof(acTool)),
        DM_OK);
    ASSERT_TRUE(NULL != strstr(acTool, "\"woken_count\":0"));
    ASSERT_TRUE(NULL != strstr(acTool, "\"dedup_coalesced\":true"));
    ASSERT_TRUE(NULL != strstr(acTool, "\"dedup_reason\":\"pending_wake_coalesced\""));
    ASSERT_TRUE(NULL == strstr(acTool, "wake_warning"));
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_msg WHERE conv_id=200 "
                        "AND body_text='r1-msg-2';"),
              1);
    ASSERT_EQ(query_i64("SELECT want_wake FROM chat_unread_pending WHERE conv_id=200 "
                        "AND bot_id=12 ORDER BY id DESC LIMIT 1;"),
              0);
    ASSERT_EQ(bf_chat__collab_pair_exceeded(1, 11, 12), DM_FALSE);
    ASSERT_EQ(bf_chat_wake_dispatch_queued(200, 12, on_disp_sync, &stD), DM_OK);
    pump_until(&stD.iPend, 2000u);
    ASSERT_EQ(stD.iRc, DM_OK);
    ASSERT_EQ(stD.i64Val, 2);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    bf_chat_reset_proj_pingpong(1, DM_TRUE);
  }

  /* TC-BF649-02: R2 同任务跨路径合并 + #1010 / tsk_abc2 精确边界 */
  {
    op_sync_st stT = {1, DM_OK, 0};
    (void)snprintf(acSql, sizeof(acSql),
                   "INSERT INTO task_item(id, task_uid, proj_id, creator_bot_id, assignee_bot_id, "
                   "title, description, status, reject_count, created_ms, updated_ms) VALUES "
                   "(101, 'tsk_abc', 1, 11, 12, 'T101', 'Detailed spec body', 'DOING', 0, "
                   "%lld, %lld);",
                   (long long)i64Now, (long long)i64Now);
    ASSERT_EQ(run_sql(acSql), DM_OK);
    ASSERT_EQ(bf_task_submit(101, "full summary text for task 101 verification", on_task_op, &stT),
              DM_OK);
    pump_until(&stT.iPend, 2000u);
    ASSERT_EQ(stT.iRc, DM_OK);
    pump_ms(120u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);

    ASSERT_EQ(mcp_chat_send_json(u16Port, acTokWk, 200, "status=READY task=#101", DM_TRUE, acTool,
                                 sizeof(acTool)),
              DM_OK);
    ASSERT_TRUE(NULL != strstr(acTool, "\"woken_count\":0"));
    ASSERT_TRUE(NULL != strstr(acTool, "\"dedup_reason\":\"recent_task_wake_same_id\""));
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    ASSERT_EQ(mcp_chat_send_json(u16Port, acTokWk, 200, "status=READY uid=tsk_abc", DM_TRUE, acTool,
                                 sizeof(acTool)),
              DM_OK);
    ASSERT_TRUE(NULL != strstr(acTool, "\"woken_count\":0"));
    ASSERT_TRUE(NULL != strstr(acTool, "\"dedup_reason\":\"recent_task_wake_same_id\""));
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);

    ASSERT_EQ(send_wake_sync(200, 12, "bot", "status=READY task=#1010", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    ASSERT_EQ(send_wake_sync(200, 12, "bot", "status=READY uid=tsk_abc2", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
  }

  /* TC-BF649-03: R2 四重安全守卫 (reject 清不记 / 空 desc / 长正文 fail-open / 过期+异单) */
  {
    op_sync_st stRej = {1, DM_OK, 0}, stCr = {1, DM_OK, 0}, stSub = {1, DM_OK, 0};
    bf_task_create_req_st stIn;
    char acLong[220];
    int64 i64T0 = 5000000LL;

    ASSERT_EQ(bf_task_reject(101, "R1 fail reason", on_task_reject, &stRej), DM_OK);
    pump_until(&stRej.iPend, 2000u);
    ASSERT_EQ(stRej.iRc, DM_OK);
    pump_ms(120u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    ASSERT_EQ(send_wake_sync(200, 11, "bot", "Please fix #101 now", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);

    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ProjID = 1;
    stIn.i64CreatorBotID = 11;
    stIn.i64AssigneeBotID = 12;
    stIn.pcTitle = "TitleOnlyTask";
    stIn.pcDesc = "   ";
    ASSERT_EQ(bf_task_create(&stIn, on_task_create, &stCr), DM_OK);
    pump_until(&stCr.iPend, 2000u);
    ASSERT_EQ(stCr.iRc, DM_OK);
    ASSERT_TRUE(stCr.i64Val > 0);
    pump_ms(120u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    (void)snprintf(acLong, sizeof(acLong), "Check #%lld", (long long)stCr.i64Val);
    ASSERT_EQ(send_wake_sync(200, 11, "bot", acLong, DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);

    ASSERT_EQ(bf_task_submit(101, "ok", on_task_op, &stSub), DM_OK);
    pump_until(&stSub.iPend, 2000u);
    ASSERT_EQ(stSub.iRc, DM_OK);
    pump_ms(120u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    memset(acLong, 'x', 150u);
    (void)snprintf(acLong + 150u, sizeof(acLong) - 150u, " task=#101");
    ASSERT_EQ(send_wake_sync(200, 12, "bot", acLong, DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);

    bf_chat_wake_dedup_record_task_wake(1, 200, 12, 11, 777, "tsk_777", 40u, i64T0);
    ASSERT_EQ(bf_chat_wake_dedup_match_task_chat(200, 12, 11, "done #778", i64T0 + 1000LL, NULL),
              DM_FALSE);
    ASSERT_EQ(bf_chat_wake_dedup_match_task_chat(200, 12, 11, "done #777", i64T0 + 15000LL, NULL),
              DM_FALSE);
    bf_chat_wake_dedup_record_task_wake(1, 200, 12, 11, 777, "tsk_777", 40u, i64T0);
    ASSERT_EQ(bf_chat_wake_dedup_match_task_chat(200, 12, 11, "done #777", i64T0 - 15000LL, NULL),
              DM_FALSE);
    bf_chat_reset_proj_pingpong(1, DM_TRUE);
  }

  /* TC-BF649-04: R3 两阶段幂等 + 近邻负例 + 返工重置 + 120s/回跳 */
  {
    int64 i64T0 = 8000000LL;
    const char *apcDist[] = {"status=PING sha=41583cdf", "task=#3709", "task=#37090",
                             "verdict=PASS ok", "verdict=FAIL ok"};
    size_t uI = 0u;
    ASSERT_EQ(send_wake_sync(200, 12, "bot", "status=PING sha=41583cde", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    ASSERT_EQ(mcp_chat_send_json(u16Port, acTokWk, 200, "  status=PING sha=41583cde \\n", DM_TRUE,
                                 acTool, sizeof(acTool)),
              DM_OK);
    ASSERT_TRUE(NULL != strstr(acTool, "\"woken_count\":0"));
    ASSERT_TRUE(NULL != strstr(acTool, "\"dedup_reason\":\"dup_payload_ttl\""));
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);

    bf_chat_reset_proj_pingpong(1, DM_FALSE);
    ASSERT_EQ(send_wake_sync(200, 12, "bot", "status=PING sha=41583cde", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    for (uI = 0u; uI < (sizeof(apcDist) / sizeof(apcDist[0])); uI++)
    {
      bf_chat_reset_proj_pingpong(1, DM_TRUE);
      ASSERT_EQ(send_wake_sync(200, 12, "bot", apcDist[uI], DM_TRUE, &stRes), DM_OK);
      ASSERT_EQ(stRes.u32WokenCount, 1u);
      ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    }
    bf_chat_wake_dedup_record_payload(1, 200, 12, 11, "ttl-check-msg", i64T0);
    ASSERT_EQ(bf_chat_wake_dedup_is_dup_payload(200, 12, 11, "ttl-check-msg", i64T0 + 119999LL),
              DM_TRUE);
    ASSERT_EQ(bf_chat_wake_dedup_is_dup_payload(200, 12, 11, "ttl-check-msg", i64T0 + 120000LL),
              DM_FALSE);
    ASSERT_EQ(bf_chat_wake_dedup_is_dup_payload(200, 12, 11, "ttl-check-msg", i64T0 - 120000LL),
              DM_FALSE);
    bf_chat_reset_proj_pingpong(1, DM_TRUE);
  }

  /* TC-BF649-05: R3-Marker 严格解析正例与 5 类负例 */
  {
    const char *apcPos[] = {"```text\nstatus=ACK\n[no-wake]\n```", "no_reply_needed=true",
                            "status=ACK; no_reply_needed=true"};
    const char *apcNeg[] = {"Example below:\n```text\n[no-wake]\n```",
                            "Please remember no_reply_needed=true in docs",
                            "`no_reply_needed=true`",
                            "> [no-wake]",
                            "> no_reply_needed=true",
                            "no_reply_needed=false",
                            "[P0] status=ACK\nno_reply_needed=true"};
    size_t uI = 0u;
    for (uI = 0u; uI < (sizeof(apcPos) / sizeof(apcPos[0])); uI++)
    {
      ASSERT_EQ(send_wake_sync(200, 11, "bot", apcPos[uI], DM_TRUE, &stRes), DM_OK);
      ASSERT_EQ(stRes.bSuppressedByMarker, DM_TRUE);
      ASSERT_EQ(stRes.u32WokenCount, 0u);
      ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    }
    for (uI = 0u; uI < (sizeof(apcNeg) / sizeof(apcNeg[0])); uI++)
    {
      bf_chat_reset_proj_pingpong(1, DM_TRUE);
      ASSERT_EQ(send_wake_sync(200, 11, "bot", apcNeg[uI], DM_TRUE, &stRes), DM_OK);
      ASSERT_EQ(stRes.bSuppressedByMarker, DM_FALSE);
      ASSERT_EQ(stRes.u32WokenCount, 1u);
      ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    }
    bf_chat_reset_proj_pingpong(1, DM_TRUE);
  }

  /* TC-BF649-06: 紧急/阻断/驳回/故障全量绕过 R1+R2+R3 */
  {
    const char *apcUrg[] = {
        "[P0a] emergency", "[BOOT_ORPHAN_TASKS ] recover", "[TURN_FAULT ] err",  "[BLOCKED] stuck",
        "[REJECT] fix",    "verdict=REJECTED details",     "status=FAILED retry"};
    size_t uI = 0u;
    ASSERT_EQ(send_wake_sync(200, 11, "bot", "arm-r1-fresh", DM_TRUE, &stRes), DM_OK);
    for (uI = 0u; uI < (sizeof(apcUrg) / sizeof(apcUrg[0])); uI++)
    {
      bf_chat_reset_proj_pingpong(1, DM_FALSE);
      ASSERT_EQ(send_wake_sync(200, 11, "bot", apcUrg[uI], DM_TRUE, &stRes), DM_OK);
      ASSERT_EQ(stRes.u32WokenCount, 1u);
    }
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    bf_chat_reset_proj_pingpong(1, DM_TRUE);
  }

  /* TC-BF649-07: 人类发言清 R2+R3 且保留 BF-643 180s 防乒乓 TTL */
  {
    int64 i64T0 = 9000000LL;
    bf_chat_wake_dedup_record_task_wake(1, 200, 12, 11, 505, "tsk_505", 32u, i64Now);
    bf_chat_wake_dedup_record_payload(1, 200, 12, 11, "human-reset-msg", i64Now);
    ASSERT_EQ(send_wake_sync(202, 0, "human", "human hello", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(bf_chat_wake_dedup_match_task_chat(200, 12, 11, "done #505", i64Now, NULL), DM_FALSE);
    ASSERT_EQ(bf_chat_wake_dedup_is_dup_payload(200, 12, 11, "human-reset-msg", i64Now), DM_FALSE);
    bf_chat__collab_pair_bump(1, 11, 12, i64T0);
    bf_chat__collab_pair_bump(1, 11, 12, i64T0 + 1000LL);
    bf_chat__collab_pair_bump(1, 11, 12, i64T0 + 2000LL);
    ASSERT_EQ(bf_chat__collab_pair_exceeded_at(1, 11, 12, i64T0 + 2000LL + 179999LL), DM_TRUE);
    ASSERT_EQ(bf_chat__collab_pair_exceeded_at(1, 11, 12, i64T0 + 2000LL + 180000LL), DM_FALSE);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    bf_chat_reset_proj_pingpong(1, DM_TRUE);
  }

  /* TC-BF649-08: 暂停态保留 BF_CHAT_E_PAUSED + 不污染 R3 + named_group 部分去重 */
  {
    op_sync_st stP = {1, DM_OK, 0};
    ASSERT_EQ(send_wake_sync(200, 11, "bot", "pre-pause-arm", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(bf_task_pause("bot", "12", 1, "maintenance", DM_FALSE, on_task_pause, &stP), DM_OK);
    pump_until(&stP.iPend, 2000u);
    ASSERT_EQ(send_wake_sync(200, 11, "bot", "paused-payload", DM_TRUE, &stRes), BF_CHAT_E_PAUSED);
    ASSERT_EQ(bf_chat_wake_dedup_is_dup_payload(200, 11, 12, "paused-payload", bf_now_utc_ms()),
              DM_FALSE);
    stP.iPend = 1;
    ASSERT_EQ(bf_task_resume("bot", "12", 1, on_task_op, &stP), DM_OK);
    pump_until(&stP.iPend, 2000u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    ASSERT_EQ(send_wake_sync(200, 11, "bot", "paused-payload", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    bf_chat_reset_proj_pingpong(1, DM_TRUE);

    ASSERT_EQ(send_wake_sync(201, 11, "bot", "@WorkerA arm group", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(mcp_chat_send_json(u16Port, acTokFm, 201, "@WorkerA @WorkerB sync now", DM_TRUE,
                                 acTool, sizeof(acTool)),
              DM_OK);
    ASSERT_TRUE(NULL != strstr(acTool, "\"woken_count\":1"));
    ASSERT_TRUE(NULL != strstr(acTool, "\"woken_bot_ids\":[13]"));
    ASSERT_TRUE(NULL != strstr(acTool, "\"dedup_coalesced\":true"));
    ASSERT_TRUE(NULL != strstr(acTool, "\"dedup_reason\":\"pending_wake_coalesced\""));
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    bf_chat_reset_proj_pingpong(1, DM_TRUE);
  }

  /* TC-BF649-09: BF-648 人类 bf_chat_msg_send 路径零干扰 */
  {
    bf_chat_msg_send_in_st stIn;
    op_sync_st stM = {1, DM_OK, 0};
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ConvID = 202;
    stIn.i64TargetBotID = 12;
    stIn.pcSenderType = "human";
    stIn.pcBodyText = "human direct msg unaffected";
    ASSERT_EQ(bf_chat_msg_send(&stIn, on_msg_sync, &stM), DM_OK);
    pump_until(&stM.iPend, 2000u);
    ASSERT_EQ(stM.iRc, DM_OK);
    ASSERT_TRUE(stM.i64Val > 0);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    bf_chat_reset_proj_pingpong(1, DM_TRUE);
  }

  /* TC-BF649-10: BF-658 60s 限频 (burst=5) + 0 PII 泄密 */
  {
    uint32 u32I = 0u;
    bf_chat_wake_dedup_fini();
    bf_chat_wake_dedup_init();
    memset(&stDfx, 0, sizeof(stDfx));
    ASSERT_EQ(send_wake_sync(200, 11, "bot", "rl-arm-msg", DM_TRUE, &stRes), DM_OK);
    for (u32I = 0u; u32I < 10u; u32I++)
    {
      char acBuf[128];
      (void)snprintf(acBuf, sizeof(acBuf), "burst-%u SECRET_PII_TOKEN_XYZ987", (unsigned)u32I);
      ASSERT_EQ(send_wake_sync(200, 11, "bot", acBuf, DM_TRUE, &stRes), DM_OK);
      ASSERT_EQ(stRes.u32WokenCount, 0u);
    }
    ASSERT_EQ(stDfx.u32DedupCnt, 5u);
    ASSERT_EQ(dfx_contains_any(&stDfx, "SECRET_PII_TOKEN_XYZ987"), DM_FALSE);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    bf_chat_reset_proj_pingpong(1, DM_TRUE);
  }

  /* TC-BF649-11: R1 陈旧行自愈 (>=5s IDLE) + 忙态新旧分流 + >=64 溢出 fail-open */
  {
    int64 i64Cur = bf_now_utc_ms();
    int iIdx = 0;

    (void)snprintf(acSql, sizeof(acSql),
                   "INSERT INTO chat_unread_pending(conv_id, bot_id, msg_id, conv_seq, want_wake, "
                   "chain_depth, chain_count, consumed_turn_id, created_ms) "
                   "VALUES(200, 12, 99001, 9001, 2, 0, 0, 0, %lld);",
                   (long long)(i64Cur - 6000LL));
    ASSERT_EQ(run_sql(acSql), DM_OK);
    ASSERT_EQ(send_wake_sync(200, 11, "bot", "r1-stale-idle-heal", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    bf_chat_reset_proj_pingpong(1, DM_TRUE);

    (void)snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO chat_turn(id, turn_uid, proj_id, conv_id, bot_id, exec_device_id, status, "
        "trigger_by, started_ms) "
        "VALUES(8801, 'turn-8801', 1, 200, 12, 'dev-local', 'streaming', 'bot', %lld);"
        "INSERT INTO chat_unread_pending(conv_id, bot_id, msg_id, conv_seq, want_wake, "
        "chain_depth, chain_count, consumed_turn_id, created_ms) "
        "VALUES(200, 12, 99002, 9002, 2, 0, 0, 0, %lld);",
        (long long)(i64Cur - 10000LL), (long long)(i64Cur - 12000LL));
    ASSERT_EQ(run_sql(acSql), DM_OK);
    bf_chat_mailbox_mark_active(12, "bot-wk-12", 8801, "turn-8801", 200, "dev-local");
    ASSERT_EQ(send_wake_sync(200, 11, "bot", "r1-older-than-turn", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(send_wake_sync(200, 11, "bot", "r1-busy-fresh-coalesce", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 0u);
    bf_chat_mailbox_mark_idle(12, 8801);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
    bf_chat_reset_proj_pingpong(1, DM_TRUE);

    for (iIdx = 0; iIdx < 64; iIdx++)
    {
      (void)snprintf(acSql, sizeof(acSql),
                     "INSERT INTO chat_unread_pending(conv_id, bot_id, msg_id, conv_seq, "
                     "want_wake, chain_depth, chain_count, consumed_turn_id, created_ms) "
                     "VALUES(200, 12, %d, %d, 2, 0, 0, 0, %lld);",
                     95000 + iIdx, 95000 + iIdx, (long long)i64Cur);
      ASSERT_EQ(run_sql(acSql), DM_OK);
    }
    ASSERT_EQ(send_wake_sync(200, 11, "bot", "r1-overflow-65", DM_TRUE, &stRes), DM_OK);
    ASSERT_EQ(stRes.u32WokenCount, 1u);
    ASSERT_EQ(clear_pending_and_turns(), DM_OK);
  }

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
  (void)printf("[PASS] test_bf649_wakeup_dedup (11/11 TCs, leaked_bytes=%zu)\n", uLeak);
  return 0;
}
