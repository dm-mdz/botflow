/**
 ******************************************************************************
 * @file    test_bf620_watchdog.c
 * @brief   BF-620 R3 L1 单元测试全集：
 *          - TC-WD-01: 本地 TOOL_CALLING 静默超时熔断 + presence ERROR + 任务 BLOCKED + 主控唤醒
 *          - TC-WD-02: 共享多路复用进程隔离（Slot A 正常流式、Slot B 静默超时互不串刷）
 *          - TC-WD-03: 四路配额/限流/鉴权快败（JSON-RPC reset_at、ACP notice retry_after、
 *                      Codex willRetry=false/true、非 JSON 401）
 *          - TC-WD-04: 预槽 u32SlotID==0 看门狗超时 + bWaitCancelSettle / bWaitUpdaterSettle 免误杀
 *          - TC-WD-05: R3 单热槽 FIFO/HeldReq 清零 + 禁抢话续跑 + streaming 原位 error + 保留
 * native_sess_id
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/screen.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"
#include "biz/cluster/bf_biz_cluster.h"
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
#define wd_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define wd_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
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
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,                          \
              (NULL != _sa) ? _sa : "(null)", (NULL != _sb) ? _sb : "(null)");                     \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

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
    wd_sleep_ms(4u);
  }
}

static char g_acLastTerminalErrCode[64];
static uint32 g_u32TerminalCount = 0u;
static uint32 g_u32DispatchCount = 0u;
static int64 g_i64LastDispatchedBotID = 0;
static char g_acLastDispatchedPrompt[512];

static int test__push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                           dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)pvUser;
  if ((5u == u16TopicID) && (NULL != pvJson) && (u32Len > 0u))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read((const char *)pvJson, u32Len, 65536u, &iErr);
    if (NULL != pstD)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstD);
      const char *pcCode = dm_json_str(pstR, "/error_code", "");
      if ('\0' != pcCode[0])
      {
        bf_str_copy(g_acLastTerminalErrCode, sizeof(g_acLastTerminalErrCode), pcCode);
        g_u32TerminalCount++;
      }
      dm_json_doc_free(pstD);
    }
  }
  return DM_OK;
}

static void test__on_chat_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL == pstDisp)
    return;
  g_u32DispatchCount++;
  g_i64LastDispatchedBotID = pstDisp->i64BotID;
  bf_str_copy(g_acLastDispatchedPrompt, sizeof(g_acLastDispatchedPrompt),
              (NULL != pstDisp->pcMergedPrompt) ? pstDisp->pcMergedPrompt : "");
}

typedef struct wd_sql_ctx
{
  const char *pcSql;
  int64 i64Param1;
  int64 i64Out1;
  char acOutText[256];
  int iPending;
  int iRc;
} wd_sql_ctx_st;

static int wd__exec_sql_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  wd_sql_ctx_st *pstC = (wd_sql_ctx_st *)pvUser;
  return dm_db_exec(pstDb, pstC->pcSql);
}

static int wd__query_str_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  wd_sql_ctx_st *pstC = (wd_sql_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstC->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (pstC->i64Param1 > 0)
    (void)dm_db_bind_int64(pstS, 1, pstC->i64Param1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcT = dm_db_col_text(pstS, 0);
    bf_str_copy(pstC->acOutText, sizeof(pstC->acOutText), (NULL != pcT) ? pcT : "");
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static int wd__query_int_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  wd_sql_ctx_st *pstC = (wd_sql_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstC->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (pstC->i64Param1 > 0)
    (void)dm_db_bind_int64(pstS, 1, pstC->i64Param1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstC->i64Out1 = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void wd__sql_done(dm_in int iRc, dm_io void *pvUser)
{
  wd_sql_ctx_st *pstC = (wd_sql_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static int exec_sql_sync(const char *pcSql)
{
  wd_sql_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  stC.iPending = 1;
  if (DM_OK != dm_db_submit(wd__exec_sql_db, wd__sql_done, &stC))
    return DM_IO;
  wait_zero(&stC.iPending);
  return stC.iRc;
}

static int query_str_sync(const char *pcSql, int64 i64Param1, char *pcOut, size_t uCap)
{
  wd_sql_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  stC.i64Param1 = i64Param1;
  stC.iPending = 1;
  if (DM_OK != dm_db_submit(wd__query_str_db, wd__sql_done, &stC))
    return DM_IO;
  wait_zero(&stC.iPending);
  bf_str_copy(pcOut, uCap, stC.acOutText);
  return stC.iRc;
}

static int64 query_int_sync(const char *pcSql, int64 i64Param1)
{
  wd_sql_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  stC.i64Param1 = i64Param1;
  stC.iPending = 1;
  if (DM_OK != dm_db_submit(wd__query_int_db, wd__sql_done, &stC))
    return -1;
  wait_zero(&stC.iPending);
  return stC.i64Out1;
}

static bf_acp_proc_st *setup_fake_proc(uint32 u32ProcID, bool_t bSharedMux, const char *pcVendor)
{
  bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[(u32ProcID - 1u) % BF_ACP_SLOT_MAX];
  memset(pstP, 0, sizeof(*pstP));
  pstP->bUsed = DM_TRUE;
  pstP->u32ProcID = u32ProcID;
  pstP->u32Gen = 1u;
  pstP->bSharedMux = bSharedMux;
  pstP->bRealProc = DM_FALSE;
  pstP->hProc = BF_PROC_H_INVALID;
  pstP->eState = BF_ACP_ST_READY;
  bf_str_copy(pstP->acVendor, sizeof(pstP->acVendor), pcVendor);
  return pstP;
}

static bf_acp_slot_st *setup_fake_slot(uint32 u32SlotID, bf_acp_proc_st *pstProc, int64 i64BotID,
                                       int64 i64ConvID, int64 i64TurnID, const char *pcSessID)
{
  bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[(u32SlotID - 1u) % BF_ACP_SLOT_MAX];
  memset(pstS, 0, sizeof(*pstS));
  pstS->bUsed = DM_TRUE;
  pstS->u32SlotID = u32SlotID;
  pstS->u32ProcID = pstProc->u32ProcID;
  pstS->u32ProcGen = pstProc->u32Gen;
  pstS->eState = BF_ACP_ST_READY;
  pstS->i64BotID = i64BotID;
  pstS->i64ConvID = i64ConvID;
  pstS->i64ActiveTurnID = i64TurnID;
  pstS->u32ActiveTurns = 1u;
  pstS->u64LastRxMonoMs = (uint64)bf_now_mono_ms();
  bf_str_copy(pstS->acVendor, sizeof(pstS->acVendor), pstProc->acVendor);
  bf_str_copy(pstS->acNativeSessID, sizeof(pstS->acNativeSessID), pcSessID);
  pstProc->u32AttachedSlots++;
  return pstS;
}

static bf_acp_turn_runner_st *setup_fake_runner(uint32 u32Idx, uint32 u32SlotID, int64 i64ProjID,
                                                int64 i64BotID, int64 i64ConvID, int64 i64TurnID,
                                                const char *pcVendor)
{
  bf_acp_turn_runner_st *pstR = &g_astAcpRunners[u32Idx];
  memset(pstR, 0, sizeof(*pstR));
  pstR->bUsed = DM_TRUE;
  pstR->u64RunSeq = (uint64)(u32Idx + 1u);
  pstR->u32SlotID = u32SlotID;
  pstR->i64ProjID = i64ProjID;
  pstR->i64BotID = i64BotID;
  pstR->i64ConvID = i64ConvID;
  pstR->i64TurnID = i64TurnID;
  pstR->i64StartedAtMs = bf_now_utc_ms();
  pstR->bPromptSent = DM_TRUE;
  pstR->u64LastProgressMonoMs = (uint64)bf_now_mono_ms();
  bf_str_copy(pstR->acDeviceID, sizeof(pstR->acDeviceID), "dev_wd_local");
  bf_str_copy(pstR->acVendor, sizeof(pstR->acVendor), pcVendor);
  bf_str_copy(pstR->acCurPhase, sizeof(pstR->acCurPhase), "tool_calling");
  return pstR;
}

static int tc_wd_01_local_tool_calling_timeout(void)
{
  bf_acp_pool_cfg_st stCfg;
  bf_acp_proc_st *pstP = NULL;
  bf_acp_slot_st *pstS = NULL;
  bf_acp_turn_runner_st *pstR = NULL;
  bf_push_presence_st stPres;
  char acStatus[64];

  ASSERT_EQ(
      DM_OK,
      exec_sql_sync(
          "INSERT OR REPLACE INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) "
          "VALUES(1,'pj_wd1','WD Proj',10,1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_bot(id,bot_uid,proj_id,name,role_name,created_ms,updated_ms) "
          "VALUES(10,'bot_mgr1',1,'Mgr','manager',1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_bot(id,bot_uid,proj_id,name,role_name,created_ms,updated_ms) "
          "VALUES(11,'bot_w1',1,'Worker1','worker',1000,1000);"
          "INSERT OR REPLACE INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
          "VALUES(101,'conv_w1',1,'dm_human','W1',1000,1000);"
          "INSERT OR REPLACE INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES(101,11,1000);"
          "INSERT OR REPLACE INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
          "VALUES(102,'conv_mgr1',1,'dm_human','Mgr',1000,1000);"
          "INSERT OR REPLACE INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES(102,10,1000);"
          "INSERT OR REPLACE INTO "
          "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
          "VALUES(501,'tu_501',1,101,11,'streaming',1000,0);"
          "INSERT OR REPLACE INTO "
          "task_item(id,task_uid,proj_id,assignee_bot_id,title,status,created_ms,updated_ms) "
          "VALUES(701,'tk_wd1',1,11,'Stuck Task','DOING',1000,1000);"));
  bf_ws_proj_get_uid_cached(1, acStatus, sizeof(acStatus));
  /* Ensure manager cache has proj 1 -> bot 10 via preload or update */
  {
    bf_ws_proj_update_req_st stUp;
    int iPend = 1;
    memset(&stUp, 0, sizeof(stUp));
    stUp.u32Mask = BF_PROJ_PATCH_MANAGER_BOT;
    stUp.i64ID = 1;
    stUp.i64ManagerBotID = 10;
    ASSERT_EQ(DM_OK, bf_ws_proj_update(&stUp, NULL, NULL));
    pump_ms(30u);
    (void)iPend;
  }

  memset(&stCfg, 0, sizeof(stCfg));
  ASSERT_EQ(DM_OK, bf_acp_pool_config_get(&stCfg));
  stCfg.u32TurnSilenceTimeoutMs = 120u;
  stCfg.u32WatchdogTickMs = 35u;
  ASSERT_EQ(DM_OK, bf_acp_pool_config_set(&stCfg));

  g_u32TerminalCount = 0u;
  g_acLastTerminalErrCode[0] = '\0';
  g_u32DispatchCount = 0u;
  g_acLastDispatchedPrompt[0] = '\0';

  pstP = setup_fake_proc(1u, DM_FALSE, "agy");
  pstS = setup_fake_slot(1u, pstP, 11, 101, 501, "sess_wd1");
  pstS->u32ToolCallsThisTurn = 1u; /* RC-1: must NOT grant infinite immunity! */
  pstR = setup_fake_runner(0u, 1u, 1, 11, 101, 501, "agy");
  bf_acp__presence_timer_sync();

  /* Advance past silence timeout */
  wd_sleep_ms(160u);
  ASSERT_EQ(DM_FALSE, bf_acp_is_bot_making_progress(11));
  pump_ms(120u);

  ASSERT_EQ(DM_FALSE, pstR->bUsed);
  ASSERT_STR_EQ(g_acLastTerminalErrCode, "TURN_SILENCE_TIMEOUT");
  ASSERT_EQ(DM_OK, query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 501, acStatus,
                                  sizeof(acStatus)));
  ASSERT_STR_EQ(acStatus, "error");
  memset(&stPres, 0, sizeof(stPres));
  ASSERT_EQ(DM_OK, push_presence_get(11, &stPres));
  ASSERT_EQ(BF_BOT_ST_ERROR, stPres.eState);

  ASSERT_EQ(DM_OK, query_str_sync("SELECT status FROM task_item WHERE id=?1;", 701, acStatus,
                                  sizeof(acStatus)));
  ASSERT_STR_EQ(acStatus, "BLOCKED");
  ASSERT_TRUE(g_u32DispatchCount >= 1u);
  ASSERT_EQ(10, g_i64LastDispatchedBotID);
  ASSERT_TRUE(NULL != strstr(g_acLastDispatchedPrompt, "[TURN_FAULT err=TURN_SILENCE_TIMEOUT"));
  return 0;
}

static int tc_wd_02_shared_mux_isolation(void)
{
  bf_acp_proc_st *pstP = setup_fake_proc(2u, DM_TRUE, "agy");
  bf_acp_slot_st *pstSA = setup_fake_slot(2u, pstP, 21, 201, 511, "sess_mux_a");
  bf_acp_slot_st *pstSB = setup_fake_slot(3u, pstP, 22, 202, 512, "sess_mux_b");
  bf_acp_turn_runner_st *pstRA = setup_fake_runner(1u, 2u, 1, 21, 201, 511, "agy");
  bf_acp_turn_runner_st *pstRB = setup_fake_runner(2u, 3u, 1, 22, 202, 512, "agy");
  const char *pcChunkA = "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\","
                         "\"params\":{\"sessionId\":\"sess_mux_a\",\"update\":{\"sessionUpdate\":"
                         "\"agent_message_chunk\",\"content\":{\"text\":\"hi\"}}}}";
  uint64 u64OldRxB = 0u;
  int iLoop = 0;

  ASSERT_EQ(
      DM_OK,
      exec_sql_sync("INSERT OR REPLACE INTO "
                    "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
                    "VALUES(511,'tu_511',1,201,21,'streaming',1000,0);"
                    "INSERT OR REPLACE INTO "
                    "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
                    "VALUES(512,'tu_512',1,202,22,'streaming',1000,0);"));

  u64OldRxB = pstSB->u64LastRxMonoMs;
  bf_acp__presence_timer_sync();
  for (iLoop = 0; iLoop < 5; iLoop++)
  {
    wd_sleep_ms(40u);
    ASSERT_EQ(DM_OK, bf_acp__proc_decode_line(pstP, pcChunkA, strlen(pcChunkA)));
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  pump_ms(60u);

  /* Slot B must NOT have had its rx clock bumped by Slot A's traffic, and MUST have timed out! */
  ASSERT_EQ(u64OldRxB, pstSB->u64LastRxMonoMs);
  ASSERT_EQ(DM_FALSE, pstRB->bUsed);
  ASSERT_EQ(DM_TRUE, pstRA->bUsed);
  ASSERT_TRUE(pstSA->u64LastRxMonoMs > u64OldRxB);
  bf_acp__runner_clear(pstRA);
  return 0;
}

static int tc_wd_03_fast_fail_all_4_ingresses(void)
{
  bf_acp_fatal_err_st stFat;
  int64 i64Now = 1766000000000LL;
  bf_acp_proc_st *pstP = NULL;
  bf_acp_turn_runner_st *pstR = NULL;
  bf_acp_update_ev_st stEv;

  /* 1) Classifier: ISO-8601 reset_at, retry_after, default_ttl */
  ASSERT_EQ(DM_TRUE, bf_acp__watchdog_classify_fatal(
                         "RESOURCE_EXHAUSTED: quota exceeded, resets at 2025-12-18T10:00:00Z",
                         i64Now, &stFat));
  ASSERT_STR_EQ(stFat.acErrCode, "QUOTA_EXHAUSTED");
  ASSERT_STR_EQ(stFat.acTtlSource, "reset_at");
  ASSERT_TRUE(stFat.i64ResetAtUtcMs > i64Now);
  ASSERT_TRUE(stFat.u32CooldownSec >= 10u);

  ASSERT_EQ(DM_TRUE, bf_acp__watchdog_classify_fatal("HTTP 429 Too Many Requests, retry after 120s",
                                                     i64Now, &stFat));
  ASSERT_STR_EQ(stFat.acErrCode, "RATE_LIMIT_HARD");
  ASSERT_STR_EQ(stFat.acTtlSource, "retry_after");
  ASSERT_EQ(120u, stFat.u32CooldownSec);

  ASSERT_EQ(DM_TRUE,
            bf_acp__watchdog_classify_fatal("401 Unauthorized: invalid_api_key", i64Now, &stFat));
  ASSERT_STR_EQ(stFat.acErrCode, "AUTH_REQUIRED");
  ASSERT_STR_EQ(stFat.acTtlSource, "default_ttl");
  ASSERT_EQ(1800u, stFat.u32CooldownSec);

  /* 2) Ingress I-2: ACP notice(level="error") fast-fails active runner */
  bf_cluster_cooldown_reset_all();
  pstP = setup_fake_proc(3u, DM_FALSE, "agy");
  (void)setup_fake_slot(4u, pstP, 31, 301, 521, "sess_ff1");
  pstR = setup_fake_runner(3u, 4u, 1, 31, 301, 521, "agy");
  {
    const char *pcNotice =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess_ff1\","
        "\"update\":{\"sessionUpdate\":\"notice\",\"level\":\"error\",\"code\":\"429\","
        "\"message\":\"429 Too Many Requests, retry after 120s\"}}}";
    memset(&stEv, 0, sizeof(stEv));
    ASSERT_EQ(DM_OK, bf_acp_decode_update_line(4u, pcNotice, strlen(pcNotice), &stEv));
  }
  ASSERT_EQ(DM_FALSE, pstR->bUsed);
  ASSERT_EQ(DM_TRUE, bf_cluster_cooldown_check("dev_wd_local", "agy", NULL));

  /* 3) Ingress I-3: Codex method=="error" willRetry=true does NOT abort; willRetry=false DOES abort
   */
  bf_cluster_cooldown_reset_all();
  pstP = setup_fake_proc(4u, DM_FALSE, "codex");
  (void)setup_fake_slot(5u, pstP, 32, 302, 522, "thr_codex1");
  pstR = setup_fake_runner(4u, 5u, 1, 32, 302, 522, "codex");
  {
    const char *pcRetry = "{\"method\":\"error\",\"params\":{\"willRetry\":true,\"error\":{"
                          "\"message\":\"429 transient\"}}}";
    const char *pcFatal = "{\"method\":\"error\",\"params\":{\"willRetry\":false,\"error\":{"
                          "\"message\":\"insufficient_quota\"}}}";
    memset(&stEv, 0, sizeof(stEv));
    ASSERT_EQ(DM_OK, bf_acp_decode_update_line(5u, pcRetry, strlen(pcRetry), &stEv));
    ASSERT_EQ(DM_TRUE, pstR->bUsed);
    memset(&stEv, 0, sizeof(stEv));
    ASSERT_EQ(DM_OK, bf_acp_decode_update_line(5u, pcFatal, strlen(pcFatal), &stEv));
    ASSERT_EQ(DM_FALSE, pstR->bUsed);
  }
  ASSERT_EQ(DM_TRUE, bf_cluster_cooldown_check("dev_wd_local", "codex", NULL));

  /* 4) Ingress I-4: Non-JSON raw stderr fatal line aborts active runner */
  bf_cluster_cooldown_reset_all();
  pstP = setup_fake_proc(5u, DM_FALSE, "claude");
  (void)setup_fake_slot(6u, pstP, 33, 303, 523, "sess_raw1");
  pstR = setup_fake_runner(5u, 6u, 1, 33, 303, 523, "claude");
  {
    const char *pcRaw = "Error: 401 Unauthorized - login required";
    memset(&stEv, 0, sizeof(stEv));
    (void)bf_acp_decode_update_line(6u, pcRaw, strlen(pcRaw), &stEv);
  }
  ASSERT_EQ(DM_FALSE, pstR->bUsed);
  ASSERT_EQ(DM_TRUE, bf_cluster_cooldown_check("dev_wd_local", "claude", NULL));
  bf_cluster_cooldown_reset_all();
  return 0;
}

static int tc_wd_04_preslot_and_exemptions(void)
{
  bf_acp_turn_runner_st *pstR = setup_fake_runner(6u, 0u, 1, 41, 401, 531, "agy");
  char acStatus[64];

  ASSERT_EQ(DM_OK,
            exec_sql_sync(
                "INSERT OR REPLACE INTO "
                "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
                "VALUES(531,'tu_531',1,401,41,'starting',1000,0);"
                "INSERT OR REPLACE INTO "
                "task_item(id,task_uid,proj_id,assignee_bot_id,title,status,created_ms,updated_ms) "
                "VALUES(704,'tk_wd4',1,41,'PreSlot Task','DOING',1000,1000);"));

  pstR->bPromptSent = DM_FALSE;
  pstR->u64LastProgressMonoMs = (uint64)bf_now_mono_ms() - 500u;

  /* Exempt when bWaitCancelSettle or bWaitUpdaterSettle */
  pstR->bWaitCancelSettle = DM_TRUE;
  ASSERT_EQ(1u, bf_acp__runner_tick_liveness(pstR, (uint64)bf_now_mono_ms()));
  ASSERT_EQ(DM_TRUE, pstR->bUsed);
  pstR->bWaitCancelSettle = DM_FALSE;

  pstR->bWaitUpdaterSettle = DM_TRUE;
  ASSERT_EQ(1u, bf_acp__runner_tick_liveness(pstR, (uint64)bf_now_mono_ms()));
  ASSERT_EQ(DM_TRUE, pstR->bUsed);
  pstR->bWaitUpdaterSettle = DM_FALSE;

  /* Now watchdog MUST fire cleanly on u32SlotID == 0 without crashing */
  ASSERT_EQ(0u, bf_acp__runner_tick_liveness(pstR, (uint64)bf_now_mono_ms()));
  ASSERT_EQ(DM_FALSE, pstR->bUsed);
  pump_ms(60u);
  ASSERT_EQ(DM_OK, query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 531, acStatus,
                                  sizeof(acStatus)));
  ASSERT_STR_EQ(acStatus, "error");
  ASSERT_EQ(DM_OK, query_str_sync("SELECT status FROM task_item WHERE id=?1;", 704, acStatus,
                                  sizeof(acStatus)));
  ASSERT_STR_EQ(acStatus, "BLOCKED");
  return 0;
}

static int tc_wd_05_r3_single_slot_routes_preempt_promote_sess(void)
{
  bf_acp_proc_st *pstP = setup_fake_proc(6u, DM_FALSE, "agy");
  bf_acp_slot_st *pstS = setup_fake_slot(7u, pstP, 51, 501, 541, "sess_keep_me");
  bf_acp_turn_runner_st *pstR = setup_fake_runner(7u, 7u, 1, 51, 501, 541, "agy");
  char acBuf[128];

  ASSERT_EQ(
      DM_OK,
      exec_sql_sync(
          "INSERT OR REPLACE INTO "
          "chat_bot(id,bot_uid,proj_id,name,role_name,created_ms,updated_ms) "
          "VALUES(51,'bot_w51',1,'W51','worker',1000,1000);"
          "INSERT OR REPLACE INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
          "VALUES(501,'conv_501',1,'dm_human','C501',1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
          "VALUES(541,'tu_541',1,501,51,'streaming',1000,0);"
          "INSERT OR REPLACE INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,"
          "msg_kind,body_text,turn_id,status,created_ms,updated_ms) "
          "VALUES(9001,'msg_stream_541',501,1,'bot',51,'reply','',541,'streaming',1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_session_ref(bot_id,device_id,vendor,native_sess_id,created_ms,updated_ms) "
          "VALUES(51,'dev_wd_local','agy','native_sess_keep_51',1000,1000);"));

  /* Populate FIFO route + held async req + preempt resume pending */
  pstS->u32PromptRouteCount = 1u;
  pstS->astPromptRoutes[0].u64ReqID = 999u;
  pstS->astPromptRoutes[0].i64ConvID = 501;
  pstS->astPromptRoutes[0].i64TurnID = 541;
  pstS->astPromptRoutes[0].i64MsgID = 9001;
  pstS->u64HeldAsyncPromptReqID = 888u;
  pstS->stPreemptResume.bPending = DM_TRUE;
  pstS->stPreemptResume.i64ConvID = 8;

  pstR->i64StreamingMsgID = 9001;
  pstR->i64StreamingConvSeq = 1;
  pstR->u64LastProgressMonoMs = (uint64)bf_now_mono_ms() - 500u;
  pstS->u64LastRxMonoMs = pstR->u64LastProgressMonoMs;

  ASSERT_EQ(DM_TRUE, bf_acp__watchdog_tick_runner(pstR, (uint64)bf_now_mono_ms()));
  pump_ms(80u);

  /* FIFO & held req cleared, preempt resume cleared (0 wrong resume) */
  ASSERT_EQ(0u, pstS->u32PromptRouteCount);
  ASSERT_EQ(0u, pstS->u64HeldAsyncPromptReqID);
  ASSERT_EQ(DM_FALSE, pstS->stPreemptResume.bPending);

  /* Pre-created chat_msg promoted in-place to status='error' with 0 duplicate rows */
  ASSERT_EQ(1, query_int_sync("SELECT COUNT(*) FROM chat_msg WHERE turn_id=?1;", 541));
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT status FROM chat_msg WHERE id=?1;", 9001, acBuf, sizeof(acBuf)));
  ASSERT_STR_EQ(acBuf, "error");

  /* native_sess_id preserved intact */
  ASSERT_EQ(DM_OK, query_str_sync("SELECT native_sess_id FROM chat_session_ref WHERE bot_id=?1;",
                                  51, acBuf, sizeof(acBuf)));
  ASSERT_STR_EQ(acBuf, "native_sess_keep_51");
  return 0;
}

int main(void)
{
  char acDir[256];
  char acDbPath[320];
  bf_svc_push_hooks_st stPushHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_task_hooks_st stTaskHooks;
  bf_api_acp_hooks_st stAcpHooks;
  int iRc = 0;

  (void)snprintf(acDir, sizeof(acDir), "bf620_wd_test_%lld", (long long)bf_now_utc_ms());
  (void)dm_fs_mkdir_p(acDir, 0700);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/test.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(DM_OK, dm_db_open(acDbPath));
  ASSERT_EQ(DM_OK, bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = test__push_send;
  ASSERT_EQ(DM_OK, bf_svc_push_init(&stPushHooks));
  ASSERT_EQ(DM_OK, bf_svc_push_sub_add_local_only(1u, 0xFFFFFFFFu));
  ASSERT_EQ(DM_OK, bf_svc_sync_init(NULL));
  ASSERT_EQ(DM_OK, bf_svc_sec_init(NULL));

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_wd_local";
  stWsHooks.pcLocalOs = dm_os_platform_tag();
  ASSERT_EQ(DM_OK, bf_biz_workspace_init(&stWsHooks));

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_wd_local";
  stChatHooks.pfOnDispatch = test__on_chat_dispatch;
  ASSERT_EQ(DM_OK, bf_biz_chat_init(&stChatHooks));

  memset(&stTaskHooks, 0, sizeof(stTaskHooks));
  ASSERT_EQ(DM_OK, bf_biz_task_init(&stTaskHooks));

  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.pcDataDir = acDir;
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ(DM_OK, bf_api_acp_init(&stAcpHooks));
  dm_set_init_phase(DM_FALSE);

  if (0 == iRc)
    iRc = tc_wd_01_local_tool_calling_timeout();
  if (0 == iRc)
    iRc = tc_wd_02_shared_mux_isolation();
  if (0 == iRc)
    iRc = tc_wd_03_fast_fail_all_4_ingresses();
  if (0 == iRc)
    iRc = tc_wd_04_preslot_and_exemptions();
  if (0 == iRc)
    iRc = tc_wd_05_r3_single_slot_routes_preempt_promote_sess();

  bf_api_acp_fini();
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

  if (0u != dm_mem_leaked_bytes())
  {
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", dm_mem_leaked_bytes());
    iRc = 1;
  }
  if (0 == iRc)
  {
    printf("[PASS] test_bf620_watchdog (TC-WD-01..05)\n");
  }
  return iRc;
}
