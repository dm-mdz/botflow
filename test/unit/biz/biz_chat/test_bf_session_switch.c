/**
 ******************************************************************************
 * @file    test_bf_session_switch.c
 * @brief   Slice 1b 专项单测：全 Bot 双模式手动换 Session（mode=handoff / mode=clean）、
 *          ACP 手动静默摘要（绕过水位与 QA cold_blind + 超时/冷槽降级 kernel_fallback）、
 *          干净创建 0 红线/0 前导/0 历史回流、/clear 与 5919 收敛、
 *          跨会话按 bot_id 延迟换班 + 忙态 force_cancel、远端 exec_device_id 离线拦截与
 *          DM_ROLE_PEER UID 映射。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "svc/proc/bf_svc_proc.h"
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

#define ASSERT_EQ_STR(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__, _sa ? _sa : "(null)",    \
              _sb ? _sb : "(null)");                                                               \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

/* ========================================================================== */
/* 工具与回调等待辅助                                                          */
/* ========================================================================== */

static void wait_until_zero(dm_in const int *piPending)
{
  uint32 u32Guard = 0u;
  while ((*piPending > 0) && (u32Guard < 4096u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    u32Guard++;
  }
  ASSERT_EQ_INT(*piPending, 0);
}

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
  for (uint32 u32I = 0u; u32I < 16u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void make_temp_dir(dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8Rand, 0, sizeof(au8Rand));
  ASSERT_EQ_INT(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf_sess_sw_%u_%02x%02x%02x%02x", acTmp, (unsigned)dm_os_getpid(),
                 (unsigned)au8Rand[0], (unsigned)au8Rand[1], (unsigned)au8Rand[2],
                 (unsigned)au8Rand[3]);
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

typedef struct rc_wait
{
  int iPending;
  int iRc;
} rc_wait_st;

static void on_rc_cb(dm_in int iRc, dm_io void *pvUser)
{
  rc_wait_st *pstW = (rc_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

typedef struct id_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
} id_wait_st;

static void on_id_cb(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvUser)
{
  id_wait_st *pstW = (id_wait_st *)pvUser;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending = 0;
}

typedef struct bot_create_wait
{
  int iPending;
  int iRc;
  bf_chat_bot_create_out_st stOut;
} bot_create_wait_st;

static void on_bot_create_cb(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                             dm_io void *pvUser)
{
  bot_create_wait_st *pstW = (bot_create_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

typedef struct send_wait
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} send_wait_st;

static void on_send_cb(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                       dm_io void *pvUser)
{
  send_wait_st *pstW = (send_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

typedef struct redline_wait
{
  int iPending;
  int iRc;
  bf_chat_redline_state_st stState;
} redline_wait_st;

static void on_redline_cb(dm_in int iRc, dm_in const bf_chat_redline_state_st *pstState,
                          dm_io void *pvUser)
{
  redline_wait_st *pstW = (redline_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstState)
    pstW->stState = *pstState;
  pstW->iPending = 0;
}

typedef struct peek_wait
{
  int iPending;
  int iRc;
  bool_t bPending;
  char acBuf[BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u];
  size_t uLen;
} peek_wait_st;

static void on_peek_cb(dm_in int iRc, dm_in bool_t bPending, dm_in const char *pcPre,
                       dm_in size_t uLen, dm_io void *pvUser)
{
  peek_wait_st *pstW = (peek_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->bPending = bPending;
  pstW->uLen = uLen;
  if ((NULL != pcPre) && (uLen > 0u))
  {
    size_t uCp = (uLen < sizeof(pstW->acBuf) - 1u) ? uLen : (sizeof(pstW->acBuf) - 1u);
    memcpy(pstW->acBuf, pcPre, uCp);
    pstW->acBuf[uCp] = '\0';
  }
  pstW->iPending = 0;
}

typedef struct rec_wait
{
  int iPending;
  int iRc;
  size_t uLen;
  char acBuf[4096];
} rec_wait_st;

static void on_rec_cb(dm_in int iRc, dm_in const char *pcCtx, dm_in size_t uLen, dm_io void *pvUser)
{
  rec_wait_st *pstW = (rec_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->uLen = uLen;
  if ((NULL != pcCtx) && (uLen > 0u))
  {
    size_t uCp = (uLen < sizeof(pstW->acBuf) - 1u) ? uLen : (sizeof(pstW->acBuf) - 1u);
    memcpy(pstW->acBuf, pcCtx, uCp);
    pstW->acBuf[uCp] = '\0';
  }
  pstW->iPending = 0;
}

typedef struct trig_wait
{
  int iPending;
  int iRc;
  bf_chat_handoff_trigger_out_st stOut;
} trig_wait_st;

static void on_trig_cb(dm_in int iRc, dm_in const bf_chat_handoff_trigger_out_st *pstOut,
                       dm_io void *pvUser)
{
  trig_wait_st *pstW = (trig_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

typedef struct rpc_async_wait
{
  int iPending;
  int iRc;
  char acJson[4096];
} rpc_async_wait_st;

static void on_rpc_async_cb(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                            dm_io void *pvUser)
{
  rpc_async_wait_st *pstW = (rpc_async_wait_st *)pvUser;
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uLen > 0u))
  {
    size_t uCp = (uLen < sizeof(pstW->acJson) - 1u) ? uLen : (sizeof(pstW->acJson) - 1u);
    memcpy(pstW->acJson, pcJson, uCp);
    pstW->acJson[uCp] = '\0';
  }
  pstW->iPending = 0;
}

typedef struct slash_wait
{
  int iPending;
  int iRc;
  bf_chat_slash_exec_out_st stOut;
} slash_wait_st;

static void on_slash_cb(dm_in int iRc, dm_in const bf_chat_slash_exec_out_st *pstOut,
                        dm_io void *pvUser)
{
  slash_wait_st *pstW = (slash_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

typedef struct hist_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  char aacKind[32][32];
  char aacBody[32][256];
  char aacCard[32][512];
} hist_wait_st;

static void on_hist_cb(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs, dm_in uint32 u32Count,
                       dm_in bool_t bHasMore, dm_in const bf_chat_conv_telemetry_st *pstTel,
                       dm_io void *pvUser)
{
  hist_wait_st *pstW = (hist_wait_st *)pvUser;
  uint32 u32I = 0u;
  (void)bHasMore;
  (void)pstTel;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  for (u32I = 0u; (u32I < u32Count) && (u32I < 32u); u32I++)
  {
    (void)snprintf(pstW->aacKind[u32I], sizeof(pstW->aacKind[0]), "%s", pastMsgs[u32I].acMsgKind);
    (void)snprintf(pstW->aacBody[u32I], sizeof(pstW->aacBody[0]), "%s",
                   (NULL != pastMsgs[u32I].pcBodyText) ? pastMsgs[u32I].pcBodyText : "");
    (void)snprintf(pstW->aacCard[u32I], sizeof(pstW->aacCard[0]), "%s",
                   (NULL != pastMsgs[u32I].pcCardJson) ? pastMsgs[u32I].pcCardJson : "");
  }
  pstW->iPending = 0;
}

typedef struct db_sess_chk
{
  int iPending;
  int iRc;
  int64 i64BotID;
  char acNativeSess[128];
  int iCompactCount;
  int iPendingInject;
  char acSummary[512];
  char acMetaJson[1024];
  char acBotSummary[512];
  int iActiveTurns;
} db_sess_chk_st;

static int chk_sess_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  db_sess_chk_st *pstC = (db_sess_chk_st *)pvUser;
  dm_stmt_st *pstS = NULL;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT native_sess_id, compact_count, handoff_pending_inject, "
                          "handoff_summary_text, handoff_meta_json "
                          "FROM chat_session_ref WHERE bot_id=?1 ORDER BY updated_ms DESC LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      (void)snprintf(pstC->acNativeSess, sizeof(pstC->acNativeSess), "%s",
                     dm_db_col_text(pstS, 0) ? dm_db_col_text(pstS, 0) : "");
      pstC->iCompactCount = dm_db_col_int(pstS, 1);
      pstC->iPendingInject = dm_db_col_int(pstS, 2);
      (void)snprintf(pstC->acSummary, sizeof(pstC->acSummary), "%s",
                     dm_db_col_text(pstS, 3) ? dm_db_col_text(pstS, 3) : "");
      (void)snprintf(pstC->acMetaJson, sizeof(pstC->acMetaJson), "%s",
                     dm_db_col_text(pstS, 4) ? dm_db_col_text(pstS, 4) : "");
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT handoff_summary_text FROM chat_bot WHERE id=?1;", &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      (void)snprintf(pstC->acBotSummary, sizeof(pstC->acBotSummary), "%s",
                     dm_db_col_text(pstS, 0) ? dm_db_col_text(pstS, 0) : "");
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COUNT(*) FROM chat_turn WHERE bot_id=?1 AND "
                          "status IN ('queued','starting','streaming','cancelling');",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      pstC->iActiveTurns = dm_db_col_int(pstS, 0);
    }
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static void chk_sess_db_done(dm_in int iRc, dm_io void *pvUser)
{
  db_sess_chk_st *pstC = (db_sess_chk_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static void query_sess_db(dm_in int64 i64BotID, dm_out db_sess_chk_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->iPending = 1;
  pstOut->i64BotID = i64BotID;
  ASSERT_EQ_INT(dm_db_submit(chk_sess_db_job, chk_sess_db_done, pstOut), DM_OK);
  wait_until_zero(&pstOut->iPending);
  ASSERT_EQ_INT(pstOut->iRc, DM_OK);
}

/* ========================================================================== */
/* Hooks Spy                                                                  */
/* ========================================================================== */

typedef struct switch_spy
{
  uint32 u32HandoffResetCnt;
  uint32 u32SessResetCnt;
  uint32 u32ForceCancelCnt;
  int64 i64LastCancelBot;
} switch_spy_st;

static switch_spy_st g_stSpy;

static bool_t spy_dev_online(dm_in const char *pcDev, dm_io void *pvUser)
{
  (void)pvUser;
  return ((NULL != pcDev) && (0 == strcmp(pcDev, "dev-primary"))) ? DM_TRUE : DM_FALSE;
}

static void spy_on_sess_reset(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in uint64 u64After,
                              dm_io void *pvUser)
{
  g_stSpy.u32SessResetCnt++;
  bf_acp_reset_conv_context(i64BotID, i64ConvID, u64After, pvUser);
}

static void spy_on_handoff_reset(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_io void *pvUser)
{
  g_stSpy.u32HandoffResetCnt++;
  bf_acp_drain_conv_for_handoff(i64BotID, i64ConvID, pvUser);
}

static int64 spy_on_force_cancel(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  g_stSpy.u32ForceCancelCnt++;
  g_stSpy.i64LastCancelBot = i64BotID;
  (void)bf_acp_cancel_turn_by_id(0, i64BotID);
  return i64BotID;
}

static void dispatch_rpc_sync(dm_in uint32 u32Role, dm_in uint32 u32LinkID, dm_in const char *pcReq,
                              dm_out rpc_async_wait_st *pstW)
{
  int iRc = DM_OK;
  memset(pstW, 0, sizeof(*pstW));
  pstW->iPending = 1;
  iRc = bf_api_local_rpc_dispatch_async(u32Role, 0u, u32LinkID, pcReq, strlen(pcReq),
                                        on_rpc_async_cb, pstW);
  if ((DM_OK == iRc) && (pstW->iPending > 0))
  {
    wait_until_zero(&pstW->iPending);
  }
}

static int64 create_test_bot(dm_in const char *pcName, dm_in const char *pcExecDev,
                             dm_in bool_t bHandoffSummary, dm_out int64 *pi64ConvOut,
                             dm_out char *pcBotUidOut, dm_in size_t uUidCap)
{
  bf_chat_bot_create_in_st stIn;
  bot_create_wait_st stW;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ProjID = 1;
  stIn.pcName = pcName;
  stIn.pcVendor = "agy";
  stIn.pcModel = "default";
  stIn.pcExecDeviceID = pcExecDev;
  stIn.bHandoffSummary = bHandoffSummary;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stIn, on_bot_create_cb, &stW), DM_OK);
  wait_until_zero(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);
  if (NULL != pi64ConvOut)
    *pi64ConvOut = stW.stOut.i64DmConvID;
  if ((NULL != pcBotUidOut) && (uUidCap > 0u))
    (void)snprintf(pcBotUidOut, uUidCap, "%s", stW.stOut.acBotUID);
  return stW.stOut.i64BotID;
}

static void seed_redline_and_session(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                     dm_in const char *pcOldSess, dm_in const char *pcRedline,
                                     dm_in const char *pcSummary)
{
  bf_chat_session_ref_st stRef;
  bf_chat_redline_set_in_st stRl;
  const char *apcItems[1];
  rc_wait_st stRcW;
  redline_wait_st stRlW;
  trig_wait_st stTrW;
  bf_chat_handoff_trigger_in_st stTr;

  memset(&stRef, 0, sizeof(stRef));
  stRef.i64BotID = i64BotID;
  stRef.i64ConvID = i64ConvID;
  (void)snprintf(stRef.acDeviceID, sizeof(stRef.acDeviceID), "dev-primary");
  (void)snprintf(stRef.acVendor, sizeof(stRef.acVendor), "agy");
  (void)snprintf(stRef.acNativeSessID, sizeof(stRef.acNativeSessID), "%s", pcOldSess);
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_session_upsert(&stRef, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  apcItems[0] = pcRedline;
  memset(&stRl, 0, sizeof(stRl));
  stRl.i64BotID = i64BotID;
  stRl.i64ConvID = i64ConvID;
  stRl.bForceReplace = DM_TRUE;
  stRl.pcSourceOpt = "test_seed";
  stRl.ppcItems = apcItems;
  stRl.u32ItemCount = 1u;
  memset(&stRlW, 0, sizeof(stRlW));
  stRlW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_redline_set(&stRl, on_redline_cb, &stRlW), DM_OK);
  wait_until_zero(&stRlW.iPending);
  ASSERT_EQ_INT(stRlW.iRc, DM_OK);

  /* 先做一次普通交接让 handoff_pending_inject=1 + summary + native_sess_id 全部就位 */
  memset(&stTr, 0, sizeof(stTr));
  stTr.i64BotID = i64BotID;
  stTr.i64ConvID = i64ConvID;
  stTr.bManual = DM_TRUE;
  stTr.pcSelfSummaryOpt = pcSummary;
  stTr.pcNewSessOpt = pcOldSess;
  memset(&stTrW, 0, sizeof(stTrW));
  stTrW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_trigger(&stTr, on_trig_cb, &stTrW), DM_OK);
  wait_until_zero(&stTrW.iPending);
  ASSERT_EQ_INT(stTrW.iRc, DM_OK);

  /* 模拟 ACP prefetch 把旧持久化前导加载进 g_astAcpPersistedPre */
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_acp_handoff_prefetch_for_runner(i64BotID, i64ConvID, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);
}

static bf_proc_h spawn_dummy_acp_child(void)
{
  const char *apcArgs3[] = {"python3", "-c", "import sys; sys.stdin.read()", NULL};
  const char *apcArgs[] = {"python", "-c", "import sys; sys.stdin.read()", NULL};
  bf_proc_spawn_opt_st stOpt;
  bf_proc_h hProc = BF_PROC_H_INVALID;
  int iRc = DM_FAILD;

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLabel = "test_dummy_acp";
  stOpt.pcProgram = "python3";
  stOpt.ppcArgs = apcArgs3;
  stOpt.u8Kind = BF_PROC_OWNED;
  iRc = proc_spawn_managed(&stOpt, &hProc);
  if (DM_OK != iRc)
  {
    stOpt.pcProgram = "python";
    stOpt.ppcArgs = apcArgs;
    iRc = proc_spawn_managed(&stOpt, &hProc);
  }
  ASSERT_EQ_INT(iRc, DM_OK);
  ASSERT_TRUE(BF_PROC_H_INVALID != hProc);
  return hProc;
}

static void attach_hot_slot(dm_in uint32 u32Idx, dm_in bf_proc_h hProc, dm_in int64 i64BotID,
                            dm_in int64 i64ConvID, dm_in const char *pcRoleName,
                            dm_in const char *pcSessID)
{
  bf_acp_proc_st *pstProc = &g_stAcpMgr.astProcs[u32Idx];
  bf_acp_slot_st *pstSlot = &g_stAcpMgr.astSlots[u32Idx];

  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = u32Idx + 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = hProc;
  pstProc->bRealProc = DM_TRUE;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");

  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = u32Idx + 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = u32Idx + 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->hProc = hProc;
  pstSlot->i64ProjID = 1;
  pstSlot->i64BotID = i64BotID;
  pstSlot->i64ConvID = i64ConvID;
  pstSlot->u32CompactCount = 0u;
  pstSlot->u8WatermarkZone = 0u; /* GREEN 水位，专门验证手动模式绕过自动阈值 */
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_str_copy(pstSlot->acRoleName, sizeof(pstSlot->acRoleName), pcRoleName);
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), pcSessID);
}

static void detach_hot_slot(dm_in uint32 u32Idx, dm_in bf_proc_h hProc)
{
  bf_acp_handoff_slot_cleanup(&g_stAcpMgr.astSlots[u32Idx]);
  g_stAcpMgr.astSlots[u32Idx].bUsed = DM_FALSE;
  g_stAcpMgr.astSlots[u32Idx].hProc = BF_PROC_H_INVALID;
  g_stAcpMgr.astProcs[u32Idx].bUsed = DM_FALSE;
  g_stAcpMgr.astProcs[u32Idx].hProc = BF_PROC_H_INVALID;
  if (BF_PROC_H_INVALID != hProc)
  {
    (void)proc_stop(hProc);
    pump_ms(50u);
  }
}

/* ========================================================================== */
/* TC-1: Mode A (handoff) 手动静默摘要（绕过水位与 QA cold_blind）+ 兜底        */
/* ========================================================================== */

static void test_tc1_mode_a_manual_retire_and_fallbacks(void)
{
  int64 i64Conv = 0;
  int64 i64Bot = create_test_bot("QA_Audit_Bot", "dev-primary", DM_TRUE, &i64Conv, NULL, 0u);
  bf_proc_h hProc = spawn_dummy_acp_child();
  rpc_async_wait_st stRpcW;
  char acReq[256];
  db_sess_chk_st stChk;
  trig_wait_st stTmoW;
  bf_chat_handoff_trigger_in_st stTmoIn;

  /* 1a. GREEN 水位 + QA 岗位：5931 mode="handoff" 必触发热槽静默总结而非 cold_blind */
  attach_hot_slot(0u, hProc, i64Bot, i64Conv, "质检", "sess_qa_hot_1");
  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"bot_id\":%lld,\"conv_id\":%lld,\"mode\":\"handoff\",\"reason\":\"user_switch\"}",
      (long long)i64Bot, (long long)i64Conv);
  memset(&stRpcW, 0, sizeof(stRpcW));
  stRpcW.iPending = 1;
  ASSERT_EQ_INT(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_HANDOFF_TRIGGER, acReq,
                                                strlen(acReq), on_rpc_async_cb, &stRpcW),
                DM_OK);
  /* 此时 ACP 槽应已进入静默退场轮，而非同步返回 cold_blind */
  ASSERT_EQ_INT(g_stAcpMgr.astSlots[0].bSilentRetireTurn, DM_TRUE);
  ASSERT_EQ_INT(g_stAcpMgr.astSlots[0].bManualRetire, DM_TRUE);
  ASSERT_EQ_INT(stRpcW.iPending, 1);

  /* 回灌静默摘要分片并结束轮次 -> 5931 RPC 回调拿到 mode="handoff" 与摘要 */
  bf_acp_handoff_on_retire_chunk(&g_stAcpMgr.astSlots[0], "MANUAL_SILENT_SUMMARY_QA_BYPASS_OK");
  bf_acp_handoff_on_retire_done(&g_stAcpMgr.astSlots[0], DM_FALSE);
  wait_until_zero(&stRpcW.iPending);
  ASSERT_EQ_INT(stRpcW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"ok\":true"));
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"mode\":\"handoff\""));
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "MANUAL_SILENT_SUMMARY_QA_BYPASS_OK"));
  query_sess_db(i64Bot, &stChk);
  ASSERT_EQ_INT(stChk.iPendingInject, 1);
  ASSERT_TRUE(NULL != strstr(stChk.acSummary, "MANUAL_SILENT_SUMMARY_QA_BYPASS_OK"));
  detach_hot_slot(0u, hProc);

  /* 1b. 冷槽（无热 ACP 槽）：5931 mode="handoff" 平滑降级 kernel_fallback */
  dispatch_rpc_sync(DM_ROLE_UI, BF_RPC_CHAT_HANDOFF_TRIGGER, acReq, &stRpcW);
  ASSERT_EQ_INT(stRpcW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"mode\":\"kernel_fallback\""));
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "## Session Handoff"));

  /* 1c. 热槽静默摘要超时 -> 自动降级 kernel_fallback 且回执原回调不挂死 */
  hProc = spawn_dummy_acp_child();
  attach_hot_slot(0u, hProc, i64Bot, i64Conv, "研发", "sess_tmo_hot");
  memset(&stTmoIn, 0, sizeof(stTmoIn));
  stTmoIn.i64BotID = i64Bot;
  stTmoIn.i64ConvID = i64Conv;
  stTmoIn.bManual = DM_TRUE;
  stTmoIn.pcReasonOpt = "manual_timeout_test";
  memset(&stTmoW, 0, sizeof(stTmoW));
  stTmoW.iPending = 1;
  ASSERT_EQ_INT(bf_acp_handoff_try_manual_retire_slot(&g_stAcpMgr.astSlots[0], &stTmoIn, 60u,
                                                      on_trig_cb, &stTmoW),
                DM_OK);
  pump_ms(140u);
  wait_until_zero(&stTmoW.iPending);
  ASSERT_EQ_INT(stTmoW.iRc, DM_OK);
  ASSERT_EQ_STR(stTmoW.stOut.acMode, "kernel_fallback");
  detach_hot_slot(0u, hProc);

  printf("  [PASS] TC-1: Mode A manual ACP silent retire (bypass watermark & QA) + fallbacks\n");
}

/* ========================================================================== */
/* TC-2: Mode B (clean) 彻底清空红线/摘要/内存前导/持久化前导，100% 保留 chat_msg */
/* ========================================================================== */

static void test_tc2_mode_b_clean_zero_leak_reset(void)
{
  int64 i64Conv = 0;
  int64 i64Bot = create_test_bot("CleanBot", "dev-primary", DM_FALSE, &i64Conv, NULL, 0u);
  bf_chat_msg_send_in_st stSend;
  send_wait_st stSW;
  id_wait_st stIdW;
  rpc_async_wait_st stRpcW;
  db_sess_chk_st stChk;
  peek_wait_st stPeekW;
  rec_wait_st stRecW;
  hist_wait_st stHistW;
  char acReq[256];
  char acPre[BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u];
  size_t uPreLen = 0u;

  /* 写入 1 轮真实聊天历史（human + bot），验证 clean 后 chat_msg 100% 保留 */
  memset(&stSend, 0, sizeof(stSend));
  stSend.i64ConvID = i64Conv;
  stSend.i64TargetBotID = i64Bot;
  stSend.pcSenderType = "human";
  stSend.pcBodyText = "OLD_HISTORY_USER_MSG_KEEP_IN_UI";
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stSend, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_EQ_INT(stSW.iRc, DM_OK);
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSW.stOut.i64TurnID, i64Conv, i64Bot,
                                    "OLD_HISTORY_BOT_REPLY_KEEP_IN_UI", "{}", "done", on_id_cb,
                                    &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);

  /* 种下旧会话、置顶红线、旧摘要、以及 ACP 内存缓存 g_astAcpPersistedPre */
  seed_redline_and_session(i64Bot, i64Conv, "sess_old_clean_1", "NEVER_LEAK_REDLINE_9527",
                           "OLD_SECRET_SUMMARY_9527");

  /* 调用 RPC 5931 mode="clean"（默认 clear_redlines=true, skip_summary=true） */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"bot_id\":%lld,\"conv_id\":%lld,\"mode\":\"clean\",\"reason\":\"user_clean\"}",
                 (long long)i64Bot, (long long)i64Conv);
  dispatch_rpc_sync(DM_ROLE_UI, BF_RPC_CHAT_HANDOFF_TRIGGER, acReq, &stRpcW);
  ASSERT_EQ_INT(stRpcW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"ok\":true"));
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"mode\":\"clean\""));
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"deferred\":false"));
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"old_sess\":\"sess_old_clean_1\""));
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"new_sess\":\"\""));

  /* 核验 DB chat_session_ref & chat_bot 彻底清零 */
  query_sess_db(i64Bot, &stChk);
  ASSERT_EQ_STR(stChk.acNativeSess, "");
  ASSERT_EQ_INT(stChk.iCompactCount, 0);
  ASSERT_EQ_INT(stChk.iPendingInject, 0);
  ASSERT_EQ_STR(stChk.acSummary, "");
  ASSERT_EQ_STR(stChk.acMetaJson, "{}");
  ASSERT_EQ_STR(stChk.acBotSummary, "");

  /* 核验 5930 status 无残余红线与摘要 */
  (void)snprintf(acReq, sizeof(acReq), "{\"bot_id\":%lld,\"conv_id\":%lld}", (long long)i64Bot,
                 (long long)i64Conv);
  dispatch_rpc_sync(DM_ROLE_UI, BF_RPC_CHAT_HANDOFF_STATUS, acReq, &stRpcW);
  ASSERT_EQ_INT(stRpcW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"redline_rev\":0"));
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"redlines\":[]"));
  ASSERT_TRUE(NULL == strstr(stRpcW.acJson, "NEVER_LEAK_REDLINE_9527"));

  /* 核验 B2 内存前导 + ACP g_astAcpPersistedPre 全部驱逐（0 泄露） */
  ASSERT_EQ_INT(bf_chat_take_postcompact_preamble(i64Bot, i64Conv, acPre, sizeof(acPre), &uPreLen),
                DM_OK);
  ASSERT_EQ_INT(uPreLen, 0);
  ASSERT_EQ_INT(bf_acp_handoff_take_preamble(i64Bot, i64Conv, acPre, sizeof(acPre), &uPreLen),
                DM_OK);
  ASSERT_EQ_INT(uPreLen, 0);

  /* 核验持久化前导 peek=false 且历史恢复摘要被 clean 锚点截断为 0 字节 */
  memset(&stPeekW, 0, sizeof(stPeekW));
  stPeekW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_peek_persisted(i64Bot, i64Conv, on_peek_cb, &stPeekW), DM_OK);
  wait_until_zero(&stPeekW.iPending);
  ASSERT_EQ_INT(stPeekW.bPending, DM_FALSE);

  memset(&stRecW, 0, sizeof(stRecW));
  stRecW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_build_recovery_context(i64Conv, i64Bot, 12u, 2048u, on_rec_cb, &stRecW),
                DM_OK);
  wait_until_zero(&stRecW.iPending);
  ASSERT_EQ_INT(stRecW.uLen, 0);

  /* 核验 UI 聊天记录 100% 保留 + 含 mode=clean 的 session_handoff 分割锚点 */
  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history_ex(i64Conv, 0, 20, on_hist_cb, &stHistW), DM_OK);
  wait_until_zero(&stHistW.iPending);
  ASSERT_TRUE(stHistW.u32Count >= 3u);
  ASSERT_EQ_STR(stHistW.aacBody[0], "OLD_HISTORY_USER_MSG_KEEP_IN_UI");
  ASSERT_EQ_STR(stHistW.aacBody[1], "OLD_HISTORY_BOT_REPLY_KEEP_IN_UI");
  ASSERT_EQ_STR(stHistW.aacKind[stHistW.u32Count - 1u], "session_handoff");
  ASSERT_TRUE(NULL != strstr(stHistW.aacCard[stHistW.u32Count - 1u], "\"mode\":\"clean\""));

  printf(
      "  [PASS] TC-2: Mode B clean 0-redline / 0-preamble / 0-history leak & 100%% UI history\n");
}

/* ========================================================================== */
/* TC-3: /clear 与 5919 chat.session.new 收敛到同一干净重置原语                 */
/* ========================================================================== */

static void test_tc3_slash_clear_and_5919_convergence(void)
{
  int64 i64Conv = 0;
  int64 i64Bot = create_test_bot("SlashConvBot", "dev-primary", DM_FALSE, &i64Conv, NULL, 0u);
  slash_wait_st stSlW;
  rpc_async_wait_st stRpcW;
  db_sess_chk_st stChk;
  char acReq[160];
  char acPre[BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u];
  size_t uPreLen = 0u;

  /* 3a. /clear（bHandoffSummary=false）清空红线 + 摘要 + g_astAcpPersistedPre */
  seed_redline_and_session(i64Bot, i64Conv, "sess_clear_1", "CLEAR_REDLINE_MUST_DIE",
                           "CLEAR_SUM_MUST_DIE");
  memset(&stSlW, 0, sizeof(stSlW));
  stSlW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_slash_exec(1, i64Conv, i64Bot, "/clear", "", on_slash_cb, &stSlW), DM_OK);
  wait_until_zero(&stSlW.iPending);
  ASSERT_EQ_INT(stSlW.iRc, DM_OK);
  ASSERT_EQ_INT(stSlW.stOut.bSessionReset, DM_TRUE);
  query_sess_db(i64Bot, &stChk);
  ASSERT_EQ_STR(stChk.acNativeSess, "");
  ASSERT_EQ_INT(stChk.iPendingInject, 0);
  ASSERT_EQ_STR(stChk.acMetaJson, "{}");
  ASSERT_EQ_STR(stChk.acBotSummary, "");
  ASSERT_EQ_INT(bf_acp_handoff_take_preamble(i64Bot, i64Conv, acPre, sizeof(acPre), &uPreLen),
                DM_OK);
  ASSERT_EQ_INT(uPreLen, 0);

  /* 3b. 5919 chat.session.new(write_handoff=false) 收敛到同一干净重置原语 */
  seed_redline_and_session(i64Bot, i64Conv, "sess_5919_1", "S5919_REDLINE_MUST_DIE",
                           "S5919_SUM_MUST_DIE");
  (void)snprintf(acReq, sizeof(acReq), "{\"bot_id\":%lld,\"conv_id\":%lld,\"write_handoff\":false}",
                 (long long)i64Bot, (long long)i64Conv);
  dispatch_rpc_sync(DM_ROLE_UI, BF_RPC_CHAT_SESSION_NEW, acReq, &stRpcW);
  ASSERT_EQ_INT(stRpcW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"ok\":true"));
  query_sess_db(i64Bot, &stChk);
  ASSERT_EQ_STR(stChk.acNativeSess, "");
  ASSERT_EQ_INT(stChk.iPendingInject, 0);
  ASSERT_EQ_STR(stChk.acMetaJson, "{}");
  ASSERT_EQ_INT(bf_acp_handoff_take_preamble(i64Bot, i64Conv, acPre, sizeof(acPre), &uPreLen),
                DM_OK);
  ASSERT_EQ_INT(uPreLen, 0);

  printf("  [PASS] TC-3: /clear and 5919 chat.session.new converged onto clean zero-leak reset\n");
}

/* ========================================================================== */
/* TC-4: 跨会话按 bot_id 延迟换班 + 忙态 force_cancel 立即取消重置              */
/* ========================================================================== */

static void test_tc4_cross_conv_deferred_and_force_cancel(void)
{
  int64 i64ConvDm = 0;
  int64 i64Bot = create_test_bot("CrossConvBot", "dev-primary", DM_FALSE, &i64ConvDm, NULL, 0u);
  int64 i64ConvGrp = 0;
  bf_chat_conv_create_in_st stCIn;
  id_wait_st stIdW;
  bf_chat_msg_send_in_st stSend;
  send_wait_st stSW;
  rpc_async_wait_st stRpcW;
  db_sess_chk_st stChk;
  hist_wait_st stHistW;
  char acReq[256];

  /* 创建同 Bot 的 named_group 会话 */
  memset(&stCIn, 0, sizeof(stCIn));
  stCIn.i64ProjID = 1;
  stCIn.pcKind = "named_group";
  stCIn.pcTitle = "TeamGroup";
  stCIn.pi64MemberBotIDs = &i64Bot;
  stCIn.u32MemberCount = 1u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64ConvGrp = stIdW.i64ID;
  ASSERT_TRUE((i64ConvGrp > 0) && (i64ConvGrp != i64ConvDm));

  seed_redline_and_session(i64Bot, i64ConvDm, "sess_cross_old", "CROSS_CONV_RL", "CROSS_CONV_SUM");

  /* 4a. 在 named_group 发起活跃轮，使 Bot 忙态 */
  memset(&stSend, 0, sizeof(stSend));
  stSend.i64ConvID = i64ConvGrp;
  stSend.i64TargetBotID = i64Bot;
  stSend.pcSenderType = "human";
  stSend.pcBodyText = "@CrossConvBot busy in group";
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stSend, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_EQ_INT(stSW.iRc, DM_OK);
  ASSERT_TRUE(stSW.stOut.i64TurnID > 0);
  ASSERT_EQ_INT(bf_chat__cache_bot_has_active_turn(i64Bot, NULL), DM_TRUE);

  /* 从 dm_human 触发 mode="clean", force_cancel=false -> 应返回 deferred=true */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"bot_id\":%lld,\"conv_id\":%lld,\"mode\":\"clean\",\"force_cancel\":false}",
                 (long long)i64Bot, (long long)i64ConvDm);
  dispatch_rpc_sync(DM_ROLE_UI, BF_RPC_CHAT_HANDOFF_TRIGGER, acReq, &stRpcW);
  ASSERT_EQ_INT(stRpcW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"deferred\":true"));
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"mode\":\"deferred\""));

  /* 结束 named_group 活跃轮 -> 按 bot_id 严格匹配，立即执行从 dm_human 挂起的 clean 切换 */
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSW.stOut.i64TurnID, i64ConvGrp, i64Bot, "group turn done",
                                    "{}", "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  pump_ms(80u);

  query_sess_db(i64Bot, &stChk);
  ASSERT_EQ_STR(stChk.acNativeSess, "");
  ASSERT_EQ_INT(stChk.iPendingInject, 0);
  ASSERT_EQ_STR(stChk.acMetaJson, "{}");
  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history_ex(i64ConvDm, 0, 20, on_hist_cb, &stHistW), DM_OK);
  wait_until_zero(&stHistW.iPending);
  ASSERT_TRUE(stHistW.u32Count >= 1u);
  ASSERT_EQ_STR(stHistW.aacKind[stHistW.u32Count - 1u], "session_handoff");
  ASSERT_TRUE(NULL != strstr(stHistW.aacCard[stHistW.u32Count - 1u], "\"mode\":\"clean\""));

  /* 4b. 再次在 named_group 发起活跃轮，从 dm_human 触发 force_cancel=true -> 立即取消并重置 */
  seed_redline_and_session(i64Bot, i64ConvDm, "sess_fc_old", "FC_REDLINE", "FC_SUM");
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stSend, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_TRUE(stSW.stOut.i64TurnID > 0);
  ASSERT_EQ_INT(bf_chat__cache_bot_has_active_turn(i64Bot, NULL), DM_TRUE);

  g_stSpy.u32ForceCancelCnt = 0u;
  g_stSpy.u32SessResetCnt = 0u;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"bot_id\":%lld,\"conv_id\":%lld,\"mode\":\"clean\",\"force_cancel\":true}",
                 (long long)i64Bot, (long long)i64ConvDm);
  dispatch_rpc_sync(DM_ROLE_UI, BF_RPC_CHAT_HANDOFF_TRIGGER, acReq, &stRpcW);
  ASSERT_EQ_INT(stRpcW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"deferred\":false"));
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"mode\":\"clean\""));
  ASSERT_EQ_INT(g_stSpy.u32ForceCancelCnt, 1);
  ASSERT_EQ_INT(g_stSpy.i64LastCancelBot, i64Bot);
  ASSERT_EQ_INT(g_stSpy.u32SessResetCnt, 1);
  ASSERT_EQ_INT(bf_chat__cache_bot_has_active_turn(i64Bot, NULL), DM_FALSE);

  pump_ms(40u);
  query_sess_db(i64Bot, &stChk);
  ASSERT_EQ_INT(stChk.iActiveTurns, 0);
  ASSERT_EQ_STR(stChk.acNativeSess, "");
  ASSERT_EQ_STR(stChk.acMetaJson, "{}");

  printf("  [PASS] TC-4: Cross-conv deferred switch (bot_id match) + busy force_cancel\n");
}

/* ========================================================================== */
/* TC-5: 远端 exec_device_id 离线返回 BF_CHAT_E_EXEC_OFFLINE & DM_ROLE_PEER    */
/* ========================================================================== */

static void test_tc5_remote_exec_offline_and_peer_role(void)
{
  int64 i64ConvRemote = 0;
  char acBotUid[BF_CHAT_UID_CAP];
  char acConvUid[BF_CHAT_UID_CAP];
  int64 i64BotRemote = create_test_bot("RemoteExecBot", "dev-remote-secondary-2", DM_FALSE,
                                       &i64ConvRemote, acBotUid, sizeof(acBotUid));
  const bf_rpc_meta_st *pstMeta = bf_api_local_rpc_find(BF_RPC_CHAT_HANDOFF_TRIGGER);
  rpc_async_wait_st stRpcW;
  db_sess_chk_st stChk;
  char acReq[512];

  ASSERT_TRUE(NULL != pstMeta);
  ASSERT_TRUE(0u != (pstMeta->u32RolesMask & DM_ROLE_PEER));

  /* 5a. 远端节点未连接（离线）：5931 clean & handoff 均精准返回 BF_CHAT_E_EXEC_OFFLINE */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"bot_id\":%lld,\"conv_id\":%lld,\"mode\":\"clean\",\"force_cancel\":true}",
                 (long long)i64BotRemote, (long long)i64ConvRemote);
  dispatch_rpc_sync(DM_ROLE_UI, BF_RPC_CHAT_HANDOFF_TRIGGER, acReq, &stRpcW);
  ASSERT_EQ_INT(stRpcW.iRc, BF_CHAT_E_EXEC_OFFLINE);

  (void)snprintf(acReq, sizeof(acReq), "{\"bot_id\":%lld,\"conv_id\":%lld,\"mode\":\"handoff\"}",
                 (long long)i64BotRemote, (long long)i64ConvRemote);
  dispatch_rpc_sync(DM_ROLE_UI, BF_RPC_CHAT_HANDOFF_TRIGGER, acReq, &stRpcW);
  ASSERT_EQ_INT(stRpcW.iRc, BF_CHAT_E_EXEC_OFFLINE);

  /* 5b. 模拟远端从机收到 Channel-2 转发（DM_ROLE_PEER + bot_uid/conv_uid 映射，不循环再转发） */
  seed_redline_and_session(i64BotRemote, i64ConvRemote, "sess_remote_hot", "REMOTE_RL",
                           "REMOTE_SUM");
  acConvUid[0] = '\0';
  ASSERT_EQ_INT(bf_chat_conv_get_uid_cached(i64ConvRemote, acConvUid, sizeof(acConvUid)), DM_OK);
  ASSERT_TRUE('\0' != acConvUid[0]);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"bot_id\":999999,\"conv_id\":999999,\"bot_uid\":\"%s\",\"conv_uid\":\"%s\","
                 "\"mode\":\"clean\",\"clear_redlines\":true,\"skip_summary\":true}",
                 acBotUid, acConvUid);
  dispatch_rpc_sync(DM_ROLE_PEER, BF_RPC_CHAT_HANDOFF_TRIGGER, acReq, &stRpcW);
  ASSERT_EQ_INT(stRpcW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"ok\":true"));
  ASSERT_TRUE(NULL != strstr(stRpcW.acJson, "\"mode\":\"clean\""));
  query_sess_db(i64BotRemote, &stChk);
  ASSERT_EQ_STR(stChk.acNativeSess, "");
  ASSERT_EQ_STR(stChk.acMetaJson, "{}");
  ASSERT_EQ_INT(stChk.iPendingInject, 0);

  printf("  [PASS] TC-5: Remote exec_device_id BF_CHAT_E_EXEC_OFFLINE & DM_ROLE_PEER UID map\n");
}

/* ========================================================================== */
/* main                                                                       */
/* ========================================================================== */

int main(void)
{
  char acDir[512];
  char acDbPath[600];
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stAcpHooks;
  bf_api_local_rpc_opt_st stRpcOpt;
  size_t uLeaked = 0u;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  make_temp_dir(acDir, sizeof(acDir));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/sess_switch.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_proc_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-primary"}), DM_OK);

  memset(&g_stSpy, 0, sizeof(g_stSpy));
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev-primary";
  stChatHooks.pfIsDeviceOnline = spy_dev_online;
  stChatHooks.pfOnSessionReset = spy_on_sess_reset;
  stChatHooks.pfOnHandoffReset = spy_on_handoff_reset;
  stChatHooks.pfOnWorkerForceCancelTurn = spy_on_force_cancel;
  ASSERT_EQ_INT(bf_biz_chat_init(&stChatHooks), DM_OK);

  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ_INT(bf_api_acp_init(&stAcpHooks), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev-primary";
  ASSERT_EQ_INT(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  printf("[RUN] test_bf_session_switch\n");
  test_tc1_mode_a_manual_retire_and_fallbacks();
  test_tc2_mode_b_clean_zero_leak_reset();
  test_tc3_slash_clear_and_5919_convergence();
  test_tc4_cross_conv_deferred_and_force_cancel();
  test_tc5_remote_exec_offline_and_peer_role();

  bf_api_local_rpc_fini();
  bf_api_acp_fini();
  pump_ms(60u);
  bf_biz_chat_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  dm_db_close();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", uLeaked);
    return 1;
  }
  printf("[PASS] test_bf_session_switch (all 5 TCs passed, 0 leaked bytes)\n");
  return 0;
}
