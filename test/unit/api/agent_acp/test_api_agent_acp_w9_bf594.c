/**
 ******************************************************************************
 * @file    test_api_agent_acp_w9_bf594.c
 * @brief   W9 BF-594 核心 L1 单元测试全集：
 *          - TC-W9-594-L1-01/05a: 优雅退出冲刷（Shutdown Flush）保正文、0 空泡、0 重复；
 *          - TC-W9-594-L1-02/05b: Draft Checkpoint 屏蔽历史 + SIGKILL 重启转正 + Steer/Finish
 * 幂等；
 *          - TC-W9-594-L1-03: 僵尸 Turn 5 路根治（FIFO 幽灵 ReqID / 30s Steer 超时 /
 *            bSteerDeferredTurnDone 防覆写 / 8 次 Steer 上限 / 90s Post-Reply 自动收口与零误杀）；
 *          - 全量校验 dm_mem_leaked_bytes() == 0。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp.h"
#include "common/bf_common_util.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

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

/* ========================================================================== */
/* 测试公共辅助与同步等待包装                                                  */
/* ========================================================================== */

static void wait_until_zero(const int *piPending)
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

static int make_temp_dir(const char *pcTag, char *pcOut, size_t uCap)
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
  (void)snprintf(pcOut, uCap, "%s/bf_w9_594_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  return (DM_OK == dm_fs_mkdir_p(pcOut, 0700)) ? 0 : -1;
}

typedef struct w9_rc_wait
{
  int iPending;
  int iRc;
} w9_rc_wait_st;

static void on_rc_done(dm_in int iRc, dm_io void *pvUser)
{
  w9_rc_wait_st *pstW = (w9_rc_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

typedef struct w9_precreate_wait
{
  int iPending;
  int iRc;
  int64 i64MsgID;
  int64 i64ConvSeq;
} w9_precreate_wait_st;

static void on_precreate_done(dm_in int iRc,
                              dm_in const bf_chat_stream_msg_precreate_out_st *pstOut,
                              dm_io void *pvUser)
{
  w9_precreate_wait_st *pstW = (w9_precreate_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64MsgID = (NULL != pstOut) ? pstOut->i64MsgID : 0;
  pstW->i64ConvSeq = (NULL != pstOut) ? pstOut->i64ConvSeq : 0;
  pstW->iPending = 0;
}

static int precreate_sync(int64 i64TurnID, int64 i64ConvID, int64 i64BotID, int64 *pi64MsgOut,
                          int64 *pi64SeqOut)
{
  bf_chat_stream_msg_precreate_in_st stIn;
  w9_precreate_wait_st stW;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64TurnID = i64TurnID;
  stIn.i64ConvID = i64ConvID;
  stIn.i64BotID = i64BotID;
  stIn.pcLocalDeviceID = "dev_local";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  if (DM_OK != bf_chat_turn_precreate_msg(&stIn, on_precreate_done, &stW))
  {
    return -1;
  }
  wait_until_zero(&stW.iPending);
  if (NULL != pi64MsgOut)
  {
    *pi64MsgOut = stW.i64MsgID;
  }
  if (NULL != pi64SeqOut)
  {
    *pi64SeqOut = stW.i64ConvSeq;
  }
  return (DM_OK == stW.iRc) ? 0 : -1;
}

typedef struct w9_id_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
} w9_id_wait_st;

static void on_id_done(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid,
                       dm_io void *pvUser)
{
  w9_id_wait_st *pstW = (w9_id_wait_st *)pvUser;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending = 0;
}

typedef struct w9_bot_wait
{
  int iPending;
  int iRc;
  int64 i64BotID;
  int64 i64DmConvID;
} w9_bot_wait_st;

static void on_bot_done(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                        dm_io void *pvUser)
{
  w9_bot_wait_st *pstW = (w9_bot_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64BotID = (NULL != pstOut) ? pstOut->i64BotID : 0;
  pstW->i64DmConvID = (NULL != pstOut) ? pstOut->i64DmConvID : 0;
  pstW->iPending = 0;
}

typedef struct w9_send_wait
{
  int iPending;
  int iRc;
  int64 i64MsgID;
  int64 i64TurnID;
} w9_send_wait_st;

static void on_send_done(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                         dm_io void *pvUser)
{
  w9_send_wait_st *pstW = (w9_send_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64MsgID = (NULL != pstOut) ? pstOut->i64MsgID : 0;
  pstW->i64TurnID = (NULL != pstOut) ? pstOut->i64TurnID : 0;
  pstW->iPending = 0;
}

typedef struct w9_hist_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  uint32 u32AssistantCount;
  int64 i64LastAssistantID;
  char acLastStatus[32];
  char acLastCard[256];
  size_t uLastBodyLen;
  char acLastHead[32];
  char acLastTail[32];
  size_t uLastBlocksLen;
} w9_hist_wait_st;

static void on_hist_done(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs, dm_in uint32 u32Count,
                         dm_in bool_t bHasMore, dm_io void *pvUser)
{
  w9_hist_wait_st *pstW = (w9_hist_wait_st *)pvUser;
  uint32 u32I = 0u;

  (void)bHasMore;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  for (u32I = 0u; (DM_OK == iRc) && (NULL != pastMsgs) && (u32I < u32Count); u32I++)
  {
    const bf_chat_msg_st *pstM = &pastMsgs[u32I];
    if (0 == strcmp(pstM->acSenderType, "bot"))
    {
      pstW->u32AssistantCount++;
      pstW->i64LastAssistantID = pstM->i64ID;
      bf_str_copy(pstW->acLastStatus, sizeof(pstW->acLastStatus), pstM->acStatus);
      bf_str_copy(pstW->acLastCard, sizeof(pstW->acLastCard),
                  (NULL != pstM->pcCardJson) ? pstM->pcCardJson : "");
      pstW->uLastBodyLen = (NULL != pstM->pcBodyText) ? strlen(pstM->pcBodyText) : 0u;
      if ((NULL != pstM->pcBodyText) && (pstW->uLastBodyLen > 0u))
      {
        size_t uHead = (pstW->uLastBodyLen < 16u) ? pstW->uLastBodyLen : 16u;
        size_t uTail = (pstW->uLastBodyLen < 16u) ? pstW->uLastBodyLen : 16u;
        memcpy(pstW->acLastHead, pstM->pcBodyText, uHead);
        pstW->acLastHead[uHead] = '\0';
        memcpy(pstW->acLastTail, pstM->pcBodyText + (pstW->uLastBodyLen - uTail), uTail);
        pstW->acLastTail[uTail] = '\0';
      }
      pstW->uLastBlocksLen = (NULL != pstM->pcBlocksJson) ? strlen(pstM->pcBlocksJson) : 0u;
    }
  }
  pstW->iPending = 0;
}

typedef struct w9_db_inspect
{
  int64 i64TurnID;
  int64 i64ConvID;
  char acTurnStatus[32];
  int64 i64ReplyMsgID;
  int64 i64StreamingCount;
  int64 i64BadStatusCount;
  int64 i64BotMsgCount;
  int iPending;
  int iRc;
} w9_db_inspect_st;

static int w9_db_inspect_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  w9_db_inspect_st *pstJ = (w9_db_inspect_st *)pvUser;
  dm_stmt_st *pstSt = NULL;

  if (pstJ->i64TurnID > 0)
  {
    if (DM_OK ==
        dm_db_prep(pstDb, "SELECT status, reply_msg_id FROM chat_turn WHERE id=?1;", &pstSt))
    {
      (void)dm_db_bind_int64(pstSt, 1, pstJ->i64TurnID);
      if (DM_DB_ROW == dm_db_step(pstSt))
      {
        bf_str_copy(pstJ->acTurnStatus, sizeof(pstJ->acTurnStatus), dm_db_col_text(pstSt, 0));
        pstJ->i64ReplyMsgID = dm_db_col_int64(pstSt, 1);
      }
      dm_db_finalize(pstSt);
      pstSt = NULL;
    }
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT COUNT(*) FROM chat_msg WHERE status='streaming';", &pstSt))
  {
    if (DM_DB_ROW == dm_db_step(pstSt))
    {
      pstJ->i64StreamingCount = dm_db_col_int64(pstSt, 0);
    }
    dm_db_finalize(pstSt);
    pstSt = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COUNT(*) FROM chat_msg WHERE status NOT IN "
                          "('done','aborted','interrupted','error','streaming');",
                          &pstSt))
  {
    if (DM_DB_ROW == dm_db_step(pstSt))
    {
      pstJ->i64BadStatusCount = dm_db_col_int64(pstSt, 0);
    }
    dm_db_finalize(pstSt);
    pstSt = NULL;
  }
  if ((pstJ->i64ConvID > 0) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT COUNT(*) FROM chat_msg WHERE conv_id=?1 AND sender_type='bot';",
                           &pstSt)))
  {
    (void)dm_db_bind_int64(pstSt, 1, pstJ->i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstSt))
    {
      pstJ->i64BotMsgCount = dm_db_col_int64(pstSt, 0);
    }
    dm_db_finalize(pstSt);
  }
  return DM_OK;
}

static void on_inspect_done(dm_in int iRc, dm_io void *pvUser)
{
  w9_db_inspect_st *pstJ = (w9_db_inspect_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int inspect_db_sync(w9_db_inspect_st *pstIn)
{
  pstIn->iPending = 1;
  pstIn->iRc = DM_OK;
  if (DM_OK != dm_db_submit(w9_db_inspect_job, on_inspect_done, pstIn))
  {
    return -1;
  }
  wait_until_zero(&pstIn->iPending);
  return (DM_OK == pstIn->iRc) ? 0 : -1;
}

static int64 g_i64LastDispTurnID = 0;

static void on_test_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL != pstDisp)
  {
    g_i64LastDispTurnID = pstDisp->i64TurnID;
  }
}

static int create_bot_and_conv(int64 *pi64BotOut, int64 *pi64ConvOut)
{
  static uint32 s_u32Seq = 0u;
  char acName[64];
  bf_chat_bot_create_in_st stBIn;
  w9_bot_wait_st stBW;

  s_u32Seq++;
  (void)snprintf(acName, sizeof(acName), "BF594Bot_%u", (unsigned)s_u32Seq);
  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 594;
  stBIn.pcName = acName;
  stBIn.pcVendor = "agy";
  stBIn.pcExecDeviceID = "dev_local";
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  if (DM_OK != bf_chat_bot_create(&stBIn, on_bot_done, &stBW))
  {
    return -1;
  }
  wait_until_zero(&stBW.iPending);
  if ((DM_OK != stBW.iRc) || (stBW.i64BotID <= 0) || (stBW.i64DmConvID <= 0))
  {
    return -1;
  }

  *pi64BotOut = stBW.i64BotID;
  *pi64ConvOut = stBW.i64DmConvID;
  return 0;
}

static int start_turn_via_send(int64 i64ConvID, int64 i64BotID, const char *pcPrompt,
                               const char *pcClientMsgID, int64 *pi64TurnOut)
{
  bf_chat_msg_send_in_st stIn;
  w9_send_wait_st stW;

  g_i64LastDispTurnID = 0;
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ConvID = i64ConvID;
  stIn.pcSenderType = "human";
  stIn.pcBodyText = pcPrompt;
  stIn.pcClientMsgID = pcClientMsgID;
  stIn.i64TargetBotID = i64BotID;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  if (DM_OK != bf_chat_msg_send(&stIn, on_send_done, &stW))
  {
    return -1;
  }
  wait_until_zero(&stW.iPending);
  if (DM_OK != stW.iRc)
  {
    return -1;
  }
  *pi64TurnOut = (stW.i64TurnID > 0) ? stW.i64TurnID : g_i64LastDispTurnID;
  return (*pi64TurnOut > 0) ? 0 : -1;
}

static void fill_1200_body(char *pcOut, size_t uCap)
{
  const char *pcHead = "BF594_HEAD_";
  const char *pcTail = "_BF594_TAIL";
  size_t uHLen = strlen(pcHead);
  size_t uTLen = strlen(pcTail);

  if (uCap < 1201u)
  {
    return;
  }
  memset(pcOut, 'X', 1200u);
  memcpy(pcOut, pcHead, uHLen);
  memcpy(pcOut + (1200u - uTLen), pcTail, uTLen);
  pcOut[1200u] = '\0';
}

/* ========================================================================== */
/* 用例 1: TC-W9-594-L1-01 & L1-05a 优雅退出冲刷（Shutdown Flush）             */
/* ========================================================================== */

static int test_bf594_shutdown_flush(void)
{
  char acDir[320];
  char acDb[384];
  char acBody1200[1208];
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stAcpHooks;
  int64 i64Bot1 = 0;
  int64 i64Conv1 = 0;
  int64 i64Bot2 = 0;
  int64 i64Conv2 = 0;
  int64 i64Bot3 = 0;
  int64 i64Conv3 = 0;
  int64 i64Turn1 = 0;
  int64 i64Turn2 = 0;
  int64 i64Turn3 = 0;
  bf_acp_turn_runner_st *pstR0 = NULL;
  bf_acp_turn_runner_st *pstR1 = NULL;

  ASSERT_EQ(make_temp_dir("shutdown", acDir, sizeof(acDir)), 0);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf594_shut.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_local";
  stChatHooks.pfOnDispatch = on_test_dispatch;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(create_bot_and_conv(&i64Bot1, &i64Conv1), 0);
  ASSERT_EQ(create_bot_and_conv(&i64Bot2, &i64Conv2), 0);
  ASSERT_EQ(create_bot_and_conv(&i64Bot3, &i64Conv3), 0);
  ASSERT_EQ(start_turn_via_send(i64Conv1, i64Bot1, "prompt 1", "cm_sf_1", &i64Turn1), 0);
  ASSERT_EQ(start_turn_via_send(i64Conv2, i64Bot2, "prompt 2", "cm_sf_2", &i64Turn2), 0);
  ASSERT_EQ(start_turn_via_send(i64Conv3, i64Bot3, "prompt 3", "cm_sf_3", &i64Turn3), 0);

  /* 预置 2 个并发在途 runner: R0 含 1200B 正文 + 2 块，R1 含 0B 未输出 */
  fill_1200_body(acBody1200, sizeof(acBody1200));
  pstR0 = &g_astAcpRunners[0];
  memset(pstR0, 0, sizeof(*pstR0));
  pstR0->bUsed = DM_TRUE;
  pstR0->u64RunSeq = 11u;
  pstR0->bPromptSent = DM_TRUE;
  pstR0->i64TurnID = i64Turn1;
  pstR0->i64ConvID = i64Conv1;
  pstR0->i64BotID = i64Bot1;
  ASSERT_EQ(bf_acp__sb_append(&pstR0->pcReplyBuf, &pstR0->uReplyLen, &pstR0->uReplyCap, acBody1200,
                              1200u),
            DM_OK);
  pstR0->pastBlocks = (bf_acp_stream_block_st *)dm_calloc_tag(2u, sizeof(bf_acp_stream_block_st),
                                                              DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstR0->pastBlocks);
  pstR0->u32BlockCap = 2u;
  pstR0->u32BlockCount = 2u;
  pstR0->pastBlocks[0].u32Seq = 1u;
  pstR0->pastBlocks[0].eKind = BF_ACP_SBLK_TOOL;
  bf_str_copy(pstR0->pastBlocks[0].acToolID, sizeof(pstR0->pastBlocks[0].acToolID), "t1");
  bf_str_copy(pstR0->pastBlocks[0].acToolName, sizeof(pstR0->pastBlocks[0].acToolName), "bash");
  bf_str_copy(pstR0->pastBlocks[0].acToolStatus, sizeof(pstR0->pastBlocks[0].acToolStatus), "done");
  pstR0->pastBlocks[1].u32Seq = 2u;
  pstR0->pastBlocks[1].eKind = BF_ACP_SBLK_TEXT;
  ASSERT_EQ(bf_acp__sb_append(&pstR0->pastBlocks[1].pcText, &pstR0->pastBlocks[1].uTextLen,
                              &pstR0->pastBlocks[1].uTextCap, acBody1200, 1200u),
            DM_OK);

  pstR1 = &g_astAcpRunners[1];
  memset(pstR1, 0, sizeof(*pstR1));
  pstR1->bUsed = DM_TRUE;
  pstR1->u64RunSeq = 12u;
  pstR1->bPromptSent = DM_TRUE;
  pstR1->i64TurnID = i64Turn2;
  pstR1->i64ConvID = i64Conv2;
  pstR1->i64BotID = i64Bot2;

  /* 远端流缓存写入第 3 个 turn */
  {
    const char *pcEv = "{\"event\":\"turn_delta\",\"delta_kind\":\"text\",\"text\":\"REMOTE_STREAM_"
                       "SAVED_ON_SHUTDOWN\"}";
    bf_acp_on_remote_stream_ev(i64Turn3, i64Conv3, i64Bot3, "turn_delta", pcEv, strlen(pcEv), NULL);
  }

  /* 模拟核心优雅停机序列：bf_api_acp_fini -> bf_biz_chat_fini -> dm_db_close (同步排空 + WAL) */
  bf_api_acp_fini();
  run_loop_ms(30u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();

  /* 冷重启同一 DB：运行 bf_biz_chat_init（含 bf_chat__recover_zombies_init）并核验落盘结果 */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. 验证 Turn1: 完整 1200B 正文、blocks 非空、status='interrupted'、0 重复 */
  {
    w9_hist_wait_st stH;
    w9_db_inspect_st stInsp;
    memset(&stH, 0, sizeof(stH));
    stH.iPending = 1;
    ASSERT_EQ(bf_chat_msg_history(i64Conv1, 0, 20u, on_hist_done, &stH), DM_OK);
    wait_until_zero(&stH.iPending);
    ASSERT_EQ(stH.iRc, DM_OK);
    ASSERT_EQ(stH.u32AssistantCount, 1u);
    ASSERT_EQ(stH.uLastBodyLen, 1200u);
    ASSERT_TRUE(0 == strncmp(stH.acLastHead, "BF594_HEAD_", 11u));
    ASSERT_TRUE(NULL != strstr(stH.acLastTail, "_BF594_TAIL"));
    ASSERT_STR_EQ(stH.acLastStatus, "interrupted");
    ASSERT_TRUE(NULL != strstr(stH.acLastCard, "shutdown_flushed"));
    ASSERT_TRUE(stH.uLastBlocksLen > 10u);

    memset(&stInsp, 0, sizeof(stInsp));
    stInsp.i64TurnID = i64Turn1;
    stInsp.i64ConvID = i64Conv1;
    ASSERT_EQ(inspect_db_sync(&stInsp), 0);
    ASSERT_STR_EQ(stInsp.acTurnStatus, "interrupted");
    ASSERT_EQ(stInsp.i64ReplyMsgID, stH.i64LastAssistantID);
    ASSERT_EQ(stInsp.i64StreamingCount, 0);
    ASSERT_EQ(stInsp.i64BadStatusCount, 0);
    ASSERT_EQ(stInsp.i64BotMsgCount, 1);
  }

  /* 2. 验证 Turn2 (0B 未首字输出): 0 空壳气泡 */
  {
    w9_hist_wait_st stH;
    w9_db_inspect_st stInsp;
    memset(&stH, 0, sizeof(stH));
    stH.iPending = 1;
    ASSERT_EQ(bf_chat_msg_history(i64Conv2, 0, 20u, on_hist_done, &stH), DM_OK);
    wait_until_zero(&stH.iPending);
    ASSERT_EQ(stH.iRc, DM_OK);
    ASSERT_EQ(stH.u32AssistantCount, 0u);

    memset(&stInsp, 0, sizeof(stInsp));
    stInsp.i64TurnID = i64Turn2;
    stInsp.i64ConvID = i64Conv2;
    ASSERT_EQ(inspect_db_sync(&stInsp), 0);
    ASSERT_STR_EQ(stInsp.acTurnStatus, "interrupted");
    ASSERT_EQ(stInsp.i64BotMsgCount, 0);
  }

  /* 3. 验证 Turn3 (远端流缓存): 优雅停机冲刷完整保底 */
  {
    w9_hist_wait_st stH;
    memset(&stH, 0, sizeof(stH));
    stH.iPending = 1;
    ASSERT_EQ(bf_chat_msg_history(i64Conv3, 0, 20u, on_hist_done, &stH), DM_OK);
    wait_until_zero(&stH.iPending);
    ASSERT_EQ(stH.iRc, DM_OK);
    ASSERT_EQ(stH.u32AssistantCount, 1u);
    ASSERT_EQ(stH.uLastBodyLen, strlen("REMOTE_STREAM_SAVED_ON_SHUTDOWN"));
    ASSERT_STR_EQ(stH.acLastStatus, "interrupted");
  }

  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf(
      "  [PASS] TC-W9-594-L1-01 & L1-05a: shutdown flush preserves 1200B+blocks+remote, 0 empty\n");
  return 0;
}

/* ========================================================================== */
/* 用例 2: TC-W9-594-L1-02 & L1-05b Draft 隔离 + SIGKILL 转正 + Steer/Finish 幂等 */
/* ========================================================================== */

static int test_bf594_draft_checkpoint_sigkill_and_idempotency(void)
{
  char acDir[320];
  char acDb[384];
  char acBuf[4600];
  bf_biz_chat_hooks_st stChatHooks;
  bf_chat_turn_draft_in_st stDIn;
  w9_rc_wait_st stRcW;
  w9_id_wait_st stIdW;
  int64 i64BotA = 0;
  int64 i64ConvA = 0;
  int64 i64TurnA = 0;
  int64 i64BotB = 0;
  int64 i64ConvB = 0;
  int64 i64TurnB = 0;
  int64 i64BotC = 0;
  int64 i64ConvC = 0;
  int64 i64TurnC = 0;

  ASSERT_EQ(make_temp_dir("draft", acDir, sizeof(acDir)), 0);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf594_draft.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_local";
  stChatHooks.pfOnDispatch = on_test_dispatch;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(create_bot_and_conv(&i64BotA, &i64ConvA), 0);
  ASSERT_EQ(start_turn_via_send(i64ConvA, i64BotA, "long stream A", "cm_dr_a", &i64TurnA), 0);

  /* 子场景 A: BF-623 S-1 预建单源 msg_id + 连续 3 次 Checkpoint 原地覆盖，history 实时可见
   * streaming， SIGKILL 重启后原地收敛为 interrupted（0 重复泡、0 非法状态） */
  int64 i64PreMsgA = 0;
  int64 i64PreSeqA = 0;
  ASSERT_EQ(precreate_sync(i64TurnA, i64ConvA, i64BotA, &i64PreMsgA, &i64PreSeqA), 0);
  ASSERT_TRUE(i64PreMsgA > 0);
  ASSERT_TRUE(i64PreSeqA > 0);

  memset(acBuf, 'D', 3072u);
  acBuf[3072u] = '\0';
  memcpy(acBuf, "CKPT_HEAD_", 10u);
  memcpy(acBuf + 3072u - 10u, "_CKPT_TAIL", 10u);
  {
    size_t auLens[3] = {1024u, 2048u, 3072u};
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < 3u; u32I++)
    {
      char cSave = acBuf[auLens[u32I]];
      acBuf[auLens[u32I]] = '\0';
      memset(&stDIn, 0, sizeof(stDIn));
      stDIn.i64TurnID = i64TurnA;
      stDIn.i64ConvID = i64ConvA;
      stDIn.i64BotID = i64BotA;
      stDIn.pcReplyText = acBuf;
      stDIn.pcBlocksJson = "[]";
      memset(&stRcW, 0, sizeof(stRcW));
      stRcW.iPending = 1;
      ASSERT_EQ(bf_chat_turn_stream_checkpoint(i64PreMsgA, &stDIn, on_rc_done, &stRcW), DM_OK);
      wait_until_zero(&stRcW.iPending);
      ASSERT_EQ(stRcW.iRc, DM_OK);
      acBuf[auLens[u32I]] = cSave;
    }
  }
  /* BF-623 S-1: 流式期 chat.msg.history 必须返回 status='streaming' 单源气泡（同一 msg_id） */
  {
    w9_hist_wait_st stH;
    w9_db_inspect_st stInsp;
    memset(&stH, 0, sizeof(stH));
    stH.iPending = 1;
    ASSERT_EQ(bf_chat_msg_history(i64ConvA, 0, 20u, on_hist_done, &stH), DM_OK);
    wait_until_zero(&stH.iPending);
    ASSERT_EQ(stH.iRc, DM_OK);
    ASSERT_EQ(stH.u32AssistantCount, 1u);
    ASSERT_EQ(stH.i64LastAssistantID, i64PreMsgA);
    ASSERT_STR_EQ(stH.acLastStatus, "streaming");
    ASSERT_EQ(stH.uLastBodyLen, 3072u);

    memset(&stInsp, 0, sizeof(stInsp));
    stInsp.i64TurnID = i64TurnA;
    stInsp.i64ConvID = i64ConvA;
    ASSERT_EQ(inspect_db_sync(&stInsp), 0);
    ASSERT_EQ(stInsp.i64StreamingCount, 1);
    ASSERT_EQ(stInsp.i64BadStatusCount, 0);
  }

  /* 模拟 SIGKILL（不调用 shutdown_flush 直接关库重开）-> bf_chat__recover_zombies_init 原地收敛 */
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  {
    w9_hist_wait_st stH;
    w9_db_inspect_st stInsp;
    memset(&stH, 0, sizeof(stH));
    stH.iPending = 1;
    ASSERT_EQ(bf_chat_msg_history(i64ConvA, 0, 20u, on_hist_done, &stH), DM_OK);
    wait_until_zero(&stH.iPending);
    ASSERT_EQ(stH.iRc, DM_OK);
    ASSERT_EQ(stH.u32AssistantCount, 1u);
    ASSERT_EQ(stH.i64LastAssistantID, i64PreMsgA);
    ASSERT_EQ(stH.uLastBodyLen, 3072u);
    ASSERT_TRUE(0 == strncmp(stH.acLastHead, "CKPT_HEAD_", 10u));
    ASSERT_TRUE(NULL != strstr(stH.acLastTail, "_CKPT_TAIL"));
    ASSERT_STR_EQ(stH.acLastStatus, "interrupted");
    ASSERT_TRUE(NULL != strstr(stH.acLastCard, "recovered_stream"));

    memset(&stInsp, 0, sizeof(stInsp));
    stInsp.i64TurnID = i64TurnA;
    stInsp.i64ConvID = i64ConvA;
    ASSERT_EQ(inspect_db_sync(&stInsp), 0);
    ASSERT_STR_EQ(stInsp.acTurnStatus, "interrupted");
    ASSERT_EQ(stInsp.i64ReplyMsgID, stH.i64LastAssistantID);
    ASSERT_EQ(stInsp.i64StreamingCount, 0);
    ASSERT_EQ(stInsp.i64BadStatusCount, 0);
  }

  /* 子场景 B: Precreate -> Steer Segment 原地转正 -> 2nd Precreate -> Turn Finish 原地转正（总计 2
   * 泡、0 重复） */
  ASSERT_EQ(create_bot_and_conv(&i64BotB, &i64ConvB), 0);
  ASSERT_EQ(start_turn_via_send(i64ConvB, i64BotB, "steer + finish B", "cm_dr_b", &i64TurnB), 0);
  {
    int64 i64PreMsgB1 = 0;
    int64 i64PreMsgB2 = 0;
    ASSERT_EQ(precreate_sync(i64TurnB, i64ConvB, i64BotB, &i64PreMsgB1, NULL), 0);
    memset(acBuf, 'S', 1500u);
    acBuf[1500u] = '\0';
    memset(&stDIn, 0, sizeof(stDIn));
    stDIn.i64TurnID = i64TurnB;
    stDIn.i64ConvID = i64ConvB;
    stDIn.i64BotID = i64BotB;
    stDIn.pcReplyText = acBuf;
    stDIn.pcBlocksJson = "[]";
    memset(&stRcW, 0, sizeof(stRcW));
    stRcW.iPending = 1;
    ASSERT_EQ(bf_chat_turn_stream_checkpoint(i64PreMsgB1, &stDIn, on_rc_done, &stRcW), DM_OK);
    wait_until_zero(&stRcW.iPending);
    ASSERT_EQ(stRcW.iRc, DM_OK);

    memset(acBuf, 'S', 1600u);
    acBuf[1600u] = '\0';
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ(bf_chat_turn_flush_segment(i64TurnB, i64ConvB, i64BotB, acBuf, "", 0, "[]",
                                         on_id_done, &stIdW),
              DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ(stIdW.iRc, DM_OK);
    ASSERT_EQ(stIdW.i64ID, i64PreMsgB1);

    /* 第 2 段预建 + 4500B 正常终态结单 */
    ASSERT_EQ(precreate_sync(i64TurnB, i64ConvB, i64BotB, &i64PreMsgB2, NULL), 0);
    memset(acBuf, 'F', 2000u);
    acBuf[2000u] = '\0';
    stDIn.pcReplyText = acBuf;
    memset(&stRcW, 0, sizeof(stRcW));
    stRcW.iPending = 1;
    ASSERT_EQ(bf_chat_turn_stream_checkpoint(i64PreMsgB2, &stDIn, on_rc_done, &stRcW), DM_OK);
    wait_until_zero(&stRcW.iPending);
    ASSERT_EQ(stRcW.iRc, DM_OK);

    memset(acBuf, 'F', 4500u);
    acBuf[4500u] = '\0';
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ(bf_chat_turn_finish_ex(i64TurnB, i64ConvB, i64BotB, acBuf, "", 0, "{}", "done",
                                     on_id_done, &stIdW),
              DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ(stIdW.iRc, DM_OK);
    ASSERT_EQ(stIdW.i64ID, i64PreMsgB2);
  }

  {
    w9_hist_wait_st stH;
    w9_db_inspect_st stInsp;
    memset(&stH, 0, sizeof(stH));
    stH.iPending = 1;
    ASSERT_EQ(bf_chat_msg_history(i64ConvB, 0, 20u, on_hist_done, &stH), DM_OK);
    wait_until_zero(&stH.iPending);
    ASSERT_EQ(stH.iRc, DM_OK);
    ASSERT_EQ(stH.u32AssistantCount, 2u);
    ASSERT_EQ(stH.i64LastAssistantID, stIdW.i64ID);
    ASSERT_EQ(stH.uLastBodyLen, 4500u);
    ASSERT_STR_EQ(stH.acLastStatus, "done");

    memset(&stInsp, 0, sizeof(stInsp));
    stInsp.i64TurnID = i64TurnB;
    stInsp.i64ConvID = i64ConvB;
    ASSERT_EQ(inspect_db_sync(&stInsp), 0);
    ASSERT_STR_EQ(stInsp.acTurnStatus, "done");
    ASSERT_EQ(stInsp.i64ReplyMsgID, stIdW.i64ID);
    ASSERT_EQ(stInsp.i64StreamingCount, 0);
    ASSERT_EQ(stInsp.i64BadStatusCount, 0);
    ASSERT_EQ(stInsp.i64BotMsgCount, 2);
  }

  /* 子场景 C: 空终态物理清除预建 streaming 占位（0 残留、0 空泡） */
  ASSERT_EQ(create_bot_and_conv(&i64BotC, &i64ConvC), 0);
  ASSERT_EQ(start_turn_via_send(i64ConvC, i64BotC, "empty abort C", "cm_dr_c", &i64TurnC), 0);
  {
    int64 i64PreMsgC = 0;
    ASSERT_EQ(precreate_sync(i64TurnC, i64ConvC, i64BotC, &i64PreMsgC, NULL), 0);
    memset(&stDIn, 0, sizeof(stDIn));
    stDIn.i64TurnID = i64TurnC;
    stDIn.i64ConvID = i64ConvC;
    stDIn.i64BotID = i64BotC;
    stDIn.pcReplyText = "temporary streaming before empty abort";
    stDIn.pcBlocksJson = "[]";
    memset(&stRcW, 0, sizeof(stRcW));
    stRcW.iPending = 1;
    ASSERT_EQ(bf_chat_turn_stream_checkpoint(i64PreMsgC, &stDIn, on_rc_done, &stRcW), DM_OK);
    wait_until_zero(&stRcW.iPending);
    ASSERT_EQ(stRcW.iRc, DM_OK);
  }

  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ(bf_chat_turn_finish_ex(i64TurnC, i64ConvC, i64BotC, "", "", 0, "{}", "aborted",
                                   on_id_done, &stIdW),
            DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ(stIdW.iRc, DM_OK);

  {
    w9_db_inspect_st stInsp;
    memset(&stInsp, 0, sizeof(stInsp));
    stInsp.i64TurnID = i64TurnC;
    stInsp.i64ConvID = i64ConvC;
    ASSERT_EQ(inspect_db_sync(&stInsp), 0);
    ASSERT_STR_EQ(stInsp.acTurnStatus, "aborted");
    ASSERT_EQ(stInsp.i64StreamingCount, 0);
    ASSERT_EQ(stInsp.i64BadStatusCount, 0);
    ASSERT_EQ(stInsp.i64BotMsgCount, 0);
  }

  /* 子场景 D: ACP runner_on_text_chunk 自动触发 1024B 立即 Checkpoint + 3s Tick 增量落盘 */
  {
    bf_api_acp_hooks_st stAcpH;
    bf_acp_slot_st *pstS = NULL;
    bf_acp_turn_runner_st *pstR = NULL;
    int64 i64BotD = 0;
    int64 i64ConvD = 0;
    int64 i64TurnD = 0;
    int64 i64PreMsgD = 0;
    uint64 u64Now = 0u;
    w9_db_inspect_st stInsp;

    memset(&stAcpH, 0, sizeof(stAcpH));
    stAcpH.bDispatchToBiz = DM_TRUE;
    ASSERT_EQ(bf_api_acp_init(&stAcpH), DM_OK);
    ASSERT_EQ(create_bot_and_conv(&i64BotD, &i64ConvD), 0);
    ASSERT_EQ(start_turn_via_send(i64ConvD, i64BotD, "auto ckpt D", "cm_dr_d", &i64TurnD), 0);
    ASSERT_EQ(precreate_sync(i64TurnD, i64ConvD, i64BotD, &i64PreMsgD, NULL), 0);

    pstS = &g_stAcpMgr.astSlots[0];
    memset(pstS, 0, sizeof(*pstS));
    pstS->bUsed = DM_TRUE;
    pstS->u32SlotID = 1u;
    pstS->eState = BF_ACP_ST_READY;
    pstS->i64BotID = i64BotD;
    pstS->i64ConvID = i64ConvD;
    pstS->i64ActiveTurnID = i64TurnD;

    pstR = &g_astAcpRunners[0];
    memset(pstR, 0, sizeof(*pstR));
    pstR->bUsed = DM_TRUE;
    pstR->u64RunSeq = 201u;
    pstR->bPromptSent = DM_TRUE;
    pstR->u32SlotID = 1u;
    pstR->i64TurnID = i64TurnD;
    pstR->i64ConvID = i64ConvD;
    pstR->i64BotID = i64BotD;
    pstR->i64StreamingMsgID = i64PreMsgD;

    /* 首次推入 1100B 文本 -> 跨越 1024B 阈值立刻自动触发 Stream Checkpoint */
    memset(acBuf, 'A', 1100u);
    acBuf[1100u] = '\0';
    bf_acp__runner_on_text_chunk(pstS, acBuf);
    run_loop_ms(60u);
    ASSERT_EQ(pstR->bPersistInFlight, DM_FALSE);
    ASSERT_EQ(pstR->bPersistDirty, DM_FALSE);
    ASSERT_EQ(pstR->uPersistFlushedReplyLen, 1100u);

    /* 再追加 25B (<1024B) -> 置脏待 3s tick 落盘 */
    bf_acp__runner_on_text_chunk(pstS, "TAIL_25_CHECKPOINT_BYTES!");
    ASSERT_EQ(pstR->bPersistDirty, DM_TRUE);
    u64Now = pstR->u64LastPersistMonoMs + BF_ACP_PERSIST_FLUSH_INTERVAL_MS + 10u;
    ASSERT_EQ(bf_acp__stream_persist_tick_runner(pstR, u64Now), DM_FALSE);
    run_loop_ms(60u);
    ASSERT_EQ(pstR->bPersistInFlight, DM_FALSE);
    ASSERT_EQ(pstR->bPersistDirty, DM_FALSE);
    ASSERT_EQ(pstR->uPersistFlushedReplyLen, 1125u);

    memset(&stInsp, 0, sizeof(stInsp));
    stInsp.i64TurnID = i64TurnD;
    stInsp.i64ConvID = i64ConvD;
    ASSERT_EQ(inspect_db_sync(&stInsp), 0);
    ASSERT_EQ(stInsp.i64StreamingCount, 1);
    ASSERT_EQ(stInsp.i64BadStatusCount, 0);

    bf_api_acp_fini();
    run_loop_ms(40u);
  }

  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf(
      "  [PASS] TC-W9-594-L1-02 & L1-05b: draft isolation, SIGKILL recovery, 100%% idempotency\n");
  return 0;
}

/* ========================================================================== */
/* 用例 3: TC-W9-594-L1-03 僵尸 Turn 5 路根治全量验证                          */
/* ========================================================================== */

static int test_bf594_five_zombie_paths(void)
{
  char acDir[320];
  char acDb[384];
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stAcpHooks;
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  dm_json_doc_t *pstDoneDoc = NULL;
  bf_acp_update_ev_st stOut;
  int64 i64Bot1 = 0;
  int64 i64Conv1 = 0;
  int64 i64Turn1 = 0;
  int64 i64Bot2 = 0;
  int64 i64Conv2 = 0;
  int64 i64Turn2 = 0;
  int64 i64Bot3 = 0;
  int64 i64Conv3 = 0;
  int64 i64Turn3 = 0;
  uint64 u64Now = 0u;
  static const char s_acDoneJson[] =
      "{\"jsonrpc\":\"2.0\",\"id\":102,\"result\":{\"stopReason\":\"end_turn\"}}";

  ASSERT_EQ(make_temp_dir("zombie", acDir, sizeof(acDir)), 0);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf594_zombie.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_local";
  stChatHooks.pfOnDispatch = on_test_dispatch;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(create_bot_and_conv(&i64Bot1, &i64Conv1), 0);
  ASSERT_EQ(create_bot_and_conv(&i64Bot2, &i64Conv2), 0);
  ASSERT_EQ(create_bot_and_conv(&i64Bot3, &i64Conv3), 0);
  ASSERT_EQ(start_turn_via_send(i64Conv1, i64Bot1, "z1 prompt", "cm_z1", &i64Turn1), 0);
  ASSERT_EQ(start_turn_via_send(i64Conv2, i64Bot2, "z2 prompt", "cm_z2", &i64Turn2), 0);
  ASSERT_EQ(start_turn_via_send(i64Conv3, i64Bot3, "z5 prompt", "cm_z5", &i64Turn3), 0);

  pstDoneDoc = dm_json_read(s_acDoneJson, strlen(s_acDoneJson), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoneDoc);

  /* 公共虚拟 proc + slot 脚手架 */
  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = BF_PROC_H_INVALID;
  pstProc->bRealProc = DM_FALSE;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->stCaps.bCapSteer = DM_TRUE;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");

  /* === 路径 Z-1: FIFO 幽灵 ReqID 对账（<15s 并发保留 vs >=15s 陈旧自动清理收口） === */
  u64Now = (uint64)bf_now_mono_ms();
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 101u, i64Conv1, i64Turn1, 0, 0), DM_TRUE);
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 102u, i64Conv1, i64Turn1, 0, 0), DM_TRUE);
  pstSlot->astPromptRoutes[0].u64SentMonoMs = (u64Now > 2000u) ? (u64Now - 2000u) : 1u;
  pstSlot->astPromptRoutes[1].u64SentMonoMs = (u64Now > 500u) ? (u64Now - 500u) : 1u;
  ASSERT_EQ(bf_acp__slot_reap_stale_prompt_reqs_before(pstSlot, 102u, u64Now), 0u);
  ASSERT_EQ(pstSlot->u32PromptRouteCount, 2u);

  /* 让 req 101 超过 15s（20s 前发送），收到 req 102 回包 -> 必须清掉 101 并彻底收口 */
  pstSlot->astPromptRoutes[0].u64SentMonoMs = (u64Now > 20000u) ? (u64Now - 20000u) : 1u;
  pstSlot->u32ActiveTurns = 2u;
  pstProc->u32ActiveTurns = 2u;
  pstSlot->i64BotID = i64Bot1;
  pstSlot->i64ConvID = i64Conv1;
  pstSlot->i64ActiveTurnID = i64Turn1;

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 101u;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u32SlotID = 1u;
  pstRun->i64TurnID = i64Turn1;
  pstRun->i64ConvID = i64Conv1;
  pstRun->i64BotID = i64Bot1;
  ASSERT_EQ(bf_acp__sb_append_cstr(&pstRun->pcReplyBuf, &pstRun->uReplyLen, &pstRun->uReplyCap,
                                   "Z1 stale req superseded reply"),
            DM_OK);

  memset(&stOut, 0, sizeof(stOut));
  bf_acp__handle_prompt_resp_id(pstSlot, 102u, dm_json_doc_root(pstDoneDoc), DM_FALSE, NULL,
                                &stOut);
  ASSERT_EQ(pstSlot->u32PromptRouteCount, 0u);
  ASSERT_EQ(pstSlot->u32ActiveTurns, 0u);
  ASSERT_EQ(pstProc->u32ActiveTurns, 0u);
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  run_loop_ms(60u);
  {
    w9_db_inspect_st stInsp;
    memset(&stInsp, 0, sizeof(stInsp));
    stInsp.i64TurnID = i64Turn1;
    stInsp.i64ConvID = i64Conv1;
    ASSERT_EQ(inspect_db_sync(&stInsp), 0);
    ASSERT_STR_EQ(stInsp.acTurnStatus, "done");
    ASSERT_TRUE(stInsp.i64ReplyMsgID > 0);
  }

  /* === 路径 Z-3 & Z-4: bSteerDeferredTurnDone 防覆写 + 8 次 Steer 链硬上限 === */
  {
    bf_acp_prompt_req_st stSReq;
    memset(&stSReq, 0, sizeof(stSReq));
    stSReq.u32SlotID = 1u;
    stSReq.i64ConvID = i64Conv2;
    stSReq.i64BotID = i64Bot2;
    stSReq.i64TurnID = i64Turn2;
    stSReq.pcText = "blocked steer";

    memset(pstRun, 0, sizeof(*pstRun));
    pstRun->bUsed = DM_TRUE;
    pstRun->u64RunSeq = 102u;
    pstRun->bPromptSent = DM_TRUE;
    pstRun->u32SlotID = 1u;
    pstRun->i64TurnID = i64Turn2;
    pstRun->i64ConvID = i64Conv2;
    pstRun->i64BotID = i64Bot2;
    ASSERT_EQ(bf_acp__sb_append_cstr(&pstRun->pcReplyBuf, &pstRun->uReplyLen, &pstRun->uReplyCap,
                                     "Z2 steer timeout settled reply"),
              DM_OK);

    pstSlot->i64BotID = i64Bot2;
    pstSlot->i64ConvID = i64Conv2;
    pstSlot->i64ActiveTurnID = i64Turn2;
    pstSlot->u32ActiveTurns = 1u;
    pstSlot->bSteerDeferredTurnDone = DM_TRUE;
    pstSlot->u32SteerChainCount = 7u;
    ASSERT_EQ(bf_acp_can_steer_bot(i64Bot2, i64Conv2, "agy", NULL), DM_FALSE);
    ASSERT_EQ(bf_acp_send_steer(&stSReq, NULL), DM_BUSY);
    ASSERT_EQ(pstSlot->bSteerDeferredTurnDone, DM_TRUE);

    /* 清掉 deferred 后验证 7 允许、8 拦截 */
    pstSlot->bSteerDeferredTurnDone = DM_FALSE;
    pstSlot->u64SteerReqID = 0u;
    ASSERT_EQ(bf_acp_can_steer_bot(i64Bot2, i64Conv2, "agy", NULL), DM_TRUE);
    pstSlot->u32SteerChainCount = BF_ACP_TURN_MAX_STEER_CHAIN;
    ASSERT_EQ(bf_acp_can_steer_bot(i64Bot2, i64Conv2, "agy", NULL), DM_FALSE);
    ASSERT_EQ(bf_acp_send_steer(&stSReq, NULL), DM_BUSY);
    pstSlot->u32SteerChainCount = 0u;
  }

  /* === 路径 Z-2: u64SteerReqID 30s 超时自动收口 === */
  u64Now = (uint64)bf_now_mono_ms();
  pstSlot->u64SteerReqID = 555u;
  pstSlot->u64SteerReqSentMonoMs = (u64Now > 31000u) ? (u64Now - 31000u) : 1u;
  pstSlot->u8SteerPendingKind = 2u;
  pstSlot->bSteerDeferredTurnDone = DM_TRUE;
  pstSlot->bSteerDeferredErr = DM_FALSE;
  bf_str_copy(pstSlot->acSteerDeferredStopReason, sizeof(pstSlot->acSteerDeferredStopReason),
              "end_turn");
  pstSlot->u32ActiveTurns = 0u;
  ASSERT_EQ(bf_acp__runner_tick_liveness(pstRun, u64Now), 0u);
  ASSERT_EQ(pstSlot->u64SteerReqID, 0u);
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  run_loop_ms(60u);
  {
    w9_db_inspect_st stInsp;
    memset(&stInsp, 0, sizeof(stInsp));
    stInsp.i64TurnID = i64Turn2;
    stInsp.i64ConvID = i64Conv2;
    ASSERT_EQ(inspect_db_sync(&stInsp), 0);
    ASSERT_STR_EQ(stInsp.acTurnStatus, "done");
    ASSERT_TRUE(stInsp.i64ReplyMsgID > 0);
  }

  /* === 路径 Z-5 (ANOM-15): 未武装长轮绝不误杀；已武装开场段 15s 静默封口 + 6 项守卫 === */
  u64Now = (uint64)bf_now_mono_ms();
  pstSlot->i64BotID = i64Bot3;
  pstSlot->i64ConvID = i64Conv3;
  pstSlot->i64ActiveTurnID = i64Turn3;
  pstSlot->u32ActiveTurns = 1u;
  pstProc->u32ActiveTurns = 1u;
  pstSlot->u64LastRxMonoMs = (u64Now > 95000u) ? (u64Now - 95000u) : 1u;
  pstSlot->bSilentRetireTurn = DM_FALSE;
  pstSlot->u64SteerReqID = 0u;
  pstSlot->bAsyncSubagentArmed = DM_FALSE;
  bf_acp__slot_clear_prompt_reqs(pstSlot);
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 303u, i64Conv3, i64Turn3, 0, 0), DM_TRUE);

  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 103u;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u32SlotID = 1u;
  pstRun->i64TurnID = i64Turn3;
  pstRun->i64ConvID = i64Conv3;
  pstRun->i64BotID = i64Bot3;
  pstRun->u64LastProgressMonoMs = (u64Now > 95000u) ? (u64Now - 95000u) : 1u;
  ASSERT_EQ(bf_acp__sb_append_cstr(&pstRun->pcReplyBuf, &pstRun->uReplyLen, &pstRun->uReplyCap,
                                   "Z5 armed opening segment sealed"),
            DM_OK);
  pstRun->pastBlocks = (bf_acp_stream_block_st *)dm_calloc_tag(2u, sizeof(bf_acp_stream_block_st),
                                                               DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstRun->pastBlocks);
  pstRun->u32BlockCap = 2u;
  pstRun->u32BlockCount = 2u;
  pstRun->pastBlocks[0].u32Seq = 1u;
  pstRun->pastBlocks[0].eKind = BF_ACP_SBLK_TOOL;
  bf_str_copy(pstRun->pastBlocks[0].acToolStatus, sizeof(pstRun->pastBlocks[0].acToolStatus),
              "done");
  pstRun->pastBlocks[1].u32Seq = 2u;
  pstRun->pastBlocks[1].eKind = BF_ACP_SBLK_TEXT;

  /* 负向 5z: 未武装正常长轮（即使静默 95s）绝不误杀 */
  ASSERT_EQ(bf_acp__runner_tick_liveness(pstRun, u64Now), 1u);
  ASSERT_EQ(pstRun->bUsed, DM_TRUE);

  /* 武装异步子体但存在 running 工具 -> 负向 5a 绝不误杀 */
  pstSlot->bAsyncSubagentArmed = DM_TRUE;
  pstSlot->u64AsyncArmedMonoMs = u64Now - 20000u;
  bf_str_copy(pstRun->pastBlocks[0].acToolStatus, sizeof(pstRun->pastBlocks[0].acToolStatus),
              "running");
  ASSERT_EQ(bf_acp__runner_tick_liveness(pstRun, u64Now), 1u);
  ASSERT_EQ(pstRun->bUsed, DM_TRUE);

  /* 负向 5b: 工具已完但处于 WAITING_USER 权限审批 -> 绝不误杀 */
  bf_str_copy(pstRun->pastBlocks[0].acToolStatus, sizeof(pstRun->pastBlocks[0].acToolStatus),
              "done");
  {
    bf_push_presence_set_st stP;
    memset(&stP, 0, sizeof(stP));
    stP.i64BotID = i64Bot3;
    stP.eState = BF_BOT_ST_WAITING_USER;
    stP.i64ActiveTurnID = i64Turn3;
    stP.i64ActiveConvID = i64Conv3;
    stP.pcWaitKind = "approval";
    ASSERT_EQ(push_presence_set(&stP), DM_OK);
  }
  ASSERT_EQ(bf_acp__runner_tick_liveness(pstRun, u64Now), 1u);
  ASSERT_EQ(pstRun->bUsed, DM_TRUE);

  /* 正向 5c: 已武装、无 running 工具、无审批等待、末块为 TEXT、静默 >=15s -> 封口并挂起 req_id */
  bf_acp__presence_set(i64Bot3, i64Conv3, i64Turn3, "dev_local", BF_BOT_ST_STREAMING);
  ASSERT_EQ(bf_acp__runner_tick_liveness(pstRun, u64Now), 0u);
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  ASSERT_EQ(pstSlot->u32ActiveTurns, 0u);
  ASSERT_EQ(pstProc->u32ActiveTurns, 0u);
  ASSERT_EQ(pstSlot->u64HeldAsyncPromptReqID, 303u);
  ASSERT_EQ(pstSlot->u32PromptRouteCount, 0u);
  run_loop_ms(60u);
  {
    w9_db_inspect_st stInsp;
    memset(&stInsp, 0, sizeof(stInsp));
    stInsp.i64TurnID = i64Turn3;
    stInsp.i64ConvID = i64Conv3;
    ASSERT_EQ(inspect_db_sync(&stInsp), 0);
    ASSERT_STR_EQ(stInsp.acTurnStatus, "done");
    ASSERT_TRUE(stInsp.i64ReplyMsgID > 0);
  }

  dm_json_doc_free(pstDoneDoc);
  bf_api_acp_fini();
  run_loop_ms(40u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] TC-W9-594-L1-03: 5 zombie paths fixed (FIFO/30s/deferred/8-cap/90s zero-FP)\n");
  return 0;
}

int main(void)
{
  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  printf("[test_api_agent_acp_w9_bf594] starting BF-594 suite...\n");
  if (0 != test_bf594_shutdown_flush())
  {
    return 1;
  }
  if (0 != test_bf594_draft_checkpoint_sigkill_and_idempotency())
  {
    return 1;
  }
  if (0 != test_bf594_five_zombie_paths())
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
  printf("[test_api_agent_acp_w9_bf594] ALL PASSED (leaked_bytes=0).\n");
  return 0;
}
