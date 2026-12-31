/**
 ******************************************************************************
 * @file    test_wave1_bf622_623_anom15.c
 * @brief   Wave 1 Slice A 专项 L1 单元测试全集（LLD §6.1(1)）：
 *          - TC-W1-01: Migration #9 chat_session_ref 无损合并去 conv_id；
 *          - TC-W1-02: 单热槽跨窗抢话 stPreemptResume 守卫与 cancel_settled 收尾；
 *          - TC-W1-03: ANOM-15 15s 开场封口 + 异步预建缓冲 0 msg_id=0 + 12s 静默封口 +
 *                      Held ReqID 闭环 + Track 1 / Track 2 单轨互斥；
 *          - TC-W1-04: F-1b 离线 32 上限 -207012 & 5921 撤回 / F-2 dm_bot 0 互唤 &
 *                      [TURN_FAULT 白名单 / F-3 bf_task_list_ex 分页 / F-5 退休隐藏 /
 *                      F-6 空闲回收避开武装态与异步流 / F-7 FNV-1a 记忆指纹去重 /
 *                      S-1 M3 同步终态不可回退守卫。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"
#include "biz/task/bf_biz_task.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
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

static void run_loop_ms(uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
}

static int make_tmp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  if (0 != dm_os_tmpdir(acTmp, &uLen))
  {
    return -1;
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  if (DM_OK != dm_crypto_random(au8Rand, sizeof(au8Rand)))
  {
    return -1;
  }
  (void)snprintf(pcOut, uCap, "%s/bf_w1_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  return (DM_OK == dm_fs_mkdir_p(pcOut, 0700)) ? 0 : -1;
}

typedef struct w1_bot_wait
{
  int iPending;
  int iRc;
  bf_chat_bot_create_out_st stOut;
} w1_bot_wait_st;

static void on_bot_done(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                        dm_io void *pvUser)
{
  w1_bot_wait_st *pstW = (w1_bot_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct w1_send_wait
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} w1_send_wait_st;

static void on_send_done(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                         dm_io void *pvUser)
{
  w1_send_wait_st *pstW = (w1_send_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct w1_wd_wait
{
  int iPending;
  int iRc;
} w1_wd_wait_st;

static void on_wd_done(dm_in int iRc, dm_in const bf_chat_withdraw_out_st *pstOut,
                       dm_io void *pvUser)
{
  w1_wd_wait_st *pstW = (w1_wd_wait_st *)pvUser;
  (void)pstOut;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

typedef struct w1_conv_list_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
} w1_conv_list_wait_st;

static void on_conv_list_done(dm_in int iRc, dm_in const bf_chat_conv_st *pastConvs,
                              dm_in uint32 u32Count, dm_io void *pvUser)
{
  w1_conv_list_wait_st *pstW = (w1_conv_list_wait_st *)pvUser;
  (void)pastConvs;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  pstW->iPending = 0;
}

typedef struct w1_worker_wait
{
  int iPending;
  int iRc;
  int64 i64BotID;
  int64 i64DmBotConvID;
} w1_worker_wait_st;

static void on_worker_spawn_done(dm_in int iRc, dm_in const bf_chat_worker_spawn_out_st *pstOut,
                                 dm_io void *pvUser)
{
  w1_worker_wait_st *pstW = (w1_worker_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->i64BotID = pstOut->stBot.i64ID;
  }
  pstW->iPending = 0;
}

typedef struct w1_retire_wait
{
  int iPending;
  int iRc;
} w1_retire_wait_st;

static void on_worker_retire_done(dm_in int iRc, dm_in const bf_chat_worker_retire_out_st *pstOut,
                                  dm_io void *pvUser)
{
  w1_retire_wait_st *pstW = (w1_retire_wait_st *)pvUser;
  (void)pstOut;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

typedef struct w1_task_create_wait
{
  int iPending;
  int iRc;
  int64 i64TaskID;
} w1_task_create_wait_st;

static void on_task_created(dm_in int iRc, dm_in const bf_task_create_res_st *pstRes,
                            dm_io void *pvUser)
{
  w1_task_create_wait_st *pstW = (w1_task_create_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64TaskID = (NULL != pstRes) ? pstRes->i64ID : 0;
  pstW->iPending = 0;
}

typedef struct w1_task_list_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  uint32 u32TotalCount;
  bool_t bHasMore;
} w1_task_list_wait_st;

static void on_task_list_done(dm_in int iRc, dm_in const bf_task_list_res_st *pstRes,
                              dm_io void *pvUser)
{
  w1_task_list_wait_st *pstW = (w1_task_list_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->u32Count = pstRes->u32Count;
    pstW->u32TotalCount = pstRes->u32TotalCount;
    pstW->bHasMore = pstRes->bHasMore;
  }
  pstW->iPending = 0;
}

typedef struct w1_hist_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  char acLastBody[512];
  char acLastStatus[32];
  int64 i64LastMsgID;
} w1_hist_wait_st;

static void on_hist_done(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs, dm_in uint32 u32Count,
                         dm_in bool_t bHasMore, dm_io void *pvUser)
{
  w1_hist_wait_st *pstW = (w1_hist_wait_st *)pvUser;
  uint32 u32I = 0u;
  (void)bHasMore;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  for (u32I = 0u; (DM_OK == iRc) && (NULL != pastMsgs) && (u32I < u32Count); u32I++)
  {
    if (0 == strcmp(pastMsgs[u32I].acSenderType, "bot"))
    {
      pstW->i64LastMsgID = pastMsgs[u32I].i64ID;
      bf_str_copy(pstW->acLastStatus, sizeof(pstW->acLastStatus), pastMsgs[u32I].acStatus);
      bf_str_copy(pstW->acLastBody, sizeof(pstW->acLastBody),
                  (NULL != pastMsgs[u32I].pcBodyText) ? pastMsgs[u32I].pcBodyText : "");
    }
  }
  pstW->iPending = 0;
}

typedef struct w1_sql_query
{
  const char *pcSql;
  int64 i64Val;
  char acText[512];
  int iPending;
  int iRc;
} w1_sql_query_st;

static int sql_query_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  w1_sql_query_st *pstQ = (w1_sql_query_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstQ->pcSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstQ->i64Val = dm_db_col_int64(pstS, 0);
    bf_str_copy(pstQ->acText, sizeof(pstQ->acText), dm_db_col_text(pstS, 0));
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void on_sql_done(dm_in int iRc, dm_io void *pvUser)
{
  w1_sql_query_st *pstQ = (w1_sql_query_st *)pvUser;
  pstQ->iRc = iRc;
  pstQ->iPending = 0;
}

static int run_sql_scalar(const char *pcSql, int64 *pi64Out, char *pcTextOut, size_t uCap)
{
  w1_sql_query_st stQ;
  memset(&stQ, 0, sizeof(stQ));
  stQ.pcSql = pcSql;
  stQ.iPending = 1;
  if (DM_OK != dm_db_submit(sql_query_job, on_sql_done, &stQ))
  {
    return -1;
  }
  wait_zero(&stQ.iPending);
  if (DM_OK != stQ.iRc)
  {
    return -1;
  }
  if (NULL != pi64Out)
  {
    *pi64Out = stQ.i64Val;
  }
  if ((NULL != pcTextOut) && (uCap > 0u))
  {
    bf_str_copy(pcTextOut, uCap, stQ.acText);
  }
  return 0;
}

/* ========================================================================== */
/* TC-W1-01: Migration #9 chat_session_ref 无损合并与物理去 conv_id 列          */
/* ========================================================================== */

static int test_w1_01_migration_v9_lossless_merge(void)
{
  char acDir[256];
  char acDb[320];
  dm_db_st *pstDb = NULL;
  dm_stmt_st *pstS = NULL;
  int iHasConvCol = 0;
  int64 i64Cnt = 0;
  char acSess[64];
  char acSummary[128];
  char acMeta[256];
  int64 i64Compact = 0;
  int64 i64Pending = 0;

  ASSERT_EQ(make_tmp_dir("mig9", acDir, sizeof(acDir)), 0);
  (void)snprintf(acDb, sizeof(acDb), "%s/mig9.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  pstDb = dm_db_init_handle();
  ASSERT_TRUE(NULL != pstDb);

  /* 构建旧 v8 结构 chat_session_ref（含 conv_id 列），同 bot_id=101 跨 3 个 conv 插入 3 条记录 */
  ASSERT_EQ(
      dm_db_exec(
          pstDb,
          "CREATE TABLE chat_session_ref ("
          "  id INTEGER PRIMARY KEY AUTOINCREMENT, bot_id INTEGER NOT NULL,"
          "  conv_id INTEGER NOT NULL, device_id TEXT NOT NULL, vendor TEXT NOT NULL,"
          "  native_sess_id TEXT NOT NULL DEFAULT '', cwd_norm TEXT NOT NULL DEFAULT '',"
          "  skip_perms INTEGER NOT NULL DEFAULT 0, created_ms INTEGER NOT NULL,"
          "  updated_ms INTEGER NOT NULL, compact_count INTEGER NOT NULL DEFAULT 0,"
          "  watermark_zone TEXT NOT NULL DEFAULT 'GREEN', last_handoff_ms INTEGER NOT NULL "
          "DEFAULT 0,"
          "  last_compact_ms INTEGER NOT NULL DEFAULT 0, handoff_count INTEGER NOT NULL DEFAULT 0,"
          "  handoff_pending_inject INTEGER NOT NULL DEFAULT 0,"
          "  handoff_summary_text TEXT NOT NULL DEFAULT '',"
          "  handoff_meta_json TEXT NOT NULL DEFAULT '{}',"
          "  UNIQUE (bot_id, conv_id, device_id, vendor));"
          "INSERT INTO chat_session_ref(bot_id, conv_id, device_id, vendor, native_sess_id, "
          "  cwd_norm, skip_perms, created_ms, updated_ms, compact_count, watermark_zone, "
          "  handoff_count, handoff_pending_inject, handoff_summary_text, handoff_meta_json) "
          "VALUES "
          "(101, 1, 'dev_a', 'agy', 'sess_latest_101', '/proj/a', 1, 1000, 9000, 1, 'GREEN', 1, 0, "
          "'', "
          " '{\"redline_rev\":2,\"pinned_redlines\":[\"old\"]}'),"
          "(101, 2, 'dev_a', 'agy', 'sess_older_101', '/proj/b', 0, 800, 5000, 4, 'ORANGE', 3, 0, "
          "'', "
          " '{\"redline_rev\":5,\"pinned_redlines\":[\"keep_high_rev\"]}'),"
          "(101, 3, 'dev_a', 'agy', '', '/proj/c', 0, 900, 7000, 2, 'YELLOW', 2, 1, "
          " 'HANDOFF_V9_MUST_KEEP', '{\"redline_rev\":3}');"),
      DM_OK);

  ASSERT_EQ(bf_chat__migrate_session_ref_v9_init(pstDb), DM_OK);
  /* 幂等再次执行必须直接成功 */
  ASSERT_EQ(bf_chat__migrate_session_ref_v9_init(pstDb), DM_OK);

  /* 验证 conv_id 列已物理删除 */
  ASSERT_EQ(dm_db_prep(pstDb, "PRAGMA table_info(chat_session_ref);", &pstS), DM_OK);
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    if (0 == strcmp(dm_db_col_text(pstS, 1), "conv_id"))
    {
      iHasConvCol = 1;
    }
  }
  dm_db_finalize(pstS);
  ASSERT_EQ(iHasConvCol, 0);

  /* 验证 3 行无损归并成 1 行，保留全部高价值字段 */
  ASSERT_EQ(dm_db_prep(pstDb,
                       "SELECT COUNT(*), native_sess_id, compact_count, handoff_pending_inject, "
                       "handoff_summary_text, handoff_meta_json "
                       "FROM chat_session_ref WHERE bot_id=101;",
                       &pstS),
            DM_OK);
  ASSERT_EQ(dm_db_step(pstS), DM_DB_ROW);
  i64Cnt = dm_db_col_int64(pstS, 0);
  bf_str_copy(acSess, sizeof(acSess), dm_db_col_text(pstS, 1));
  i64Compact = dm_db_col_int64(pstS, 2);
  i64Pending = dm_db_col_int64(pstS, 3);
  bf_str_copy(acSummary, sizeof(acSummary), dm_db_col_text(pstS, 4));
  bf_str_copy(acMeta, sizeof(acMeta), dm_db_col_text(pstS, 5));
  dm_db_finalize(pstS);

  ASSERT_EQ(i64Cnt, 1);
  ASSERT_STR_EQ(acSess, "sess_latest_101");
  ASSERT_EQ(i64Compact, 4);
  ASSERT_EQ(i64Pending, 1);
  ASSERT_STR_EQ(acSummary, "HANDOFF_V9_MUST_KEEP");
  ASSERT_TRUE(NULL != strstr(acMeta, "keep_high_rev"));
  ASSERT_TRUE(NULL != strstr(acMeta, "\"redline_rev\":5"));

  dm_set_init_phase(DM_FALSE);
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] TC-W1-01: Migration #9 lossless merge & physical conv_id drop\n");
  return 0;
}

/* ========================================================================== */
/* TC-W1-02 & TC-W1-03: Preempt 守卫 + ANOM-15 单轨互斥异步唤醒全链路           */
/* ========================================================================== */

static uint32 g_u32ZeroMsgIdPushCnt = 0u;
static uint32 g_u32ValidMsgIdPushCnt = 0u;

static int on_w1_push_emit(dm_in uint16 u16TopicID, dm_in const char *pcKey,
                           dm_in const char *pcJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)pcKey;
  (void)u32Len;
  (void)pvUser;
  if ((BF_TOPIC_TURN_STREAM == u16TopicID) && (NULL != pcJson) &&
      (NULL != strstr(pcJson, "\"kind\":\"chunk\"")))
  {
    if (NULL != strstr(pcJson, "\"msg_id\":0"))
    {
      g_u32ZeroMsgIdPushCnt++;
    }
    else if (NULL != strstr(pcJson, "\"msg_id\":"))
    {
      g_u32ValidMsgIdPushCnt++;
    }
  }
  return DM_OK;
}

static int test_w1_02_03_preempt_and_anom15(void)
{
  char acDir[256];
  char acDb[320];
  bf_biz_chat_hooks_st stChatH;
  bf_api_acp_hooks_st stAcpH;
  bf_chat_bot_create_in_st stBIn;
  w1_bot_wait_st stBW;
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_acp_update_ev_st stEv;
  uint64 u64Now = 0u;

  ASSERT_EQ(make_tmp_dir("anom15", acDir, sizeof(acDir)), 0);
  (void)snprintf(acDb, sizeof(acDb), "%s/anom15.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_local";
  stChatH.pfPushEmit = on_w1_push_emit;
  ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);
  memset(&stAcpH, 0, sizeof(stAcpH));
  stAcpH.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ(bf_api_acp_init(&stAcpH), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 622;
  stBIn.pcName = "Wave1Brain";
  stBIn.pcVendor = "agy";
  stBIn.pcExecDeviceID = "dev_local";
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, on_bot_done, &stBW), DM_OK);
  wait_zero(&stBW.iPending);
  ASSERT_EQ(stBW.iRc, DM_OK);

  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = BF_PROC_H_INVALID;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64ProjID = 622;
  pstSlot->i64BotID = stBW.stOut.i64BotID;
  pstSlot->i64ConvID = stBW.stOut.i64DmConvID;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_str_copy(pstSlot->acDeviceID, sizeof(pstSlot->acDeviceID), "dev_local");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "sess_w1_brain");

  /* 1. stPreemptResume 守卫：dm_human 不记录；dm_bot 记录；连续抢占不覆写；手动 clear 清零 */
  {
    bf_acp_turn_runner_st stR;
    memset(&stR, 0, sizeof(stR));
    stR.i64BotID = stBW.stOut.i64BotID;
    stR.i64ConvID = 1001;
    stR.i64TurnID = 2001;
    bf_str_copy(stR.acConvKind, sizeof(stR.acConvKind), "dm_human");
    bf_acp__preempt_mark_pending(pstSlot, &stR);
    ASSERT_EQ(pstSlot->stPreemptResume.bPending, DM_FALSE);

    bf_str_copy(stR.acConvKind, sizeof(stR.acConvKind), "dm_bot");
    stR.i64ConvID = 1002;
    bf_acp__preempt_mark_pending(pstSlot, &stR);
    ASSERT_EQ(pstSlot->stPreemptResume.bPending, DM_TRUE);
    ASSERT_EQ(pstSlot->stPreemptResume.i64ConvID, 1002);

    /* 连续第二次抢占绝不覆写首条挂起 */
    stR.i64ConvID = 1003;
    bf_acp__preempt_mark_pending(pstSlot, &stR);
    ASSERT_EQ(pstSlot->stPreemptResume.i64ConvID, 1002);

    bf_acp_clear_preempt_resume(stBW.stOut.i64BotID);
    ASSERT_EQ(pstSlot->stPreemptResume.bPending, DM_FALSE);
  }
  printf("  [PASS] TC-W1-02: stPreemptResume dm_human skip, no-overwrite & manual clear\n");

  /* 2. ANOM-15 Track 1: 武装 -> 未归属帧触发预建缓冲（0 msg_id=0） -> 预建返回刷新 -> 12s 静默封口
   * -> Held ReqID 闭环 + F-6 避开武装态与异步流 */
  g_u32ZeroMsgIdPushCnt = 0u;
  g_u32ValidMsgIdPushCnt = 0u;
  bf_acp__async_on_tool_observe(pstSlot, stBW.stOut.i64DmConvID, "invoke_subagent");
  ASSERT_EQ(pstSlot->bAsyncSubagentArmed, DM_TRUE);
  ASSERT_EQ(pstSlot->i64LastAsyncOriginConvID, stBW.stOut.i64DmConvID);
  pstSlot->u64HeldAsyncPromptReqID = 8888u;

  /* F-6 守卫：武装态 <30m 绝不被 600s 回收 */
  u64Now = (uint64)bf_now_mono_ms();
  pstSlot->u64LastActiveMonoMs = u64Now;
  ASSERT_EQ(bf_acp_pool_sweep_idle(u64Now + 700000ull), 0u);
  ASSERT_EQ(pstSlot->bUsed, DM_TRUE);

  /* 发送未归属流式帧 -> 进入 bPrecreateInFlight 缓冲（0 msg_id=0 推送） */
  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_TEXT_CHUNK;
  bf_str_copy(stEv.acText, sizeof(stEv.acText), "ASYNC_SUBAGENT_RESULT_PART_1 ");
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(pstSlot, &stEv), DM_TRUE);
  ASSERT_EQ(pstSlot->bAsyncStreamActive, DM_TRUE);
  pstRun = bf_acp__runner_find_by_slot(1u);
  ASSERT_TRUE(NULL != pstRun);
  ASSERT_EQ(pstRun->bPrecreateInFlight, DM_TRUE);
  ASSERT_EQ(g_u32ZeroMsgIdPushCnt, 0u);

  /* 预建完成前又到达第 2 帧 -> 继续安全缓冲，仍 0 msg_id=0 */
  bf_str_copy(stEv.acText, sizeof(stEv.acText), "PART_2_COMPLETE");
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(pstSlot, &stEv), DM_TRUE);
  ASSERT_EQ(g_u32ZeroMsgIdPushCnt, 0u);

  /* 泵事件循环让 bf_chat_async_turn_open 落库并返回永久 msg_id */
  run_loop_ms(80u);
  ASSERT_EQ(pstRun->bPrecreateInFlight, DM_FALSE);
  ASSERT_TRUE(pstRun->i64TurnID > 0);
  ASSERT_TRUE(pstRun->i64StreamingMsgID > 0);
  ASSERT_TRUE(pstRun->i64StreamingConvSeq > 0);
  ASSERT_EQ(g_u32ZeroMsgIdPushCnt, 0u);

  /* F-6 守卫：异步流进行中即使超过 30m 仍绝不回收 */
  ASSERT_EQ(bf_acp_pool_sweep_idle(u64Now + 2500000ull), 0u);
  ASSERT_EQ(pstSlot->bUsed, DM_TRUE);

  /* 单轨 ACP 异步 tick 在活跃期内未超 12s 绝不误封口 */
  ASSERT_EQ(bf_acp__async_tick_slot(pstSlot, (uint64)bf_now_mono_ms()), DM_FALSE);
  ASSERT_EQ(pstSlot->bAsyncStreamActive, DM_TRUE);

  /* 12s 静默封口 -> 异步轮收口为 done，内容完整落库 */
  u64Now = (uint64)bf_now_mono_ms() + BF_ACP_ASYNC_QUIET_SEAL_MS + 1000ull;
  ASSERT_EQ(bf_acp__stream_persist_tick_runner(pstRun, u64Now), DM_TRUE);
  ASSERT_EQ(pstSlot->bAsyncStreamActive, DM_FALSE);
  run_loop_ms(80u);
  {
    w1_hist_wait_st stH;
    memset(&stH, 0, sizeof(stH));
    stH.iPending = 1;
    ASSERT_EQ(bf_chat_msg_history(stBW.stOut.i64DmConvID, 0, 10u, on_hist_done, &stH), DM_OK);
    wait_zero(&stH.iPending);
    ASSERT_EQ(stH.iRc, DM_OK);
    ASSERT_STR_EQ(stH.acLastStatus, "done");
    ASSERT_TRUE(NULL != strstr(stH.acLastBody, "ASYNC_SUBAGENT_RESULT_PART_1 PART_2_COMPLETE"));
  }

  /* Held ReqID 8888 终态到达 -> 干净解除武装，允许 F-6 空闲回收 */
  ASSERT_EQ(bf_acp__async_try_consume_held_resp(pstSlot, 8888u, DM_FALSE, "end_turn"), DM_TRUE);
  ASSERT_EQ(pstSlot->u64HeldAsyncPromptReqID, 0u);
  ASSERT_EQ(pstSlot->bAsyncSubagentArmed, DM_FALSE);

  /* F-6: 解除武装后空闲 >600s 精确回收槽位 */
  u64Now = (uint64)bf_now_mono_ms();
  pstSlot->u64LastActiveMonoMs = u64Now;
  ASSERT_EQ(bf_acp_pool_sweep_idle(u64Now + 650000ull), 1u);
  ASSERT_EQ(pstSlot->bUsed, DM_FALSE);

  bf_api_acp_fini();
  run_loop_ms(40u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf(
      "  [PASS] TC-W1-03: ANOM-15 precreate buffer (0 msg_id=0), 12s quiet seal, held req & F-6\n");
  return 0;
}

/* ========================================================================== */
/* TC-W1-04: F-1b / F-2 / F-3 / F-5 / F-7 / S-1 M3 同步终态不可回退守卫        */
/* ========================================================================== */

static bool_t on_w1_is_dev_online(dm_in const char *pcDevID, dm_io void *pvUser)
{
  (void)pvUser;
  return (0 == strcmp(pcDevID, "dev_offline")) ? DM_FALSE : DM_TRUE;
}

static int test_w1_04_features_f1b_f2_f3_f5_f7_s1(void)
{
  char acDir[256];
  char acDb[320];
  bf_biz_chat_hooks_st stChatH;
  bf_api_acp_hooks_st stAcpH;
  bf_chat_bot_create_in_st stBIn;
  w1_bot_wait_st stMgrW;
  w1_bot_wait_st stOffW;
  bf_chat_msg_send_in_st stMIn;
  w1_send_wait_st stSW;
  uint32 u32I = 0u;
  int64 i64FirstOffMsg = 0;

  ASSERT_EQ(make_tmp_dir("feats", acDir, sizeof(acDir)), 0);
  (void)snprintf(acDb, sizeof(acDb), "%s/feats.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(NULL), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_local";
  stChatH.pfIsDeviceOnline = on_w1_is_dev_online;
  ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);
  memset(&stAcpH, 0, sizeof(stAcpH));
  stAcpH.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ(bf_api_acp_init(&stAcpH), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 创建主控 Bot 与离线 Bot */
  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 622;
  stBIn.pcName = "MgrBot";
  stBIn.pcVendor = "agy";
  stBIn.pcExecDeviceID = "dev_local";
  memset(&stMgrW, 0, sizeof(stMgrW));
  stMgrW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, on_bot_done, &stMgrW), DM_OK);
  wait_zero(&stMgrW.iPending);
  ASSERT_EQ(stMgrW.iRc, DM_OK);

  stBIn.pcName = "OffBot";
  stBIn.pcExecDeviceID = "dev_offline";
  memset(&stOffW, 0, sizeof(stOffW));
  stOffW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, on_bot_done, &stOffW), DM_OK);
  wait_zero(&stOffW.iPending);
  ASSERT_EQ(stOffW.iRc, DM_OK);

  /* 1. F-1b: 离线暂存上限 32，第 33 条必返 BF_CHAT_E_QUEUE_FULL(-207012)，5921 withdraw 可撤回 */
  for (u32I = 0u; u32I < 32u; u32I++)
  {
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = stOffW.stOut.i64DmConvID;
    stMIn.pcBodyText = "offline queued item";
    memset(&stSW, 0, sizeof(stSW));
    stSW.iPending = 1;
    ASSERT_EQ(bf_chat_msg_send(&stMIn, on_send_done, &stSW), DM_OK);
    wait_zero(&stSW.iPending);
    ASSERT_EQ(stSW.iRc, DM_OK);
    ASSERT_EQ(stSW.stOut.eQueueState, BF_QSTATE_QUEUED);
    ASSERT_EQ(stSW.stOut.bExecDeviceOffline, DM_TRUE);
    if (0u == u32I)
    {
      i64FirstOffMsg = stSW.stOut.i64MsgID;
    }
  }
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stOffW.stOut.i64DmConvID;
  stMIn.pcBodyText = "33rd must fail";
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, on_send_done, &stSW), DM_OK);
  wait_zero(&stSW.iPending);
  ASSERT_EQ(stSW.iRc, BF_CHAT_E_QUEUE_FULL);
  {
    w1_wd_wait_st stWd;
    memset(&stWd, 0, sizeof(stWd));
    stWd.iPending = 1;
    ASSERT_EQ(bf_chat_msg_withdraw(stOffW.stOut.i64DmConvID, i64FirstOffMsg, on_wd_done, &stWd),
              DM_OK);
    wait_zero(&stWd.iPending);
    ASSERT_EQ(stWd.iRc, DM_OK);
  }

  /* 2. F-5: 临时分身 spawn -> 开 dm_bot -> retire 同事务自动解散 dm_bot；默认隐藏，include_retired
   * 可见 */
  {
    bf_chat_worker_spawn_in_st stWIn;
    bf_chat_worker_retire_in_st stRIn;
    w1_worker_wait_st stWW;
    w1_retire_wait_st stRetW;
    w1_conv_list_wait_st stCDef;
    w1_conv_list_wait_st stCRet;
    int64 i64DmBotConv = 0;
    int64 i64Diss = 0;

    memset(&stWIn, 0, sizeof(stWIn));
    stWIn.i64ParentBotID = stMgrW.stOut.i64BotID;
    stWIn.pcLabel = "TempWorkerF5";
    memset(&stWW, 0, sizeof(stWW));
    stWW.iPending = 1;
    ASSERT_EQ(bf_chat_worker_spawn(&stWIn, on_worker_spawn_done, &stWW), DM_OK);
    wait_zero(&stWW.iPending);
    ASSERT_EQ(stWW.iRc, DM_OK);
    ASSERT_TRUE(stWW.i64BotID > 0);

    /* 为分身建 dm_bot 并校验 retire 同事务自动解散 */
    {
      bf_chat_conv_create_in_st stCIn;
      int64 ai64M[2];
      ai64M[0] = stMgrW.stOut.i64BotID;
      ai64M[1] = stWW.i64BotID;
      memset(&stCIn, 0, sizeof(stCIn));
      stCIn.i64ProjID = 622;
      stCIn.pcKind = "dm_bot";
      stCIn.pcTitle = "Mgr<->TempWorkerF5";
      stCIn.pi64MemberBotIDs = ai64M;
      stCIn.u32MemberCount = 2u;
      ASSERT_EQ(bf_chat_conv_create(&stCIn, NULL, NULL), DM_OK);
      run_loop_ms(40u);
      ASSERT_EQ(run_sql_scalar("SELECT id FROM chat_conv WHERE kind='dm_bot' ORDER BY id DESC "
                               "LIMIT 1;",
                               &i64DmBotConv, NULL, 0u),
                0);
      ASSERT_TRUE(i64DmBotConv > 0);
    }

    memset(&stRIn, 0, sizeof(stRIn));
    stRIn.i64CallerBotID = stMgrW.stOut.i64BotID;
    stRIn.i64CallerProjID = 622;
    stRIn.i64BotID = stWW.i64BotID;
    stRIn.pcReason = "done";
    memset(&stRetW, 0, sizeof(stRetW));
    stRetW.iPending = 1;
    ASSERT_EQ(bf_chat_worker_retire(&stRIn, on_worker_retire_done, &stRetW), DM_OK);
    wait_zero(&stRetW.iPending);
    ASSERT_EQ(stRetW.iRc, DM_OK);

    {
      char acSql[192];
      (void)snprintf(acSql, sizeof(acSql), "SELECT dissolved FROM chat_conv WHERE id=%lld;",
                     (long long)i64DmBotConv);
      ASSERT_EQ(run_sql_scalar(acSql, &i64Diss, NULL, 0u), 0);
      ASSERT_EQ(i64Diss, 1);
    }

    memset(&stCDef, 0, sizeof(stCDef));
    stCDef.iPending = 1;
    ASSERT_EQ(bf_chat_conv_list(622, DM_FALSE, on_conv_list_done, &stCDef), DM_OK);
    wait_zero(&stCDef.iPending);

    memset(&stCRet, 0, sizeof(stCRet));
    stCRet.iPending = 1;
    ASSERT_EQ(bf_chat_conv_list_ex(622, DM_TRUE, DM_TRUE, on_conv_list_done, &stCRet), DM_OK);
    wait_zero(&stCRet.iPending);
    ASSERT_TRUE(stCRet.u32Count > stCDef.u32Count);
  }

  /* 3. F-3: bf_task_list_ex 默认活跃态 + LIMIT 30 + offset/include_done/total_count/has_more */
  {
    bf_task_list_opts_st stOpts;
    w1_task_list_wait_st stLW;
    uint32 u32T = 0u;
    for (u32T = 0u; u32T < 35u; u32T++)
    {
      char acTitle[32];
      bf_task_create_req_st stReq;
      w1_task_create_wait_st stCW;
      (void)snprintf(acTitle, sizeof(acTitle), "W1Task_%02u", (unsigned)u32T);
      memset(&stReq, 0, sizeof(stReq));
      stReq.i64ProjID = 622;
      stReq.pcTitle = acTitle;
      stReq.i64AssigneeBotID = stMgrW.stOut.i64BotID;
      memset(&stCW, 0, sizeof(stCW));
      stCW.iPending = 1;
      ASSERT_EQ(bf_task_create(&stReq, on_task_created, &stCW), DM_OK);
      wait_zero(&stCW.iPending);
      ASSERT_EQ(stCW.iRc, DM_OK);
    }
    memset(&stOpts, 0, sizeof(stOpts));
    stOpts.i64ProjID = 622;
    memset(&stLW, 0, sizeof(stLW));
    stLW.iPending = 1;
    ASSERT_EQ(bf_task_list_ex(&stOpts, on_task_list_done, &stLW), DM_OK);
    wait_zero(&stLW.iPending);
    ASSERT_EQ(stLW.iRc, DM_OK);
    ASSERT_EQ(stLW.u32Count, 30u);
    ASSERT_EQ(stLW.u32TotalCount, 35u);
    ASSERT_EQ(stLW.bHasMore, DM_TRUE);

    stOpts.u32Offset = 30u;
    memset(&stLW, 0, sizeof(stLW));
    stLW.iPending = 1;
    ASSERT_EQ(bf_task_list_ex(&stOpts, on_task_list_done, &stLW), DM_OK);
    wait_zero(&stLW.iPending);
    ASSERT_EQ(stLW.iRc, DM_OK);
    ASSERT_EQ(stLW.u32Count, 5u);
    ASSERT_EQ(stLW.u32TotalCount, 35u);
    ASSERT_EQ(stLW.bHasMore, DM_FALSE);
  }

  /* 4. F-7: 记忆内容 FNV-1a 指纹去重（仅 updated_ms 递增内容不变 -> 0 重复重灌；内容变 ->
   * 立即重灌） */
  {
    bf_acp_slot_st stSlot;
    bf_acp_prompt_req_st stPReq;
    char *pcOut = NULL;
    size_t uLen = 0u;
    size_t uCap = 0u;

    memset(&stSlot, 0, sizeof(stSlot));
    stSlot.i64ProjID = 622;
    stSlot.i64BotID = stMgrW.stOut.i64BotID;
    stSlot.i64ConvID = stMgrW.stOut.i64DmConvID;
    stSlot.bUsed = DM_TRUE;
    bf_str_copy(stSlot.acVendor, sizeof(stSlot.acVendor), "agy");

    memset(&stPReq, 0, sizeof(stPReq));
    stPReq.i64ConvID = stMgrW.stOut.i64DmConvID;
    stPReq.pcConvKindOpt = "dm_human";
    stPReq.i64GlobalMemUpdatedMs = 1000;
    stPReq.pcGlobalMemOpt = "  global rule v1 \n";
    stPReq.i64BotMemUpdatedMs = 1000;
    stPReq.pcBotMemOpt = "bot rule v1";

    ASSERT_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stPReq, stSlot.i64BotID, stSlot.i64ConvID,
                                               &pcOut, &uLen, &uCap),
              DM_OK);
    ASSERT_TRUE((NULL != pcOut) && (NULL != strstr(pcOut, "<botflow_global_memory>")));
    ASSERT_TRUE(NULL != strstr(pcOut, "kind=dm_human reply_mode=human_facing]"));
    dm_free_tag(pcOut);
    pcOut = NULL;
    uLen = 0u;
    uCap = 0u;

    /* 仅时间戳递增且仅首尾空白差异 -> FNV-1a 指纹一致，严格跳过 <botflow_memory_delta> */
    stPReq.i64GlobalMemUpdatedMs = 2000;
    stPReq.pcGlobalMemOpt = "global rule v1";
    stPReq.i64BotMemUpdatedMs = 2000;
    ASSERT_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stPReq, stSlot.i64BotID, stSlot.i64ConvID,
                                               &pcOut, &uLen, &uCap),
              DM_OK);
    ASSERT_TRUE((NULL != pcOut) && (NULL == strstr(pcOut, "<botflow_memory_delta>")));
    dm_free_tag(pcOut);
    pcOut = NULL;
    uLen = 0u;
    uCap = 0u;

    /* 内容真变化 -> 再次注入 <botflow_memory_delta> */
    stPReq.i64BotMemUpdatedMs = 3000;
    stPReq.pcBotMemOpt = "bot rule v2";
    ASSERT_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stPReq, stSlot.i64BotID, stSlot.i64ConvID,
                                               &pcOut, &uLen, &uCap),
              DM_OK);
    ASSERT_TRUE((NULL != pcOut) && (NULL != strstr(pcOut, "<botflow_memory_delta>")));
    dm_free_tag(pcOut);
  }

  /* 5. S-1 M3 同步终态不可回退守卫 + streaming 禁外发 */
  {
    int64 i64DoneCnt = 0;
    char acConvUid[64];
    char acDonePayload[512];
    char acStalePayload[512];
    bf__sync_entity_st *pstEnt = sync__find_entity("msg");
    ASSERT_TRUE((NULL != pstEnt) && (NULL != pstEnt->stReg.pfApply) &&
                (NULL != pstEnt->stReg.pfSerialize));

    ASSERT_EQ(run_sql_scalar("SELECT conv_uid FROM chat_conv LIMIT 1;", NULL, acConvUid,
                             sizeof(acConvUid)),
              0);
    (void)snprintf(acDonePayload, sizeof(acDonePayload),
                   "{\"msg_uid\":\"m_s1_sync_guard_uid\",\"conv_uid\":\"%s\",\"conv_seq\":99,"
                   "\"sender_type\":\"bot\",\"msg_kind\":\"text\",\"body_text\":\"FINAL_DONE\","
                   "\"status\":\"done\",\"created_ms\":1000,\"updated_ms\":2000}",
                   acConvUid);
    (void)snprintf(acStalePayload, sizeof(acStalePayload),
                   "{\"msg_uid\":\"m_s1_sync_guard_uid\",\"conv_uid\":\"%s\",\"conv_seq\":99,"
                   "\"sender_type\":\"bot\",\"msg_kind\":\"text\",\"body_text\":\"STALE_STREAM\","
                   "\"status\":\"streaming\",\"created_ms\":1000,\"updated_ms\":999999}",
                   acConvUid);
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ(pstEnt->stReg.pfApply(dm_db_init_handle(), "m_s1_sync_guard_uid", acDonePayload,
                                    pstEnt->stReg.pvCtx),
              DM_OK);
    ASSERT_EQ(pstEnt->stReg.pfApply(dm_db_init_handle(), "m_s1_sync_guard_uid", acStalePayload,
                                    pstEnt->stReg.pvCtx),
              DM_OK);
    /* 验证 conv 序列化不被误判 streaming（P1-4 回归守卫） */
    {
      bf__sync_entity_st *pstConvEnt = sync__find_entity("conv");
      char *pcConvSer = NULL;
      ASSERT_TRUE((NULL != pstConvEnt) && (NULL != pstConvEnt->stReg.pfSerialize));
      ASSERT_EQ(pstConvEnt->stReg.pfSerialize(dm_db_init_handle(), acConvUid, &pcConvSer,
                                              pstConvEnt->stReg.pvCtx),
                DM_OK);
      ASSERT_TRUE((NULL != pcConvSer) && (NULL != strstr(pcConvSer, acConvUid)));
      dm_free_tag(pcConvSer);
    }
    /* 验证 streaming 态消息绝不被 M3 序列化同步出去 */
    ASSERT_EQ(dm_db_exec(dm_db_init_handle(),
                         "INSERT INTO chat_msg(msg_uid, conv_id, conv_seq, sender_type, msg_kind, "
                         "body_text, status, created_ms, updated_ms) "
                         "VALUES('m_s1_stream_only', 1, 100, 'bot', 'text', 'partial', "
                         "'streaming', 1000, 1000);"),
              DM_OK);
    {
      char *pcSer = NULL;
      ASSERT_EQ(pstEnt->stReg.pfSerialize(dm_db_init_handle(), "m_s1_stream_only", &pcSer,
                                          pstEnt->stReg.pvCtx),
                DM_NOT_FOUND);
      ASSERT_TRUE(NULL == pcSer);
    }
    dm_set_init_phase(DM_FALSE);

    ASSERT_EQ(run_sql_scalar("SELECT COUNT(*) FROM chat_msg WHERE msg_uid='m_s1_sync_guard_uid' "
                             "AND status='done' AND body_text='FINAL_DONE';",
                             &i64DoneCnt, NULL, 0u),
              0);
    ASSERT_EQ(i64DoneCnt, 1);
  }

  bf_api_acp_fini();
  run_loop_ms(40u);
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] TC-W1-04: F-1b/F-3/F-5/F-7 & S-1 M3 sync terminal guard\n");
  return 0;
}

/* ========================================================================== */
/* TC-W1-05: 轨道1质检 P1-1 / P1-2 / P1-3 精准回归用例                         */
/* ========================================================================== */

static uint32 g_u32P1ChunkCnt = 0u;
static uint32 g_u32P1ZeroMsgCnt = 0u;
static uint32 g_u32P1BadUtf8Cnt = 0u;
static char g_acP1MergedDelta[8192];
static size_t g_uP1MergedLen = 0u;

static bool_t w1_is_valid_utf8(const char *pcStr, size_t uLen)
{
  size_t uI = 0u;
  while (uI < uLen)
  {
    uint8 uC = (uint8)pcStr[uI];
    if (uC < 0x80u)
    {
      uI += 1u;
    }
    else if ((uC & 0xE0u) == 0xC0u)
    {
      if ((uI + 1u >= uLen) || (0x80u != ((uint8)pcStr[uI + 1u] & 0xC0u)))
      {
        return DM_FALSE;
      }
      uI += 2u;
    }
    else if ((uC & 0xF0u) == 0xE0u)
    {
      if ((uI + 2u >= uLen) || (0x80u != ((uint8)pcStr[uI + 1u] & 0xC0u)) ||
          (0x80u != ((uint8)pcStr[uI + 2u] & 0xC0u)))
      {
        return DM_FALSE;
      }
      uI += 3u;
    }
    else if ((uC & 0xF8u) == 0xF0u)
    {
      if ((uI + 3u >= uLen) || (0x80u != ((uint8)pcStr[uI + 1u] & 0xC0u)) ||
          (0x80u != ((uint8)pcStr[uI + 2u] & 0xC0u)) || (0x80u != ((uint8)pcStr[uI + 3u] & 0xC0u)))
      {
        return DM_FALSE;
      }
      uI += 4u;
    }
    else
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static int on_p1_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                           dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcKind = NULL;
  const char *pcDelta = NULL;
  int64 i64MsgID = 0;

  (void)u64ConnID;
  (void)pvUser;
  if ((BF_TOPIC_TURN_STREAM != u16TopicID) || (NULL == pvJson) || (0u == u32Len))
  {
    return DM_OK;
  }
  pstDoc = dm_json_read((const char *)pvJson, (size_t)u32Len, 0u, NULL);
  if (NULL == pstDoc)
  {
    return DM_OK;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcKind = dm_json_str(pstR, "/event", "");
  if ((0 == strcmp(pcKind, "turn_delta")) &&
      (0 == strcmp(dm_json_str(pstR, "/delta_kind", ""), "text")))
  {
    i64MsgID = dm_json_int(pstR, "/msg_id", 0);
    pcDelta = dm_json_str(pstR, "/text", "");
    g_u32P1ChunkCnt++;
    if (i64MsgID <= 0)
    {
      g_u32P1ZeroMsgCnt++;
    }
    if (NULL != pcDelta)
    {
      size_t uDLen = strlen(pcDelta);
      if (DM_FALSE == w1_is_valid_utf8(pcDelta, uDLen))
      {
        g_u32P1BadUtf8Cnt++;
      }
      if ((g_uP1MergedLen + uDLen) < sizeof(g_acP1MergedDelta))
      {
        memcpy(g_acP1MergedDelta + g_uP1MergedLen, pcDelta, uDLen);
        g_uP1MergedLen += uDLen;
        g_acP1MergedDelta[g_uP1MergedLen] = '\0';
      }
    }
  }
  dm_json_doc_free(pstDoc);
  return DM_OK;
}

static int test_w1_05_p1_regressions(void)
{
  char acDir[256];
  char acDb[320];
  bf_svc_push_hooks_st stPushH;
  bf_biz_chat_hooks_st stChatH;
  bf_api_acp_hooks_st stAcpH;
  bf_chat_bot_create_in_st stBIn;
  w1_bot_wait_st stBW;
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_acp_update_ev_st stEv;
  uint64 u64Now = 0u;

  ASSERT_EQ(make_tmp_dir("p1fix", acDir, sizeof(acDir)), 0);
  (void)snprintf(acDb, sizeof(acDb), "%s/p1fix.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stPushH, 0, sizeof(stPushH));
  stPushH.pfSend = on_p1_push_send;
  ASSERT_EQ(bf_svc_push_init(&stPushH), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add_local_only(1u, 0u), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_local";
  ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);
  memset(&stAcpH, 0, sizeof(stAcpH));
  stAcpH.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ(bf_api_acp_init(&stAcpH), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 623;
  stBIn.pcName = "P1FixBot";
  stBIn.pcVendor = "agy";
  stBIn.pcExecDeviceID = "dev_local";
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, on_bot_done, &stBW), DM_OK);
  wait_zero(&stBW.iPending);
  ASSERT_EQ(stBW.iRc, DM_OK);

  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = BF_PROC_H_INVALID;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64ProjID = 623;
  pstSlot->i64BotID = stBW.stOut.i64BotID;
  pstSlot->i64ConvID = stBW.stOut.i64DmConvID;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_str_copy(pstSlot->acDeviceID, sizeof(pstSlot->acDeviceID), "dev_local");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "sess_p1_fix");

  /* 1. P1-1: 预建在途 running（含重复 running）-> 预建后 done 正常 12s 封口 + 预建后长工具 >12s
   * 不误封口 */
  bf_acp__async_on_tool_observe(pstSlot, stBW.stOut.i64DmConvID, "invoke_subagent");
  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_TOOL_CALL;
  bf_str_copy(stEv.acToolID, sizeof(stEv.acToolID), "t_pre_1");
  bf_str_copy(stEv.acToolName, sizeof(stEv.acToolName), "shell_exec");
  bf_str_copy(stEv.acToolStatus, sizeof(stEv.acToolStatus), "running");
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(pstSlot, &stEv), DM_TRUE);
  /* 预建在途重复收到同 tool 的 running 更新，绝不能导致计数永久失步 */
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(pstSlot, &stEv), DM_TRUE);
  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_TEXT_CHUNK;
  bf_str_copy(stEv.acText, sizeof(stEv.acText), "PRE_TOOL_DONE_TEXT");
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(pstSlot, &stEv), DM_TRUE);

  run_loop_ms(80u);
  pstRun = bf_acp__runner_find_by_slot(1u);
  ASSERT_TRUE((NULL != pstRun) && (DM_FALSE == pstRun->bPrecreateInFlight));
  /* t_pre_1 仍在 running -> 超过 12s 绝不封口 */
  u64Now = (uint64)bf_now_mono_ms() + BF_ACP_ASYNC_QUIET_SEAL_MS + 3000ull;
  ASSERT_EQ(bf_acp__async_tick_slot(pstSlot, u64Now), DM_FALSE);
  ASSERT_EQ(pstSlot->bAsyncStreamActive, DM_TRUE);

  /* 预建后收到 t_pre_1 done -> 12s 静默应正常封口 */
  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_TOOL_CALL;
  bf_str_copy(stEv.acToolID, sizeof(stEv.acToolID), "t_pre_1");
  bf_str_copy(stEv.acToolName, sizeof(stEv.acToolName), "shell_exec");
  bf_str_copy(stEv.acToolStatus, sizeof(stEv.acToolStatus), "done");
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(pstSlot, &stEv), DM_FALSE);
  bf_acp__dispatch_update_to_biz(pstSlot, &stEv);
  bf_acp__runner_on_tool_call(pstSlot, &stEv);

  u64Now = (uint64)bf_now_mono_ms() + BF_ACP_ASYNC_QUIET_SEAL_MS + 3000ull;
  ASSERT_EQ(bf_acp__async_tick_slot(pstSlot, u64Now), DM_TRUE);
  ASSERT_EQ(pstSlot->bAsyncStreamActive, DM_FALSE);
  run_loop_ms(80u);

  /* 预建完成后开启长工具 >12s 绝不误封口，done 后再 12s 正常封口 */
  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_TEXT_CHUNK;
  bf_str_copy(stEv.acText, sizeof(stEv.acText), "POST_LONG_TOOL_TEXT");
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(pstSlot, &stEv), DM_TRUE);
  run_loop_ms(80u);
  pstRun = bf_acp__runner_find_by_slot(1u);
  ASSERT_TRUE((NULL != pstRun) && (DM_FALSE == pstRun->bPrecreateInFlight));

  memset(&stEv, 0, sizeof(stEv));
  stEv.eKind = BF_ACP_U_TOOL_CALL;
  bf_str_copy(stEv.acToolID, sizeof(stEv.acToolID), "t_post_long");
  bf_str_copy(stEv.acToolName, sizeof(stEv.acToolName), "build_all");
  bf_str_copy(stEv.acToolStatus, sizeof(stEv.acToolStatus), "running");
  ASSERT_EQ(bf_acp__async_on_unsolicited_ev(pstSlot, &stEv), DM_FALSE);
  bf_acp__dispatch_update_to_biz(pstSlot, &stEv);
  bf_acp__runner_on_tool_call(pstSlot, &stEv);

  u64Now = (uint64)bf_now_mono_ms() + BF_ACP_ASYNC_QUIET_SEAL_MS + 8000ull;
  ASSERT_EQ(bf_acp__async_tick_slot(pstSlot, u64Now), DM_FALSE);
  ASSERT_EQ(bf_acp__stream_persist_tick_runner(pstRun, u64Now), DM_FALSE);
  ASSERT_EQ(pstSlot->bAsyncStreamActive, DM_TRUE);

  bf_str_copy(stEv.acToolStatus, sizeof(stEv.acToolStatus), "done");
  bf_acp__dispatch_update_to_biz(pstSlot, &stEv);
  bf_acp__runner_on_tool_call(pstSlot, &stEv);
  u64Now = (uint64)bf_now_mono_ms() + BF_ACP_ASYNC_QUIET_SEAL_MS + 3000ull;
  ASSERT_EQ(bf_acp__async_tick_slot(pstSlot, u64Now), DM_TRUE);
  ASSERT_EQ(pstSlot->bAsyncStreamActive, DM_FALSE);
  run_loop_ms(80u);

  /* 2. P1-3: 预建在途缓冲 >2500B UTF-8 中文文本分片补发 0 截断且单片均为合法 UTF-8 */
  bf_acp__async_reset_slot(pstSlot);
  g_u32P1ChunkCnt = 0u;
  g_u32P1ZeroMsgCnt = 0u;
  g_u32P1BadUtf8Cnt = 0u;
  g_uP1MergedLen = 0u;
  g_acP1MergedDelta[0] = '\0';
  {
    /* 前导 1 字节 'A' + 250 次 12 字节中文“中文测试” = 3001 字节，迫使 1023B 切点落在多字节汉字中间
     */
    static const char scUnit[] = "\xE4\xB8\xAD\xE6\x96\x87\xE6\xB5\x8B\xE8\xAF\x95";
    char acLongUtf8[3200];
    size_t uPos = 0u;
    uint32 u32Rep = 0u;

    acLongUtf8[uPos++] = 'A';
    for (u32Rep = 0u; u32Rep < 250u; u32Rep++)
    {
      memcpy(acLongUtf8 + uPos, scUnit, sizeof(scUnit) - 1u);
      uPos += sizeof(scUnit) - 1u;
    }
    acLongUtf8[uPos] = '\0';
    ASSERT_TRUE(uPos > 2500u);

    /* 在预建在途期间分批塞入全部 3001B 缓冲 */
    {
      size_t uOff = 0u;
      while (uOff < uPos)
      {
        size_t uPiece = (uPos - uOff > 700u) ? 700u : (uPos - uOff);
        while ((uOff + uPiece < uPos) && (0x80u == ((uint8)acLongUtf8[uOff + uPiece] & 0xC0u)))
        {
          uPiece--;
        }
        memset(&stEv, 0, sizeof(stEv));
        stEv.eKind = BF_ACP_U_TEXT_CHUNK;
        memcpy(stEv.acText, acLongUtf8 + uOff, uPiece);
        stEv.acText[uPiece] = '\0';
        ASSERT_EQ(bf_acp__async_on_unsolicited_ev(pstSlot, &stEv), DM_TRUE);
        uOff += uPiece;
      }
    }
    ASSERT_EQ(g_u32P1ChunkCnt, 0u);

    /* 泵事件循环触发 bf_acp__async_on_turn_opened -> bf_acp__async_flush_buffered_to_m2 */
    run_loop_ms(80u);
    ASSERT_TRUE(g_u32P1ChunkCnt >= 3u);
    ASSERT_EQ(g_u32P1ZeroMsgCnt, 0u);
    ASSERT_EQ(g_u32P1BadUtf8Cnt, 0u);
    ASSERT_EQ(g_uP1MergedLen, uPos);
    ASSERT_EQ(memcmp(g_acP1MergedDelta, acLongUtf8, uPos), 0);

    bf_acp__async_seal_active(pstSlot, DM_TRUE, "p1_3_done");
    run_loop_ms(60u);
  }

  bf_api_acp_fini();
  run_loop_ms(40u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] TC-W1-05: P1-1 tool SSOT seal, P1-3 >2500B UTF-8 flush\n");
  return 0;
}

int main(void)
{
  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  printf("[test_wave1_bf622_623_anom15] starting Wave 1 Slice A suite...\n");
  if (0 != test_w1_01_migration_v9_lossless_merge())
  {
    return 1;
  }
  if (0 != test_w1_02_03_preempt_and_anom15())
  {
    return 1;
  }
  if (0 != test_w1_04_features_f1b_f2_f3_f5_f7_s1())
  {
    return 1;
  }
  if (0 != test_w1_05_p1_regressions())
  {
    return 1;
  }
  run_loop_ms(60u);
  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("[test_wave1_bf622_623_anom15] ALL PASSED (leaked_bytes=0).\n");
  return 0;
}
