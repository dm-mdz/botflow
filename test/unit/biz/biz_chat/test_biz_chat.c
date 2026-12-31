/**
 ******************************************************************************
 * @file    test_biz_chat.c
 * @brief   B2 对话、排队撤回合并、高级输入与多 Bot 协作全量单元测试：
 *          - 14 表幂等迁移、Role/Group/Bot/Conv CRUD 与管理 Bot/默认组/解散群保护；
 *          - 双层记忆 4,000 中文码点红线、NUL/非法 UTF-8 拦截、MCP global 权限校验；
 *          - agy turbo 掩码写防回退（BF-268）、Codex service_tier 与自定义模型 ID；
 *          - client_msg_id 幂等防重与 20 条连续 conv_seq（BF-266）；
 *          - 100 次并发撤回 vs 领队竞态压测（BF-263：0 丢消息、0 双消费、0 死锁）；
 *          - N>=2 合并与附件 SHA-256 去重（BF-265 / BF-262）；
 *          - 绑定主运行电脑离线绝不自动切机 + 人工/管理 AI 切机合并续跑；
 *          - 三层 / 与 /compact 自动平滑降级 handoff_fallback、cap_audio 降级、
 *            轮中遥测 size==0 零 NaN、多 Bot 防乒乓链深 4 / 连锁 8 与暂停态；
 *          - 退出前断言 dm_mem_leaked_bytes() == 0。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "biz/chat/bf_biz_chat.h"
#include "common/bf_common_util.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/usage/bf_svc_usage_ext.h"

extern void bf_biz_chat_set_queue_limit(dm_in uint32 u32MaxPerConv);
extern int bf_chat_compact_hook_set(dm_in const bf_chat_compact_hook_cfg_st *pstCfg);
extern int bf_chat_compact_hook_get(dm_out bf_chat_compact_hook_cfg_st *pstOut);
extern int bf_chat_unread_list(dm_in int64 i64BotID, dm_in bool_t bOnlyPending,
                               dm_in bf_chat_unread_cb pfDone, dm_io void *pvUser);

#include <math.h>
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
      fprintf(stderr, "[FAIL] %s:%d: %s ('%s') != %s ('%s')\n", __FILE__, __LINE__, #a,            \
              _sa ? _sa : "(null)", #b, _sb ? _sb : "(null)");                                     \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static void wait_until_zero(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

typedef struct db_fence_wait
{
  int iPending;
  int iRc;
} db_fence_wait_st;

static int db_fence_noop_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pstDb;
  (void)pvUser;
  return DM_OK;
}

static void db_fence_noop_done(dm_in int iRc, dm_io void *pvUser)
{
  db_fence_wait_st *pstW = (db_fence_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static void db_fence_rounds(dm_in uint32 u32Rounds)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Rounds; u32I++)
  {
    db_fence_wait_st stF = {1, DM_OK};
    ASSERT_EQ_INT(dm_db_submit(db_fence_noop_job, db_fence_noop_done, &stF), DM_OK);
    wait_until_zero(&stF.iPending);
    ASSERT_EQ_INT(stF.iRc, DM_OK);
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
  (void)snprintf(pcOut, uCap, "%s/bf_p3b_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

/* ======================== 测试用可控 Hooks ======================== */

#define TEST_PUSH_HIST_MAX 64u
#define TEST_SYNC_HIST_MAX 64u

typedef struct test_hook_state
{
  char acOfflineDev[64];
  int64 i64PausedBotID;
  int64 i64ManagerBotID;
  int64 i64ManagerBotID2;
  uint32 u32PushCount;
  char acLastPushJson[1024];
  uint16 u16LastPushTopic;
  uint16 au16PushTopic[TEST_PUSH_HIST_MAX];
  char aacPushJson[TEST_PUSH_HIST_MAX][1024];
  uint32 u32SyncMsgCount;
  char aacSyncMsgUIDs[TEST_SYNC_HIST_MAX][BF_CHAT_UID_CAP];
  uint32 u32DispatchCbCount;
  int64 i64LastDispatchTurnID;
  int64 i64LastDispatchConvID;
  int64 i64LastDispatchBotID;
  uint32 u32LastDispatchFedCount;
  int64 i64LastDispatchFirstMsgID;
  int64 i64LastDispatchLastMsgID;
  int64 ai64LastDispatchFedIDs[BF_CHAT_BATCH_MSG_MAX];
  uint32 u32LastDispatchUniqueAttach;
  uint32 u32LastDispatchDedupSkipped;
  char acLastDispatchPrompt[6144];
  char acLastDispatchAttach[2048];
} test_hook_state_st;

static test_hook_state_st g_stHook;

static bool_t hook_is_dev_online(dm_in const char *pcDev, dm_io void *pvUser)
{
  (void)pvUser;
  /* P1-1 硬断言：严禁后台 DB 线程回调主线程无锁业务钩子 */
  ASSERT_TRUE(dm_in_loop());
  if (('\0' != g_stHook.acOfflineDev[0]) && (NULL != pcDev) &&
      (0 == strcmp(pcDev, g_stHook.acOfflineDev)))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t hook_is_bot_paused(dm_in int64 i64BotID, dm_out char *pcReason, dm_in size_t uCap,
                                 dm_io void *pvUser)
{
  (void)pvUser;
  /* P1-1 硬断言：严禁后台 DB 线程回调主线程无锁业务钩子 */
  ASSERT_TRUE(dm_in_loop());
  if ((g_stHook.i64PausedBotID > 0) && (i64BotID == g_stHook.i64PausedBotID))
  {
    if ((NULL != pcReason) && (uCap > 0u))
    {
      (void)snprintf(pcReason, uCap, "%s", "paused for review");
    }
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t hook_is_mgr_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)i64ProjID;
  (void)pvUser;
  /* P1-1 硬断言：严禁后台 DB 线程回调主线程无锁业务钩子 */
  ASSERT_TRUE(dm_in_loop());
  return ((g_stHook.i64ManagerBotID > 0) && (i64BotID == g_stHook.i64ManagerBotID)) ||
         ((g_stHook.i64ManagerBotID2 > 0) && (i64BotID == g_stHook.i64ManagerBotID2));
}

static void hook_on_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  (void)pvUser;
  ASSERT_TRUE(dm_in_loop());
  g_stHook.u32DispatchCbCount++;
  if (NULL != pstDisp)
  {
    g_stHook.i64LastDispatchTurnID = pstDisp->i64TurnID;
    g_stHook.i64LastDispatchConvID = pstDisp->i64ConvID;
    g_stHook.i64LastDispatchBotID = pstDisp->i64BotID;
    g_stHook.u32LastDispatchFedCount = pstDisp->u32FedCount;
    g_stHook.i64LastDispatchFirstMsgID = pstDisp->i64FirstMsgID;
    g_stHook.i64LastDispatchLastMsgID = pstDisp->i64LastMsgID;
    memcpy(g_stHook.ai64LastDispatchFedIDs, pstDisp->ai64FedMsgIDs,
           sizeof(g_stHook.ai64LastDispatchFedIDs));
    g_stHook.u32LastDispatchUniqueAttach = pstDisp->u32UniqueAttachCount;
    g_stHook.u32LastDispatchDedupSkipped = pstDisp->u32DedupSkippedCount;
    (void)snprintf(g_stHook.acLastDispatchPrompt, sizeof(g_stHook.acLastDispatchPrompt), "%s",
                   (NULL != pstDisp->pcMergedPrompt) ? pstDisp->pcMergedPrompt : "");
    (void)snprintf(g_stHook.acLastDispatchAttach, sizeof(g_stHook.acLastDispatchAttach), "%s",
                   (NULL != pstDisp->pcDedupAttachJson) ? pstDisp->pcDedupAttachJson : "");
  }
}

static int hook_push_emit(dm_in uint16 u16TopicID, dm_in const char *pcKey,
                          dm_in const char *pcJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  uint32 u32Idx = g_stHook.u32PushCount;
  (void)pcKey;
  (void)u32Len;
  (void)pvUser;
  g_stHook.u32PushCount++;
  g_stHook.u16LastPushTopic = u16TopicID;
  if (NULL != pcJson)
  {
    (void)snprintf(g_stHook.acLastPushJson, sizeof(g_stHook.acLastPushJson), "%s", pcJson);
  }
  if (u32Idx < TEST_PUSH_HIST_MAX)
  {
    g_stHook.au16PushTopic[u32Idx] = u16TopicID;
    (void)snprintf(g_stHook.aacPushJson[u32Idx], sizeof(g_stHook.aacPushJson[0]), "%s",
                   (NULL != pcJson) ? pcJson : "");
  }
  return DM_OK;
}

static int hook_sync_change(dm_in const char *pcEntityType, dm_in const char *pcUid,
                            dm_in const char *pcJsonOpt, dm_io void *pvUser)
{
  (void)pcJsonOpt;
  (void)pvUser;
  ASSERT_TRUE(dm_in_loop());
  if ((NULL != pcEntityType) && (0 == strcmp(pcEntityType, "msg")) && (NULL != pcUid))
  {
    if (g_stHook.u32SyncMsgCount < TEST_SYNC_HIST_MAX)
    {
      (void)snprintf(g_stHook.aacSyncMsgUIDs[g_stHook.u32SyncMsgCount], BF_CHAT_UID_CAP, "%s",
                     pcUid);
    }
    g_stHook.u32SyncMsgCount++;
  }
  return DM_OK;
}

static int hook_list_skills(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                            dm_out bf_slash_cmd_st *pastOut, dm_in uint32 u32Cap,
                            dm_out uint32 *pu32Count, dm_io void *pvUser)
{
  (void)i64ProjID;
  (void)i64BotID;
  (void)pvUser;
  if (u32Cap > 0u)
  {
    memset(&pastOut[0], 0, sizeof(pastOut[0]));
    pastOut[0].eLayer = BF_SLASH_L3_SKILL;
    (void)snprintf(pastOut[0].acName, sizeof(pastOut[0].acName), "%s", "code-review");
    (void)snprintf(pastOut[0].acDesc, sizeof(pastOut[0].acDesc), "%s", "Run skill code review");
    (void)snprintf(pastOut[0].acSource, sizeof(pastOut[0].acSource), "%s", "skill:code-review");
    *pu32Count = 1u;
  }
  return DM_OK;
}

/* ======================== 通用同步等待回调封装 ======================== */

typedef struct rc_wait
{
  int iPending;
  int iRc;
} rc_wait_st;

static void on_rc_cb(dm_in int iRc, dm_io void *pvUser)
{
  rc_wait_st *pstW = (rc_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending--;
}

typedef struct id_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
  char acUid[64];
} id_wait_st;

static void on_id_cb(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvUser)
{
  id_wait_st *pstW = (id_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  if (NULL != pcUid)
  {
    (void)snprintf(pstW->acUid, sizeof(pstW->acUid), "%s", pcUid);
  }
  pstW->iPending--;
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
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending--;
}

typedef struct bot_get_wait
{
  int iPending;
  int iRc;
  bf_chat_bot_st stBot;
} bot_get_wait_st;

static void on_bot_get_cb(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot, dm_io void *pvUser)
{
  bot_get_wait_st *pstW = (bot_get_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstBot)
  {
    pstW->stBot = *pstBot;
  }
  pstW->iPending--;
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
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending--;
}

typedef struct withdraw_wait
{
  int iPending;
  int iRc;
  int64 i64MsgID;
  char acBody[256];
  char acAttach[512];
} withdraw_wait_st;

static void on_withdraw_cb(dm_in int iRc, dm_in const bf_chat_withdraw_out_st *pstOut,
                           dm_io void *pvUser)
{
  withdraw_wait_st *pstW = (withdraw_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->i64MsgID = pstOut->i64MsgID;
    if (NULL != pstOut->pcBodyText)
    {
      (void)snprintf(pstW->acBody, sizeof(pstW->acBody), "%s", pstOut->pcBodyText);
    }
    if (NULL != pstOut->pcAttachmentsJson)
    {
      (void)snprintf(pstW->acAttach, sizeof(pstW->acAttach), "%s", pstOut->pcAttachmentsJson);
    }
  }
  pstW->iPending--;
}

typedef struct dispatch_wait
{
  int iPending;
  int iRc;
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  uint32 u32FedCount;
  int64 ai64FedIDs[16];
  int64 i64FirstMsgID;
  int64 i64LastMsgID;
  uint32 u32UniqueAttach;
  uint32 u32DedupSkipped;
  char acExecDev[64];
  int64 i64BindEpoch;
  char acFedJson[256];
  char acPrompt[2048];
  char acDedupJson[1024];
} dispatch_wait_st;

static void on_dispatch_cb(dm_in int iRc, dm_in const bf_chat_dispatch_out_st *pstOut,
                           dm_io void *pvUser)
{
  dispatch_wait_st *pstW = (dispatch_wait_st *)pvUser;
  uint32 u32I = 0u;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->i64TurnID = pstOut->i64TurnID;
    pstW->i64ConvID = pstOut->i64ConvID;
    pstW->i64BotID = pstOut->i64BotID;
    pstW->u32FedCount = pstOut->u32FedCount;
    for (u32I = 0u; (u32I < pstOut->u32FedCount) && (u32I < 16u); u32I++)
    {
      pstW->ai64FedIDs[u32I] = pstOut->ai64FedMsgIDs[u32I];
    }
    pstW->i64FirstMsgID = pstOut->i64FirstMsgID;
    pstW->i64LastMsgID = pstOut->i64LastMsgID;
    pstW->u32UniqueAttach = pstOut->u32UniqueAttachCount;
    pstW->u32DedupSkipped = pstOut->u32DedupSkippedCount;
    (void)snprintf(pstW->acExecDev, sizeof(pstW->acExecDev), "%s", pstOut->acExecDeviceID);
    pstW->i64BindEpoch = pstOut->i64BindEpoch;
    if (NULL != pstOut->pcFedMsgIdsJson)
    {
      (void)snprintf(pstW->acFedJson, sizeof(pstW->acFedJson), "%s", pstOut->pcFedMsgIdsJson);
    }
    if (NULL != pstOut->pcMergedPrompt)
    {
      (void)snprintf(pstW->acPrompt, sizeof(pstW->acPrompt), "%s", pstOut->pcMergedPrompt);
    }
    if (NULL != pstOut->pcDedupAttachJson)
    {
      (void)snprintf(pstW->acDedupJson, sizeof(pstW->acDedupJson), "%s", pstOut->pcDedupAttachJson);
    }
  }
  pstW->iPending--;
}

typedef struct msg_list_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  bool_t bHasMore;
  int64 ai64IDs[128];
  int64 ai64Seqs[128];
  int64 ai64ReplyTo[128];
  bf_queue_state_en aeQState[128];
  char aacKind[128][16];
  char aacBody[128][256];
  char aacCard[128][256];
  char aacThinking[128][256];
  int64 ai64ThinkingMs[128];
} msg_list_wait_st;

static void on_msg_list_cb(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs,
                           dm_in uint32 u32Count, dm_in bool_t bHasMore, dm_io void *pvUser)
{
  msg_list_wait_st *pstW = (msg_list_wait_st *)pvUser;
  uint32 u32I = 0u;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  pstW->bHasMore = bHasMore;
  for (u32I = 0u; (u32I < u32Count) && (u32I < 128u); u32I++)
  {
    pstW->ai64IDs[u32I] = pastMsgs[u32I].i64ID;
    pstW->ai64Seqs[u32I] = pastMsgs[u32I].i64ConvSeq;
    pstW->ai64ReplyTo[u32I] = pastMsgs[u32I].i64ReplyToMsgID;
    pstW->aeQState[u32I] = pastMsgs[u32I].eQueueState;
    (void)snprintf(pstW->aacKind[u32I], sizeof(pstW->aacKind[u32I]), "%s",
                   pastMsgs[u32I].acMsgKind);
    if (NULL != pastMsgs[u32I].pcBodyText)
    {
      (void)snprintf(pstW->aacBody[u32I], sizeof(pstW->aacBody[u32I]), "%s",
                     pastMsgs[u32I].pcBodyText);
    }
    if (NULL != pastMsgs[u32I].pcCardJson)
    {
      (void)snprintf(pstW->aacCard[u32I], sizeof(pstW->aacCard[u32I]), "%s",
                     pastMsgs[u32I].pcCardJson);
    }
    if (NULL != pastMsgs[u32I].pcThinkingText)
    {
      (void)snprintf(pstW->aacThinking[u32I], sizeof(pstW->aacThinking[u32I]), "%s",
                     pastMsgs[u32I].pcThinkingText);
    }
    pstW->ai64ThinkingMs[u32I] = pastMsgs[u32I].i64ThinkingMs;
  }
  pstW->iPending--;
}

typedef struct search_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  int64 i64Total;
} search_wait_st;

static void on_search_cb(dm_in int iRc, dm_in const bf_chat_search_item_st *pastItems,
                         dm_in uint32 u32Count, dm_in int64 i64Total, dm_io void *pvUser)
{
  search_wait_st *pstW = (search_wait_st *)pvUser;
  (void)pastItems;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  pstW->i64Total = i64Total;
  pstW->iPending--;
}

typedef struct mem_wait
{
  int iPending;
  int iRc;
  uint32 u32Runes;
  size_t uContentLen;
  char acHead[64];
} mem_wait_st;

static void on_mem_cb(dm_in int iRc, dm_in const bf_chat_mem_st *pstMem, dm_io void *pvUser)
{
  mem_wait_st *pstW = (mem_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstMem)
  {
    pstW->u32Runes = pstMem->u32RuneCount;
    if (NULL != pstMem->pcContent)
    {
      pstW->uContentLen = strlen(pstMem->pcContent);
      (void)snprintf(pstW->acHead, sizeof(pstW->acHead), "%s", pstMem->pcContent);
    }
  }
  pstW->iPending--;
}

typedef struct epoch_wait
{
  int iPending;
  int iRc;
  int64 i64NewEpoch;
} epoch_wait_st;

static void on_epoch_cb(dm_in int iRc, dm_in int64 i64NewEpoch, dm_io void *pvUser)
{
  epoch_wait_st *pstW = (epoch_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64NewEpoch = i64NewEpoch;
  pstW->iPending--;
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
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending--;
}

typedef struct wake_wait
{
  int iPending;
  int iRc;
  bf_chat_wake_res_st stRes;
} wake_wait_st;

static void on_wake_cb(dm_in int iRc, dm_in const bf_chat_wake_res_st *pstRes, dm_io void *pvUser)
{
  wake_wait_st *pstW = (wake_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stRes = *pstRes;
  }
  pstW->iPending--;
}

typedef struct unread_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  bf_chat_unread_item_st astItems[32];
} unread_wait_st;

static void on_unread_cb(dm_in int iRc, dm_in const bf_chat_unread_item_st *pastItems,
                         dm_in uint32 u32Count, dm_io void *pvUser)
{
  unread_wait_st *pstW = (unread_wait_st *)pvUser;
  uint32 u32I = 0u;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  for (u32I = 0u; (u32I < u32Count) && (u32I < 32u); u32I++)
  {
    pstW->astItems[u32I] = pastItems[u32I];
  }
  pstW->iPending--;
}

typedef struct sess_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  bf_chat_session_ref_st astSess[16];
} sess_wait_st;

static void on_sess_cb(dm_in int iRc, dm_in const bf_chat_session_ref_st *pastSess,
                       dm_in uint32 u32Count, dm_io void *pvUser)
{
  sess_wait_st *pstW = (sess_wait_st *)pvUser;
  uint32 u32I = 0u;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  for (u32I = 0u; (u32I < u32Count) && (u32I < 16u); u32I++)
  {
    pstW->astSess[u32I] = pastSess[u32I];
  }
  pstW->iPending--;
}

/* 辅助 DB 探查（验证 14 表存在、消息状态、steps_json） */
typedef struct db_probe
{
  int iPending;
  int64 i64MsgID;
  int64 i64TurnID;
  int iTableCount;
  char acQState[32];
  int64 i64FedTurnID;
  char acStepsJson[256];
} db_probe_st;

static int test__probe_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  db_probe_st *pstP = (db_probe_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name IN ("
                          "'chat_role','chat_group','chat_bot','chat_bot_device_binding',"
                          "'chat_conv','chat_conv_member','chat_msg','chat_turn',"
                          "'chat_unread_pending','chat_session_ref','chat_mem_global',"
                          "'chat_mem_bot','chat_legacy_map','chat_import_log');",
                          &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstP->iTableCount = dm_db_col_int(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (pstP->i64MsgID > 0)
  {
    if (DM_OK ==
        dm_db_prep(pstDb, "SELECT queue_state, fed_turn_id FROM chat_msg WHERE id=?1;", &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstP->i64MsgID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        const char *pcS = dm_db_col_text(pstStmt, 0);
        if (NULL != pcS)
        {
          (void)snprintf(pstP->acQState, sizeof(pstP->acQState), "%s", pcS);
        }
        pstP->i64FedTurnID = dm_db_col_int64(pstStmt, 1);
      }
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  if (pstP->i64TurnID > 0)
  {
    if (DM_OK == dm_db_prep(pstDb, "SELECT steps_json FROM chat_turn WHERE id=?1;", &pstStmt))
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstP->i64TurnID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        const char *pcJ = dm_db_col_text(pstStmt, 0);
        if (NULL != pcJ)
        {
          (void)snprintf(pstP->acStepsJson, sizeof(pstP->acStepsJson), "%s", pcJ);
        }
      }
      dm_db_finalize(pstStmt);
    }
  }
  return DM_OK;
}

static void test__probe_db_done(dm_in int iRc, dm_io void *pvUser)
{
  db_probe_st *pstP = (db_probe_st *)pvUser;
  (void)iRc;
  pstP->iPending--;
}

static void probe_db(int64 i64MsgID, int64 i64TurnID, db_probe_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->iPending = 1;
  pstOut->i64MsgID = i64MsgID;
  pstOut->i64TurnID = i64TurnID;
  ASSERT_EQ_INT(dm_db_submit(test__probe_db_job, test__probe_db_done, pstOut), DM_OK);
  wait_until_zero(&pstOut->iPending);
}

/* ======================== 测试用例 1：14 表迁移、CRUD、管理/默认组保护、agy turbo 掩码写
 * ======================== */

static void test_crud_and_turbo_mask(void)
{
  db_probe_st stProbe;
  bf_chat_group_st stGrp;
  id_wait_st stIdW;
  rc_wait_st stRcW;
  bot_create_wait_st stBotW;
  bot_get_wait_st stGetW;
  bf_chat_bot_create_in_st stCreateIn;
  bf_chat_bot_update_in_st stUpdIn;
  send_wait_st stSendW;
  bf_chat_msg_send_in_st stMsgIn;
  int64 i64DefGrpID = 0;
  int64 i64DevGrpID = 0;
  int64 i64AgyBotID = 0;
  int64 i64AgyConvID = 0;
  int64 i64CodexBotID = 0;

  /* 1. 验证全部 14 张独占表建表完成 */
  probe_db(0, 0, &stProbe);
  ASSERT_EQ_INT(stProbe.iTableCount, 14);

  /* 2. 分组 CRUD：默认组保护 & 重名冲突 & 删除组后 Bot 归 0 */
  memset(&stGrp, 0, sizeof(stGrp));
  stGrp.i64ProjID = 1;
  (void)snprintf(stGrp.acName, sizeof(stGrp.acName), "%s", "\xE9\xBB\x98\xE8\xAE\xA4");
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_group_upsert(&stGrp, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64DefGrpID = stIdW.i64ID;

  /* 同项目重名返回 DM_EXISTS */
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_group_upsert(&stGrp, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_EXISTS);

  /* 删「默认」分组返 BF_CHAT_E_DEFAULT_GROUP(-207008) */
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_group_delete(i64DefGrpID, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, BF_CHAT_E_DEFAULT_GROUP);

  /* 创建「研发组」 */
  (void)snprintf(stGrp.acName, sizeof(stGrp.acName), "%s", "DevGroup");
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_group_upsert(&stGrp, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64DevGrpID = stIdW.i64ID;

  /* 3. 创建 agy Bot 并设 perm_mode="turbo"（BF-268） */
  memset(&stCreateIn, 0, sizeof(stCreateIn));
  stCreateIn.i64ProjID = 1;
  stCreateIn.pcName = "AgyBot";
  stCreateIn.i64GroupID = i64DevGrpID;
  stCreateIn.pcVendor = "agy";
  stCreateIn.pcPermMode = "turbo";
  stCreateIn.bHandoffSummary = DM_TRUE;
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  ASSERT_EQ_INT(stBotW.iRc, DM_OK);
  i64AgyBotID = stBotW.stOut.i64BotID;
  i64AgyConvID = stBotW.stOut.i64DmConvID;
  ASSERT_EQ_INT(stBotW.stOut.i64BindEpoch, 1);

  /* 管理 Bot 保护：禁止隐藏或删除 */
  g_stHook.i64ManagerBotID = i64AgyBotID;
  memset(&stUpdIn, 0, sizeof(stUpdIn));
  stUpdIn.i64BotID = i64AgyBotID;
  stUpdIn.u32BotMask = BF_BOT_UPD_HIDDEN;
  stUpdIn.bHidden = DM_TRUE;
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_update(&stUpdIn, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, BF_CHAT_E_MANAGER_PROTECTED);

  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_delete(i64AgyBotID, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, BF_CHAT_E_MANAGER_PROTECTED);
  g_stHook.i64ManagerBotID = 0;

  /* 删「研发组」后 AgyBot 自动归 group_id=0 */
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_group_delete(i64DevGrpID, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  /* 仅改名称绝不覆盖 perm_mode="turbo"（BF-268） */
  memset(&stUpdIn, 0, sizeof(stUpdIn));
  stUpdIn.i64BotID = i64AgyBotID;
  stUpdIn.u32BotMask = BF_BOT_UPD_NAME;
  stUpdIn.pcName = "AgyFast";
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_update(&stUpdIn, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_OK);
  ASSERT_EQ_INT(stGetW.stBot.i64GroupID, 0);
  ASSERT_EQ_STR(stGetW.stBot.acName, "AgyFast");
  ASSERT_EQ_STR(stGetW.stBot.acPermMode, "turbo");
  ASSERT_TRUE(stGetW.stBot.bSkipPerms);

  /* 发消息后 perm_mode 依然精确保持 "turbo" */
  memset(&stMsgIn, 0, sizeof(stMsgIn));
  stMsgIn.i64ConvID = i64AgyConvID;
  stMsgIn.pcBodyText = "hi turbo";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  if (stSendW.stOut.i64TurnID > 0)
  {
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, i64AgyConvID, i64AgyBotID, "ok",
                                      "{}", "done", on_id_cb, &stIdW),
                  DM_OK);
    wait_until_zero(&stIdW.iPending);
  }
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_get(i64AgyBotID, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_STR(stGetW.stBot.acPermMode, "turbo");
  ASSERT_TRUE(stGetW.stBot.bSkipPerms);

  /* 不兼容权限档位：claude + turbo 精确返 DM_INVALID(-100001) */
  memset(&stUpdIn, 0, sizeof(stUpdIn));
  stUpdIn.i64BotID = i64AgyBotID;
  stUpdIn.stBindPatch.u32Mask = BF_BIND_MASK_VENDOR | BF_BIND_MASK_PERM_MODE;
  (void)snprintf(stUpdIn.stBindPatch.acVendor, sizeof(stUpdIn.stBindPatch.acVendor), "claude");
  (void)snprintf(stUpdIn.stBindPatch.acPermMode, sizeof(stUpdIn.stBindPatch.acPermMode), "turbo");
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_update(&stUpdIn, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_INVALID);

  /* Codex 自定义模型 ID + service_tier="fast" + 切出 codex 自动清空 service_tier */
  memset(&stCreateIn, 0, sizeof(stCreateIn));
  stCreateIn.i64ProjID = 1;
  stCreateIn.pcName = "CodexBot";
  stCreateIn.pcVendor = "codex";
  stCreateIn.pcModel = "my-custom-codex-v9";
  stCreateIn.pcEffort = "high";
  stCreateIn.pcServiceTier = "fast";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  ASSERT_EQ_INT(stBotW.iRc, DM_OK);
  i64CodexBotID = stBotW.stOut.i64BotID;

  /* 仅改名不覆写 service_tier 与自定义模型 */
  memset(&stUpdIn, 0, sizeof(stUpdIn));
  stUpdIn.i64BotID = i64CodexBotID;
  stUpdIn.u32BotMask = BF_BOT_UPD_NAME;
  stUpdIn.pcName = "CodexV9";
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_update(&stUpdIn, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_OK);
  ASSERT_EQ_STR(stGetW.stBot.acModel, "my-custom-codex-v9");
  ASSERT_EQ_STR(stGetW.stBot.acServiceTier, "fast");

  /* 非法 service_tier 返 DM_INVALID */
  memset(&stUpdIn, 0, sizeof(stUpdIn));
  stUpdIn.i64BotID = i64CodexBotID;
  stUpdIn.stBindPatch.u32Mask = BF_BIND_MASK_SERVICE_TIER;
  (void)snprintf(stUpdIn.stBindPatch.acServiceTier, sizeof(stUpdIn.stBindPatch.acServiceTier),
                 "turbo");
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_update(&stUpdIn, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_INVALID);

  /* 切出 codex 到 claude 自动清空 service_tier */
  memset(&stUpdIn, 0, sizeof(stUpdIn));
  stUpdIn.i64BotID = i64CodexBotID;
  stUpdIn.stBindPatch.u32Mask = BF_BIND_MASK_VENDOR;
  (void)snprintf(stUpdIn.stBindPatch.acVendor, sizeof(stUpdIn.stBindPatch.acVendor), "claude");
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_update(&stUpdIn, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_OK);
  ASSERT_EQ_STR(stGetW.stBot.acServiceTier, "");

  /* BF-609 L3 回归：OpenCode effort="default" 创建/更新均放行并持久化，非法值仍返 DM_INVALID */
  {
    int64 i64OcBotID = 0;
    memset(&stCreateIn, 0, sizeof(stCreateIn));
    stCreateIn.i64ProjID = 1;
    stCreateIn.pcName = "OpenCodeDefaultEffort";
    stCreateIn.pcVendor = "opencode";
    stCreateIn.pcModel = "opencode/big-pickle";
    stCreateIn.pcEffort = "default";
    memset(&stBotW, 0, sizeof(stBotW));
    stBotW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_OK);
    wait_until_zero(&stBotW.iPending);
    ASSERT_EQ_INT(stBotW.iRc, DM_OK);
    i64OcBotID = stBotW.stOut.i64BotID;

    memset(&stUpdIn, 0, sizeof(stUpdIn));
    stUpdIn.i64BotID = i64OcBotID;
    stUpdIn.stBindPatch.u32Mask = BF_BIND_MASK_EFFORT;
    (void)snprintf(stUpdIn.stBindPatch.acEffort, sizeof(stUpdIn.stBindPatch.acEffort), "default");
    memset(&stGetW, 0, sizeof(stGetW));
    stGetW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_update(&stUpdIn, on_bot_get_cb, &stGetW), DM_OK);
    wait_until_zero(&stGetW.iPending);
    ASSERT_EQ_INT(stGetW.iRc, DM_OK);
    ASSERT_EQ_STR(stGetW.stBot.acEffort, "default");

    (void)snprintf(stUpdIn.stBindPatch.acEffort, sizeof(stUpdIn.stBindPatch.acEffort), "bogus");
    memset(&stGetW, 0, sizeof(stGetW));
    stGetW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_update(&stUpdIn, on_bot_get_cb, &stGetW), DM_OK);
    wait_until_zero(&stGetW.iPending);
    ASSERT_EQ_INT(stGetW.iRc, DM_INVALID);

    stCreateIn.pcName = "OpenCodeBogusEffort";
    stCreateIn.pcEffort = "bogus";
    memset(&stBotW, 0, sizeof(stBotW));
    ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_INVALID);
  }

  printf("  [PASS] test_crud_and_turbo_mask\n");
}

/* ======================== 测试用例 2：4,000 中文码点红线与 MCP 权限 ======================== */

static void test_memory_4000_runes(void)
{
  char acZh4000[4000u * 3u + 1u];
  char acZh4001[4001u * 3u + 1u];
  char acWithNul[8] = {'a', 'b', '\0', 'c', 'd', 0, 0, 0};
  const char acBadUtf8[4] = {(char)0xFF, (char)0xFE, 'a', '\0'};
  uint32 u32I = 0u;
  mem_wait_st stMemW;

  for (u32I = 0u; u32I < 4000u; u32I++)
  {
    /* UTF-8 '中' = E4 B8 AD */
    acZh4000[u32I * 3u + 0u] = (char)0xE4;
    acZh4000[u32I * 3u + 1u] = (char)0xB8;
    acZh4000[u32I * 3u + 2u] = (char)0xAD;
  }
  acZh4000[4000u * 3u] = '\0';
  memcpy(acZh4001, acZh4000, 4000u * 3u);
  acZh4001[4000u * 3u + 0u] = (char)0xE4;
  acZh4001[4000u * 3u + 1u] = (char)0xB8;
  acZh4001[4000u * 3u + 2u] = (char)0xAD;
  acZh4001[4001u * 3u] = '\0';

  /* 4,000 个中文字符（12,000 字节）保存成功 */
  memset(&stMemW, 0, sizeof(stMemW));
  stMemW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_mem_set("bot", 1, acZh4000, 4000u * 3u, DM_FALSE, 1, 1, on_mem_cb, &stMemW),
                DM_OK);
  wait_until_zero(&stMemW.iPending);
  ASSERT_EQ_INT(stMemW.iRc, DM_OK);
  ASSERT_EQ_INT(stMemW.u32Runes, 4000);
  ASSERT_EQ_INT(stMemW.uContentLen, 12000);

  /* 读回核对 */
  memset(&stMemW, 0, sizeof(stMemW));
  stMemW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_mem_get("bot", 1, on_mem_cb, &stMemW), DM_OK);
  wait_until_zero(&stMemW.iPending);
  ASSERT_EQ_INT(stMemW.iRc, DM_OK);
  ASSERT_EQ_INT(stMemW.u32Runes, 4000);

  /* 4,001 个中文字符返 BF_CHAT_E_MEM_TOO_LONG(-207001) */
  ASSERT_EQ_INT(bf_chat_mem_set("bot", 1, acZh4001, 4001u * 3u, DM_FALSE, 1, 1, on_mem_cb, &stMemW),
                BF_CHAT_E_MEM_TOO_LONG);

  /* 含 NUL 与非法 UTF-8 返 DM_INVALID(-100001) */
  ASSERT_EQ_INT(bf_chat_mem_set("bot", 1, acWithNul, 5u, DM_FALSE, 1, 1, on_mem_cb, &stMemW),
                DM_INVALID);
  ASSERT_EQ_INT(bf_chat_mem_set("bot", 1, acBadUtf8, 3u, DM_FALSE, 1, 1, on_mem_cb, &stMemW),
                DM_INVALID);

  /* 普通 Bot 经 MCP 写 global 记忆拒返 BF_MCP_E_FORBIDDEN(-204003) */
  g_stHook.i64ManagerBotID = 1;
  ASSERT_EQ_INT(bf_chat_mem_set("global", 0, "global rule", 11u, DM_TRUE, 1, 2, on_mem_cb, &stMemW),
                BF_MCP_E_FORBIDDEN);

  /* 管理 Bot 写 global 记忆放行 */
  memset(&stMemW, 0, sizeof(stMemW));
  stMemW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_mem_set("global", 0, "global rule", 11u, DM_TRUE, 1, 1, on_mem_cb, &stMemW),
                DM_OK);
  wait_until_zero(&stMemW.iPending);
  ASSERT_EQ_INT(stMemW.iRc, DM_OK);
  g_stHook.i64ManagerBotID = 0;

  printf("  [PASS] test_memory_4000_runes\n");
}

/* ======================== 测试用例 3：群解散保护、幂等防重与 20 条连续 conv_seq
 * ======================== */

static void test_dissolve_dedup_and_seq(void)
{
  bf_chat_conv_create_in_st stConvIn;
  int64 ai64Members[2] = {1, 2};
  int64 ai64Same[2] = {1, 1};
  id_wait_st stIdW;
  rc_wait_st stRcW;
  send_wait_st stSendW;
  send_wait_st astBatch[20];
  dispatch_wait_st stDispW;
  msg_list_wait_st stHistW;
  bf_chat_msg_send_in_st stMsgIn;
  int64 i64GroupConvID = 0;
  int64 i64FirstMsgID = 0;
  int64 i64FirstSeq = 0;
  int iPending = 0;
  uint32 u32I = 0u;

  /* BF-571: dm_bot 禁止同 Bot 自聊（DM_INVALID），合法双 Bot 支持创建与 direct/dm 规范化幂等复用 */
  memset(&stConvIn, 0, sizeof(stConvIn));
  stConvIn.i64ProjID = 1;
  stConvIn.pcKind = "dm_bot";
  stConvIn.pi64MemberBotIDs = ai64Same;
  stConvIn.u32MemberCount = 2u;
  ASSERT_EQ_INT(bf_chat_conv_create(&stConvIn, on_id_cb, &stIdW), DM_INVALID);

  {
    int64 i64Dm1 = 0;
    stConvIn.pi64MemberBotIDs = ai64Members;
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_create(&stConvIn, on_id_cb, &stIdW), DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);
    i64Dm1 = stIdW.i64ID;
    ASSERT_TRUE(i64Dm1 > 0);

    stConvIn.pcKind = "direct";
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_create(&stConvIn, on_id_cb, &stIdW), DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);
    ASSERT_EQ_INT(stIdW.i64ID, i64Dm1);

    stConvIn.pcKind = "dm";
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_create(&stConvIn, on_id_cb, &stIdW), DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);
    ASSERT_EQ_INT(stIdW.i64ID, i64Dm1);
  }

  /* 创建群聊，验证 client_msg_id 幂等 + 20 条并发连续 conv_seq */
  memset(&stConvIn, 0, sizeof(stConvIn));
  stConvIn.i64ProjID = 1;
  stConvIn.pcKind = "named_group";
  stConvIn.pcTitle = "ArchReview";
  stConvIn.pi64MemberBotIDs = ai64Members;
  stConvIn.u32MemberCount = 2u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stConvIn, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64GroupConvID = stIdW.i64ID;

  /* 空文本且无附件拒返 DM_INVALID */
  memset(&stMsgIn, 0, sizeof(stMsgIn));
  stMsgIn.i64ConvID = i64GroupConvID;
  stMsgIn.pcBodyText = "   \t\n ";
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_INVALID);

  /* client_msg_id 连续发 3 次：1 次落库 + 2 次 dedup_hit */
  stMsgIn.pcClientMsgID = "uuid-dedup-01";
  stMsgIn.pcBodyText = "hello dedup";
  for (u32I = 0u; u32I < 3u; u32I++)
  {
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    ASSERT_EQ_INT(stSendW.iRc, DM_OK);
    if (0u == u32I)
    {
      ASSERT_TRUE(!stSendW.stOut.bDedupHit);
      i64FirstMsgID = stSendW.stOut.i64MsgID;
      i64FirstSeq = stSendW.stOut.i64ConvSeq;
    }
    else
    {
      ASSERT_TRUE(stSendW.stOut.bDedupHit);
      ASSERT_EQ_INT(stSendW.stOut.i64MsgID, i64FirstMsgID);
      ASSERT_EQ_INT(stSendW.stOut.i64ConvSeq, i64FirstSeq);
    }
  }

  /* 并发提交 20 条消息，校验严格连续递增 conv_seq */
  memset(astBatch, 0, sizeof(astBatch));
  for (u32I = 0u; u32I < 20u; u32I++)
  {
    char acCid[32];
    char acBody[32];
    (void)snprintf(acCid, sizeof(acCid), "batch-%u", u32I);
    (void)snprintf(acBody, sizeof(acBody), "msg-%u", u32I);
    memset(&stMsgIn, 0, sizeof(stMsgIn));
    stMsgIn.i64ConvID = i64GroupConvID;
    stMsgIn.pcClientMsgID = acCid;
    stMsgIn.pcBodyText = acBody;
    astBatch[u32I].iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &astBatch[u32I]), DM_OK);
  }
  do
  {
    iPending = 0;
    for (u32I = 0u; u32I < 20u; u32I++)
    {
      iPending += astBatch[u32I].iPending;
    }
    if (iPending > 0)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
  } while (iPending > 0);
  for (u32I = 0u; u32I < 20u; u32I++)
  {
    ASSERT_EQ_INT(astBatch[u32I].iRc, DM_OK);
    ASSERT_EQ_INT(astBatch[u32I].stOut.i64ConvSeq, i64FirstSeq + 1 + (int64)u32I);
  }

  /* 解散群聊：发消息与 continue 返 BF_CHAT_E_DISSOLVED(-207002)，历史仍可读 */
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_dissolve(i64GroupConvID, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  memset(&stMsgIn, 0, sizeof(stMsgIn));
  stMsgIn.i64ConvID = i64GroupConvID;
  stMsgIn.pcBodyText = "after dissolve";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, BF_CHAT_E_DISSOLVED);

  memset(&stDispW, 0, sizeof(stDispW));
  stDispW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_continue(i64GroupConvID, 1, on_dispatch_cb, &stDispW), DM_OK);
  wait_until_zero(&stDispW.iPending);
  ASSERT_EQ_INT(stDispW.iRc, BF_CHAT_E_DISSOLVED);

  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history(i64GroupConvID, 0, 50, on_msg_list_cb, &stHistW), DM_OK);
  wait_until_zero(&stHistW.iPending);
  ASSERT_EQ_INT(stHistW.iRc, DM_OK);
  ASSERT_EQ_INT(stHistW.u32Count, 21);
  ASSERT_EQ_INT(stHistW.ai64Seqs[0], 1);
  ASSERT_EQ_INT(stHistW.ai64Seqs[20], 21);

  printf("  [PASS] test_dissolve_dedup_and_seq\n");
}

/* ======================== 测试用例 4：100 次并发撤回 vs 领队竞态压测（BF-263）
 * ======================== */

static void test_100x_withdraw_vs_dispatch_race(void)
{
  bf_chat_bot_create_in_st stCreateIn;
  bot_create_wait_st stBotW;
  send_wait_st stSendW;
  withdraw_wait_st stWdW;
  dispatch_wait_st stDispW;
  id_wait_st stIdW;
  search_wait_st stSearchW;
  bf_chat_msg_send_in_st stMsgIn;
  db_probe_st stProbe;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;
  uint32 u32Round = 0u;
  uint32 u32WithdrawWins = 0u;
  uint32 u32DispatchWins = 0u;

  memset(&stCreateIn, 0, sizeof(stCreateIn));
  stCreateIn.i64ProjID = 1;
  stCreateIn.pcName = "RaceBot";
  stCreateIn.pcVendor = "agy";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  ASSERT_EQ_INT(stBotW.iRc, DM_OK);
  i64BotID = stBotW.stOut.i64BotID;
  i64ConvID = stBotW.stOut.i64DmConvID;

  for (u32Round = 0u; u32Round < 100u; u32Round++)
  {
    char acBody[64];
    int64 i64QueuedMsgID = 0;

    (void)snprintf(acBody, sizeof(acBody), "race_unique_token_%03u_end", u32Round);
    memset(&stMsgIn, 0, sizeof(stMsgIn));
    stMsgIn.i64ConvID = i64ConvID;
    stMsgIn.i64TargetBotID = i64BotID;
    stMsgIn.pcBodyText = acBody;
    stMsgIn.pcAttachmentsJson =
        "[{\"attach_id\":\"a1\",\"sha256\":\"1111\",\"name\":\"f.txt\",\"size_bytes\":10}]";
    (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "local");

    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    g_stHook.acOfflineDev[0] = '\0';
    ASSERT_EQ_INT(stSendW.iRc, DM_OK);
    ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
    i64QueuedMsgID = stSendW.stOut.i64MsgID;

    /* 同一事件循环周期并发提交撤回与领队（交替顺序覆盖双路径） */
    memset(&stWdW, 0, sizeof(stWdW));
    memset(&stDispW, 0, sizeof(stDispW));
    stWdW.iPending = 1;
    stDispW.iPending = 1;
    if (0u == (u32Round % 2u))
    {
      ASSERT_EQ_INT(bf_chat_msg_withdraw(i64ConvID, i64QueuedMsgID, on_withdraw_cb, &stWdW), DM_OK);
      ASSERT_EQ_INT(bf_chat_dispatch_queued(i64ConvID, i64BotID, "human", on_dispatch_cb, &stDispW),
                    DM_OK);
    }
    else
    {
      ASSERT_EQ_INT(bf_chat_dispatch_queued(i64ConvID, i64BotID, "human", on_dispatch_cb, &stDispW),
                    DM_OK);
      ASSERT_EQ_INT(bf_chat_msg_withdraw(i64ConvID, i64QueuedMsgID, on_withdraw_cb, &stWdW), DM_OK);
    }
    while ((stWdW.iPending > 0) || (stDispW.iPending > 0))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }

    probe_db(i64QueuedMsgID, 0, &stProbe);
    if (DM_OK == stWdW.iRc)
    {
      /* 撤回赢：原文与附件完整回填，领队 0 消费，库内精确 WITHDRAWN */
      u32WithdrawWins++;
      ASSERT_EQ_STR(stWdW.acBody, acBody);
      ASSERT_TRUE(NULL != strstr(stWdW.acAttach, "f.txt"));
      ASSERT_EQ_INT(stDispW.iRc, DM_OK);
      ASSERT_EQ_INT(stDispW.u32FedCount, 0);
      ASSERT_EQ_STR(stProbe.acQState, "WITHDRAWN");
      ASSERT_EQ_INT(stProbe.i64FedTurnID, 0);

      /* 重复撤回精确返 DM_NOT_FOUND(-100003) */
      memset(&stWdW, 0, sizeof(stWdW));
      stWdW.iPending = 1;
      ASSERT_EQ_INT(bf_chat_msg_withdraw(i64ConvID, i64QueuedMsgID, on_withdraw_cb, &stWdW), DM_OK);
      wait_until_zero(&stWdW.iPending);
      ASSERT_EQ_INT(stWdW.iRc, DM_NOT_FOUND);
    }
    else
    {
      /* 领队赢：撤回精确返 BF_CHAT_E_ALREADY_DISPATCHED(-207011)，领队消费该消息 */
      u32DispatchWins++;
      ASSERT_EQ_INT(stWdW.iRc, BF_CHAT_E_ALREADY_DISPATCHED);
      ASSERT_EQ_INT(stDispW.iRc, DM_OK);
      ASSERT_EQ_INT(stDispW.u32FedCount, 1);
      ASSERT_EQ_INT(stDispW.ai64FedIDs[0], i64QueuedMsgID);
      ASSERT_EQ_STR(stProbe.acQState, "DISPATCHED");
      ASSERT_EQ_INT(stProbe.i64FedTurnID, stDispW.i64TurnID);

      /* 结束本轮以供下一轮测试 */
      memset(&stIdW, 0, sizeof(stIdW));
      stIdW.iPending = 1;
      ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64ConvID, i64BotID, "", "{}", "done",
                                        on_id_cb, &stIdW),
                    DM_OK);
      wait_until_zero(&stIdW.iPending);
      ASSERT_EQ_INT(stIdW.iRc, DM_OK);
    }
  }

  ASSERT_EQ_INT(u32WithdrawWins + u32DispatchWins, 100);
  ASSERT_EQ_INT(u32WithdrawWins, 50);
  ASSERT_EQ_INT(u32DispatchWins, 50);

  /* 搜索必须严格排除 WITHDRAWN 消息（偶轮次 0 被撤回，奇轮次 1 已派发） */
  memset(&stSearchW, 0, sizeof(stSearchW));
  stSearchW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_search(1, i64ConvID, "race_unique_token_000_end", 20, 0, on_search_cb,
                                   &stSearchW),
                DM_OK);
  wait_until_zero(&stSearchW.iPending);
  ASSERT_EQ_INT(stSearchW.iRc, DM_OK);
  ASSERT_EQ_INT(stSearchW.i64Total, 0);

  memset(&stSearchW, 0, sizeof(stSearchW));
  stSearchW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_search(1, i64ConvID, "race_unique_token_001_end", 20, 0, on_search_cb,
                                   &stSearchW),
                DM_OK);
  wait_until_zero(&stSearchW.iPending);
  ASSERT_EQ_INT(stSearchW.iRc, DM_OK);
  ASSERT_EQ_INT(stSearchW.i64Total, 1);

  /* 单会话排队上限校验 BF_CHAT_E_QUEUE_FULL(-207012) */
  bf_biz_chat_set_queue_limit(2u);
  (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "local");
  memset(&stMsgIn, 0, sizeof(stMsgIn));
  stMsgIn.i64ConvID = i64ConvID;
  stMsgIn.i64TargetBotID = i64BotID;
  stMsgIn.pcBodyText = "q1";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);

  stMsgIn.pcBodyText = "q2";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);

  stMsgIn.pcBodyText = "q3_overflow";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, BF_CHAT_E_QUEUE_FULL);
  g_stHook.acOfflineDev[0] = '\0';
  bf_biz_chat_set_queue_limit(BF_CHAT_DEFAULT_QUEUE_MAX);

  printf("  [PASS] test_100x_withdraw_vs_dispatch_race (withdraw=%u, dispatch=%u)\n",
         u32WithdrawWins, u32DispatchWins);
}

/* ======================== 测试用例 5：N>=2 合并去重与离线不切机续跑 ======================== */

static void test_merge_dedup_and_offline_no_autoswitch(void)
{
  bf_chat_bot_create_in_st stCreateIn;
  bot_create_wait_st stBotW;
  send_wait_st stSendW;
  msg_list_wait_st stListW;
  dispatch_wait_st stDispW;
  id_wait_st stIdW;
  epoch_wait_st stEpW;
  bf_chat_msg_send_in_st stMsgIn;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;
  int64 i64M1 = 0;
  int64 i64M2 = 0;
  int64 i64M3 = 0;
  int64 i64T1 = 0;
  char acExecDev[64] = "";
  int64 i64Epoch = 0;

  memset(&stCreateIn, 0, sizeof(stCreateIn));
  stCreateIn.i64ProjID = 1;
  stCreateIn.pcName = "MergeBot";
  stCreateIn.pcVendor = "claude";
  stCreateIn.pcExecDeviceID = "dev_win11";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  i64BotID = stBotW.stOut.i64BotID;
  i64ConvID = stBotW.stOut.i64DmConvID;

  /* 1. 先发起 T1 让 Bot 进入忙碌 */
  memset(&stMsgIn, 0, sizeof(stMsgIn));
  stMsgIn.i64ConvID = i64ConvID;
  stMsgIn.pcBodyText = "initial turn";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_DISPATCHED);
  i64T1 = stSendW.stOut.i64TurnID;

  /* 2. T1 运行期间依次发 M1(附件 A), M2(同 SHA-256 附件 A2 + reply_to M1), M3 */
  memset(&stMsgIn, 0, sizeof(stMsgIn));
  stMsgIn.i64ConvID = i64ConvID;
  stMsgIn.pcBodyText = "first supplement";
  stMsgIn.pcAttachmentsJson =
      "[{\"attach_id\":\"att1\",\"sha256\":"
      "\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
      "\"name\":\"spec.png\",\"mime\":\"image/png\",\"size_bytes\":1024}]";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
  i64M1 = stSendW.stOut.i64MsgID;

  stMsgIn.pcBodyText = "second supplement";
  stMsgIn.i64ReplyToMsgID = i64M1;
  stMsgIn.pcAttachmentsJson =
      "[{\"attach_id\":\"att2\",\"sha256\":"
      "\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
      "\"name\":\"spec_copy.png\",\"mime\":\"image/png\","
      "\"size_bytes\":1024}]";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  i64M2 = stSendW.stOut.i64MsgID;

  stMsgIn.pcBodyText = "third supplement";
  stMsgIn.i64ReplyToMsgID = 0;
  stMsgIn.pcAttachmentsJson = "[]";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  i64M3 = stSendW.stOut.i64MsgID;

  /* 查 history 确认 3 条 queued 消息均已落库 */
  memset(&stListW, 0, sizeof(stListW));
  stListW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history(i64ConvID, 0, 20u, on_msg_list_cb, &stListW), DM_OK);
  wait_until_zero(&stListW.iPending);
  ASSERT_TRUE(stListW.u32Count >= 3u);
  ASSERT_EQ_INT(stListW.ai64IDs[stListW.u32Count - 3u], i64M1);
  ASSERT_EQ_INT(stListW.ai64IDs[stListW.u32Count - 2u], i64M2);
  ASSERT_EQ_INT(stListW.ai64IDs[stListW.u32Count - 1u], i64M3);

  /* BF-475: 结束 T1(done) 后自动领队合并成 1 轮 T2（校验全部合并与附件去重断言） */
  {
    uint32 u32DispBefore = g_stHook.u32DispatchCbCount;
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(
        bf_chat_turn_finish(i64T1, i64ConvID, i64BotID, "done T1", "{}", "done", on_id_cb, &stIdW),
        DM_OK);
    wait_until_zero(&stIdW.iPending);
    for (int iW = 0; (iW < 50) && (g_stHook.u32DispatchCbCount == u32DispBefore); iW++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
    ASSERT_EQ_INT(g_stHook.u32LastDispatchFedCount, 3);
    ASSERT_EQ_INT(g_stHook.i64LastDispatchFirstMsgID, i64M1);
    ASSERT_EQ_INT(g_stHook.i64LastDispatchLastMsgID, i64M3);
    ASSERT_EQ_INT(g_stHook.u32LastDispatchUniqueAttach, 1);
    ASSERT_EQ_INT(g_stHook.u32LastDispatchDedupSkipped, 1);
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "[1]"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "[2]"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "[3]"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "spec.png"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt,
                               "[\xE5\x90\x8C\xE5\x89\x8D\xE9\x99\x84\xE4\xBB\xB6#1: "
                               "spec_copy.png]"));
    stDispW.i64TurnID = g_stHook.i64LastDispatchTurnID;
  }

  /* T2 结束写 AI 回复，验证 reply_to_msg_id == M1 且 card_json 含 count:3 */
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64ConvID, i64BotID, "merged reply", "{}",
                                    "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);

  memset(&stListW, 0, sizeof(stListW));
  stListW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history(i64ConvID, 0, 50, on_msg_list_cb, &stListW), DM_OK);
  wait_until_zero(&stListW.iPending);
  ASSERT_TRUE(stListW.u32Count > 0u);
  ASSERT_EQ_INT(stListW.ai64ReplyTo[stListW.u32Count - 1u], i64M1);
  ASSERT_TRUE(NULL != strstr(stListW.aacCard[stListW.u32Count - 1u], "\"count\":3"));

  /* 3. 绑定电脑 dev_win11 离线：绝不自动切机，消息入 QUEUED 且 exec_device_offline=true */
  (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "dev_win11");
  memset(&stMsgIn, 0, sizeof(stMsgIn));
  stMsgIn.i64ConvID = i64ConvID;
  stMsgIn.pcBodyText = "offline msg 1";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_TRUE(stSendW.stOut.bExecDeviceOffline);

  stMsgIn.pcBodyText = "offline msg 2";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_TRUE(stSendW.stOut.bExecDeviceOffline);

  /* 验证未自动切机，exec_device_id 仍为 dev_win11、bind_epoch 仍为 1 */
  ASSERT_EQ_INT(
      bf_chat_bot_get_exec_info(i64BotID, acExecDev, sizeof(acExecDev), &i64Epoch, NULL, 0u),
      DM_OK);
  ASSERT_EQ_STR(acExecDev, "dev_win11");
  ASSERT_EQ_INT(i64Epoch, 1);

  /* continue 在离线时精确返 BF_CHAT_E_EXEC_OFFLINE(-207003) */
  memset(&stDispW, 0, sizeof(stDispW));
  stDispW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_continue(i64ConvID, i64BotID, on_dispatch_cb, &stDispW), DM_OK);
  wait_until_zero(&stDispW.iPending);
  ASSERT_EQ_INT(stDispW.iRc, BF_CHAT_E_EXEC_OFFLINE);

  /* 过期 epoch 切机返 BF_CLUSTER_E_STALE_EPOCH(-209004) */
  memset(&stEpW, 0, sizeof(stEpW));
  stEpW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_commit_exec_switch(i64BotID, "dev_mac", 99, on_epoch_cb, &stEpW),
                DM_OK);
  wait_until_zero(&stEpW.iPending);
  ASSERT_EQ_INT(stEpW.iRc, BF_CLUSTER_E_STALE_EPOCH);

  /* 正确 epoch 切机到在线电脑 dev_mac，然后合并续跑 2 条积压排队消息 */
  memset(&stEpW, 0, sizeof(stEpW));
  stEpW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_commit_exec_switch(i64BotID, "dev_mac", 1, on_epoch_cb, &stEpW), DM_OK);
  wait_until_zero(&stEpW.iPending);
  ASSERT_EQ_INT(stEpW.iRc, DM_OK);
  ASSERT_EQ_INT(stEpW.i64NewEpoch, 2);

  memset(&stDispW, 0, sizeof(stDispW));
  stDispW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_wake_dispatch_queued(i64ConvID, i64BotID, on_dispatch_cb, &stDispW), DM_OK);
  wait_until_zero(&stDispW.iPending);
  ASSERT_EQ_INT(stDispW.iRc, DM_OK);
  ASSERT_EQ_INT(stDispW.u32FedCount, 2);
  ASSERT_EQ_STR(stDispW.acExecDev, "dev_mac");
  ASSERT_EQ_INT(stDispW.i64BindEpoch, 2);

  g_stHook.acOfflineDev[0] = '\0';
  printf("  [PASS] test_merge_dedup_and_offline_no_autoswitch\n");
}

/* ======================== 测试用例 6：三层 /、/compact 降级、cap_audio、遥测与多 Bot 防乒乓
 * ======================== */

static void test_adv_and_multibot_pingpong(void)
{
  bf_chat_bot_create_in_st stCreateIn;
  bot_create_wait_st stBotW;
  bf_slash_cmd_st astAcp[2];
  bf_slash_cmd_st astOut[32];
  uint32 u32CmdCnt = 0u;
  slash_wait_st stSlashW;
  rc_wait_st stRcW;
  sess_wait_st stSessW;
  bf_chat_session_ref_st stSessIn;
  bf_chat_audio_in_st stAudioIn;
  bf_chat_audio_res_st stAudioRes;
  bf_chat_usage_ev_st stUsageEv;
  bf_chat_metric_out_st stMetricOut;
  bf_chat_compaction_ev_st stCompEv;
  bf_chat_notice_ev_st stNoticeEv;
  id_wait_st stIdW;
  msg_list_wait_st stHistW;
  bot_get_wait_st stGetW;
  bf_chat_conv_create_in_st stConvIn;
  bf_chat_wake_req_st stWakeReq;
  wake_wait_st stWakeW;
  unread_wait_st stUnrW;
  db_probe_st stProbe;
  int64 i64BotA = 0;
  int64 i64BotB = 0;
  int64 i64BotC = 0;
  int64 i64ConvA = 0;
  int64 i64GroupConv = 0;
  int64 i64DmBotConv = 0;
  int64 ai64GrpMembers[3];
  int64 ai64DmMembers[2];

  /* 创建 3 个 Bot：BotA / BotB / BotC */
  memset(&stCreateIn, 0, sizeof(stCreateIn));
  stCreateIn.i64ProjID = 2;
  stCreateIn.pcName = "BotA";
  stCreateIn.pcVendor = "agy";
  stCreateIn.pcPermMode = "turbo";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  i64BotA = stBotW.stOut.i64BotID;
  i64ConvA = stBotW.stOut.i64DmConvID;

  stCreateIn.pcName = "BotB";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  i64BotB = stBotW.stOut.i64BotID;

  stCreateIn.pcName = "BotC";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  i64BotC = stBotW.stOut.i64BotID;

  /* 1. 三层 / 命令列表与 /compact 降级 */
  memset(astAcp, 0, sizeof(astAcp));
  (void)snprintf(astAcp[0].acName, sizeof(astAcp[0].acName), "doctor");
  (void)snprintf(astAcp[0].acSource, sizeof(astAcp[0].acSource), "agy");
  ASSERT_EQ_INT(bf_chat_slash_update_acp(i64BotA, "sess_1", astAcp, 1u), DM_OK);
  ASSERT_EQ_INT(bf_chat_slash_list(2, i64ConvA, i64BotA, astOut, 32u, &u32CmdCnt), DM_OK);
  /* L1(4: clear/compact/pause/history) + L2(1: doctor) + L3(1: code-review) = 6 */
  ASSERT_EQ_INT(u32CmdCnt, 6);

  /* 先写入一条 session_ref，测试不支持原生 /compact 时自动降级 handoff_fallback 并清理旧会话 */
  memset(&stSessIn, 0, sizeof(stSessIn));
  stSessIn.i64BotID = i64BotA;
  stSessIn.i64ConvID = i64ConvA;
  (void)snprintf(stSessIn.acDeviceID, sizeof(stSessIn.acDeviceID), "local");
  (void)snprintf(stSessIn.acVendor, sizeof(stSessIn.acVendor), "agy");
  (void)snprintf(stSessIn.acNativeSessID, sizeof(stSessIn.acNativeSessID), "acp-old-sess");
  stSessIn.bSkipPerms = DM_TRUE;
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_session_upsert(&stSessIn, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  memset(&stSlashW, 0, sizeof(stSlashW));
  stSlashW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_slash_exec(2, i64ConvA, i64BotA, "compact", "", on_slash_cb, &stSlashW),
                DM_OK);
  wait_until_zero(&stSlashW.iPending);
  ASSERT_EQ_INT(stSlashW.iRc, DM_OK);
  ASSERT_EQ_STR(stSlashW.stOut.acMode, "handoff_fallback");
  ASSERT_TRUE(stSlashW.stOut.bSessionReset);
  ASSERT_TRUE(stSlashW.stOut.i64CompactionMsgID > 0);

  memset(&stSessW, 0, sizeof(stSessW));
  stSessW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_session_list(i64BotA, on_sess_cb, &stSessW), DM_OK);
  wait_until_zero(&stSessW.iPending);
  ASSERT_EQ_INT(stSessW.u32Count, 0);

  /* 注入支持原生 compact 的 L2 ACP 后，/compact 走 native */
  (void)snprintf(astAcp[1].acName, sizeof(astAcp[1].acName), "compact");
  (void)snprintf(astAcp[1].acSource, sizeof(astAcp[1].acSource), "agy");
  ASSERT_EQ_INT(bf_chat_slash_update_acp(i64BotA, "sess_2", astAcp, 2u), DM_OK);
  memset(&stSlashW, 0, sizeof(stSlashW));
  stSlashW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_slash_exec(2, i64ConvA, i64BotA, "/compact", "", on_slash_cb, &stSlashW),
                DM_OK);
  wait_until_zero(&stSlashW.iPending);
  ASSERT_EQ_INT(stSlashW.iRc, DM_OK);
  ASSERT_EQ_STR(stSlashW.stOut.acMode, "native");

  /* 未知命令返 DM_NOT_FOUND */
  ASSERT_EQ_INT(bf_chat_slash_exec(2, i64ConvA, i64BotA, "no_such_cmd", "", on_slash_cb, &stSlashW),
                DM_NOT_FOUND);

  /* ACP config 反向掩码更新不覆写 perm_mode="turbo" */
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(
      bf_chat_acp_config_update(i64BotA, NULL, "gemini-2.5-flash", "high", NULL, on_rc_cb, &stRcW),
      DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_get(i64BotA, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_STR(stGetW.stBot.acModel, "gemini-2.5-flash");
  ASSERT_EQ_STR(stGetW.stBot.acEffort, "high");
  ASSERT_EQ_STR(stGetW.stBot.acPermMode, "turbo");

  /* BF-268: ACP 反向 mode 上报 default/auto 严禁把 turbo Bot 降级回默认档 */
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_acp_mode_update(i64BotA, NULL, "default", on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_acp_mode_update(i64BotA, NULL, "auto", on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_get(i64BotA, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_STR(stGetW.stBot.acPermMode, "turbo");

  /* 2. 动态 cap_audio 校验与自动降级 ACP_B_LINK（BF-255） */
  memset(&stAudioIn, 0, sizeof(stAudioIn));
  stAudioIn.bCapAudio = DM_TRUE;
  stAudioIn.pcMime = "audio/mpeg";
  stAudioIn.u64SizeBytes = 2u * 1024u * 1024u;
  ASSERT_EQ_INT(bf_chat_audio_decide(&stAudioIn, &stAudioRes), DM_OK);
  ASSERT_EQ_INT(stAudioRes.eBlockKind, BF_AUDIO_KIND_AUDIO);
  ASSERT_TRUE(!stAudioRes.bDowngraded);

  stAudioIn.pcMime = "audio/wav";
  stAudioIn.u64SizeBytes = 11u * 1024u * 1024u;
  ASSERT_EQ_INT(bf_chat_audio_decide(&stAudioIn, &stAudioRes), DM_OK);
  ASSERT_EQ_INT(stAudioRes.eBlockKind, BF_AUDIO_KIND_LINK);
  ASSERT_TRUE(stAudioRes.bDowngraded);
  ASSERT_EQ_STR(stAudioRes.acReason, "size_exceeded");

  stAudioIn.pcMime = "audio/x-evil";
  stAudioIn.u64SizeBytes = 1024u;
  ASSERT_EQ_INT(bf_chat_audio_decide(&stAudioIn, &stAudioRes), DM_OK);
  ASSERT_EQ_INT(stAudioRes.eBlockKind, BF_AUDIO_KIND_LINK);
  ASSERT_TRUE(stAudioRes.bDowngraded);
  ASSERT_EQ_STR(stAudioRes.acReason, "unsupported");

  stAudioIn.bCapAudio = DM_FALSE;
  stAudioIn.pcMime = "audio/wav";
  stAudioIn.u64SizeBytes = 1024u * 1024u;
  ASSERT_EQ_INT(bf_chat_audio_decide(&stAudioIn, &stAudioRes), DM_OK);
  ASSERT_EQ_INT(stAudioRes.eBlockKind, BF_AUDIO_KIND_LINK);
  ASSERT_TRUE(stAudioRes.bDowngraded);
  ASSERT_EQ_STR(stAudioRes.acReason, "unsupported");

  /* 3. 轮中遥测（size==0 零 NaN）、压缩分割条持久化、Notice 与 Plan（BF-256） */
  memset(&stUsageEv, 0, sizeof(stUsageEv));
  stUsageEv.i64ProjID = 2;
  stUsageEv.i64ConvID = i64ConvA;
  stUsageEv.i64TurnID = 1;
  stUsageEv.i64BotID = i64BotA;
  stUsageEv.u64UsedTokens = 50000ULL;
  stUsageEv.u64ContextWindow = 200000ULL;
  ASSERT_EQ_INT(bf_chat_on_usage(&stUsageEv, &stMetricOut), DM_OK);
  ASSERT_EQ_INT(stMetricOut.u32Pct, 25);

  stUsageEv.u64UsedTokens = 100ULL;
  stUsageEv.u64ContextWindow = 0ULL;
  stUsageEv.bZeroWindowExplicit = DM_TRUE;
  stUsageEv.dOutputTps = NAN;
  stUsageEv.dCacheHitRate = INFINITY;
  ASSERT_EQ_INT(bf_chat_on_usage(&stUsageEv, &stMetricOut), DM_OK);
  ASSERT_EQ_INT(stMetricOut.u32Pct, 0);
  ASSERT_TRUE(isfinite(stMetricOut.dOutputTps));
  ASSERT_TRUE(isfinite(stMetricOut.dCacheHitRate));
  ASSERT_TRUE(NULL == strstr(g_stHook.acLastPushJson, "nan"));
  ASSERT_TRUE(NULL == strstr(g_stHook.acLastPushJson, "NaN"));

  memset(&stCompEv, 0, sizeof(stCompEv));
  stCompEv.i64ConvID = i64ConvA;
  stCompEv.i64BotID = i64BotA;
  stCompEv.i64TurnID = 1;
  stCompEv.u64BeforeTokens = 180000ULL;
  stCompEv.pcDeltaSummary = "Part1;";
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_on_compaction_start(&stCompEv, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);

  stCompEv.i64MsgID = stIdW.i64ID;
  stCompEv.pcDeltaSummary = "Part2";
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_on_compaction_chunk(&stCompEv, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  stCompEv.u64AfterTokens = 32000ULL;
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_on_compaction_done(&stCompEv, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history(i64ConvA, 0, 50, on_msg_list_cb, &stHistW), DM_OK);
  wait_until_zero(&stHistW.iPending);
  ASSERT_EQ_STR(stHistW.aacKind[stHistW.u32Count - 1u], "compaction");
  ASSERT_EQ_STR(stHistW.aacBody[stHistW.u32Count - 1u], "Part1;Part2");
  ASSERT_TRUE(NULL != strstr(stHistW.aacCard[stHistW.u32Count - 1u], "\"after_tokens\":32000"));

  memset(&stNoticeEv, 0, sizeof(stNoticeEv));
  stNoticeEv.i64ConvID = i64ConvA;
  stNoticeEv.i64BotID = i64BotA;
  stNoticeEv.pcLevel = "warn";
  stNoticeEv.pcCode = "rate_limit";
  stNoticeEv.pcMessage = "approaching quota";
  ASSERT_EQ_INT(bf_chat_on_notice(&stNoticeEv), DM_OK);
  ASSERT_EQ_INT(g_stHook.u16LastPushTopic, BF_CHAT_TOPIC_TURN_STREAM);

  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_on_plan(1, "[{\"title\":\"step1\",\"status\":\"done\"}]", on_rc_cb, &stRcW),
                DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);
  probe_db(0, 1, &stProbe);
  ASSERT_TRUE(NULL != strstr(stProbe.acStepsJson, "step1"));

  /* 4. 多 Bot 协作与防乒乓（BF-269） */
  ai64GrpMembers[0] = i64BotA;
  ai64GrpMembers[1] = i64BotB;
  ai64GrpMembers[2] = i64BotC;
  memset(&stConvIn, 0, sizeof(stConvIn));
  stConvIn.i64ProjID = 2;
  stConvIn.pcKind = "named_group";
  stConvIn.pcTitle = "CollabGroup";
  stConvIn.pi64MemberBotIDs = ai64GrpMembers;
  stConvIn.u32MemberCount = 3u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stConvIn, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  i64GroupConv = stIdW.i64ID;

  /* 群聊 @BotB 仅唤醒 BotB，不唤醒 BotC */
  memset(&stWakeReq, 0, sizeof(stWakeReq));
  stWakeReq.i64ConvID = i64GroupConv;
  stWakeReq.pcBodyText = "@BotB please review";
  stWakeReq.bTriggerWake = DM_TRUE;
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
  ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 1);
  ASSERT_EQ_INT(stWakeW.stRes.ai64WokenBotIDs[0], i64BotB);
  ASSERT_EQ_INT(stWakeW.stRes.au32WantWake[0], 1);

  /* [no-wake] 与 [noreply] 优先级高于 @mention */
  stWakeReq.pcBodyText = "[no-wake]\n@BotB fyi only";
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
  ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 0);
  ASSERT_TRUE(stWakeW.stRes.bSuppressedByMarker);

  stWakeReq.pcBodyText = "@BotB ack\n  [noreply]  ";
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
  ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 0);
  ASSERT_TRUE(stWakeW.stRes.bSuppressedByMarker);

  /* trigger_wake=false 静默 */
  stWakeReq.pcBodyText = "@BotB silent";
  stWakeReq.bTriggerWake = DM_FALSE;
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
  ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 0);

  /* BF-571: 恢复同项目 dm_bot 创建与唤醒（want_wake=2），保留链深 4/5 与连锁 8/9 防乒乓 */
  ai64DmMembers[0] = i64BotA;
  ai64DmMembers[1] = i64BotB;
  memset(&stConvIn, 0, sizeof(stConvIn));
  stConvIn.i64ProjID = 2;
  stConvIn.pcKind = "dm_bot";
  stConvIn.pi64MemberBotIDs = ai64DmMembers;
  stConvIn.u32MemberCount = 2u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stConvIn, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64DmBotConv = stIdW.i64ID;
  ASSERT_TRUE(i64DmBotConv > 0);

  /* cur_depth=3 -> next_depth=4 (恰好达上限放行，并持久化 want_wake=2) */
  memset(&stWakeReq, 0, sizeof(stWakeReq));
  stWakeReq.i64ConvID = i64DmBotConv;
  stWakeReq.i64SenderBotID = i64BotA;
  stWakeReq.pcBodyText = "relay step 4";
  stWakeReq.bTriggerWake = DM_TRUE;
  stWakeReq.u32CurChainDepth = 3u;
  stWakeReq.u32CurChainCount = 3u;
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
  ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 1);
  ASSERT_EQ_INT(stWakeW.stRes.ai64WokenBotIDs[0], i64BotB);
  ASSERT_EQ_INT(stWakeW.stRes.au32WantWake[0], 2);

  /* 核验 chat_unread_pending 持久化 want_wake=2 & chain_depth=4 */
  memset(&stUnrW, 0, sizeof(stUnrW));
  stUnrW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_unread_list(i64BotB, DM_TRUE, on_unread_cb, &stUnrW), DM_OK);
  wait_until_zero(&stUnrW.iPending);
  ASSERT_TRUE(stUnrW.u32Count > 0u);
  {
    uint32 u32K = 0u;
    bool_t bFoundDmWake = DM_FALSE;
    for (u32K = 0u; u32K < stUnrW.u32Count; u32K++)
    {
      if ((stUnrW.astItems[u32K].i64ConvID == i64DmBotConv) &&
          (stUnrW.astItems[u32K].i64MsgID == stWakeW.stRes.i64MsgID))
      {
        ASSERT_EQ_INT(stUnrW.astItems[u32K].u32WantWake, 2);
        ASSERT_EQ_INT(stUnrW.astItems[u32K].u32ChainDepth, 4);
        bFoundDmWake = DM_TRUE;
      }
    }
    ASSERT_TRUE(bFoundDmWake);
  }

  /* 链深超 4（cur_depth=4 -> next=5）精准截断写系统提醒并返 BF_CHAT_E_PINGPONG_LIMIT */
  stWakeReq.u32CurChainDepth = 4u;
  stWakeReq.u32CurChainCount = 4u;
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, BF_CHAT_E_PINGPONG_LIMIT);
  ASSERT_TRUE(stWakeW.stRes.bPingPongLimited);
  ASSERT_TRUE(stWakeW.stRes.i64SystemNoticeMsgID > 0);
  ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 0);

  /* 连锁超 8（cur_depth=2, cur_count=8 -> next_count=9）精准截断返 BF_CHAT_E_PINGPONG_LIMIT */
  stWakeReq.u32CurChainDepth = 2u;
  stWakeReq.u32CurChainCount = 8u;
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, BF_CHAT_E_PINGPONG_LIMIT);
  ASSERT_TRUE(stWakeW.stRes.bPingPongLimited);

  /* 暂停态 Bot 跳过唤醒并返 BF_CHAT_E_PAUSED(-207004) */
  g_stHook.i64PausedBotID = i64BotB;
  stWakeReq.u32CurChainDepth = 0u;
  stWakeReq.u32CurChainCount = 0u;
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, BF_CHAT_E_PAUSED);
  ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 0);
  g_stHook.i64PausedBotID = 0;

  printf("  [PASS] test_adv_and_multibot_pingpong\n");
}

/* ======================== 测试用例 7：红队 P1-1/P1-2/P1-3/P2-5 专项回归 ========================
 */

static void test_redteam_regressions(void)
{
  bf_chat_bot_create_in_st stCreateIn;
  bot_create_wait_st stBotW;
  send_wait_st stSendW;
  dispatch_wait_st stDispW;
  msg_list_wait_st stListW;
  id_wait_st stIdW;
  epoch_wait_st stEpW;
  bf_chat_msg_send_in_st stMsgIn;
  bf_chat_conv_create_in_st stConvIn;
  bf_chat_wake_req_st stWakeReq;
  wake_wait_st stWakeW;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;
  int64 ai64QueuedIDs[70];
  int64 ai64GrpM[2];
  int64 i64BotB = 0;
  int64 i64GrpConv = 0;
  uint32 u32I = 0u;
  uint32 u32BeforeDisp = 0u;

  memset(&stCreateIn, 0, sizeof(stCreateIn));
  stCreateIn.i64ProjID = 3;
  stCreateIn.pcName = "FifoBot";
  stCreateIn.pcVendor = "agy";
  stCreateIn.pcExecDeviceID = "dev_fifo";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  i64BotID = stBotW.stOut.i64BotID;
  i64ConvID = stBotW.stOut.i64DmConvID;

  /* 1. P1-3: 空闲直跑必须同步触发 pfOnDispatch 并更新活跃缓存 */
  u32BeforeDisp = g_stHook.u32DispatchCbCount;
  memset(&stMsgIn, 0, sizeof(stMsgIn));
  stMsgIn.i64ConvID = i64ConvID;
  stMsgIn.pcBodyText = "immediate turn";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_DISPATCHED);
  ASSERT_TRUE(stSendW.stOut.i64TurnID > 0);
  ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32BeforeDisp + 1u);
  ASSERT_EQ_INT(g_stHook.i64LastDispatchTurnID, stSendW.stOut.i64TurnID);

  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, i64ConvID, i64BotID, "done", "{}",
                                    "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);

  /* 2. P1-3: 离线积压 -> 恢复在线后新消息绝不插队抢跑，严格维持 FIFO */
  (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "dev_fifo");
  for (u32I = 0u; u32I < 2u; u32I++)
  {
    char acTxt[32];
    (void)snprintf(acTxt, sizeof(acTxt), "off_%u", u32I);
    stMsgIn.pcBodyText = acTxt;
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
    ASSERT_TRUE(stSendW.stOut.bExecDeviceOffline);
    ai64QueuedIDs[u32I] = stSendW.stOut.i64MsgID;
  }

  /* BF-475: 恢复在线后发新消息必先入 QUEUED（不得插队直跑），随后自动唤醒严格 FIFO 合并 3 条 */
  {
    uint32 u32DispBefore = g_stHook.u32DispatchCbCount;
    g_stHook.acOfflineDev[0] = '\0';
    stMsgIn.pcBodyText = "online_no_cut_in";
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    ASSERT_EQ_INT(stSendW.iRc, DM_OK);
    ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
    ASSERT_EQ_INT(stSendW.stOut.i64TurnID, 0);
    ASSERT_TRUE(!stSendW.stOut.bExecDeviceOffline);
    ai64QueuedIDs[2] = stSendW.stOut.i64MsgID;

    for (int iW = 0; (iW < 50) && (g_stHook.u32DispatchCbCount == u32DispBefore); iW++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
    ASSERT_EQ_INT(g_stHook.u32LastDispatchFedCount, 3);
    ASSERT_EQ_INT(g_stHook.ai64LastDispatchFedIDs[0], ai64QueuedIDs[0]);
    ASSERT_EQ_INT(g_stHook.ai64LastDispatchFedIDs[1], ai64QueuedIDs[1]);
    ASSERT_EQ_INT(g_stHook.ai64LastDispatchFedIDs[2], ai64QueuedIDs[2]);
    stDispW.i64TurnID = g_stHook.i64LastDispatchTurnID;
  }

  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64ConvID, i64BotID, "fifo ok", "{}", "done",
                                    on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);

  /* 3. P1-2: 超过 64 条（70 条）排队 0 丢消息：首轮精确消费 64 条，次轮精确消费剩余 6 条 */
  bf_biz_chat_set_queue_limit(100u);
  (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "dev_fifo");
  for (u32I = 0u; u32I < 70u; u32I++)
  {
    char acTxt[32];
    (void)snprintf(acTxt, sizeof(acTxt), "bulk_%u", u32I);
    memset(&stMsgIn, 0, sizeof(stMsgIn));
    stMsgIn.i64ConvID = i64ConvID;
    stMsgIn.pcBodyText = acTxt;
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    ASSERT_EQ_INT(stSendW.iRc, DM_OK);
    ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
    ai64QueuedIDs[u32I] = stSendW.stOut.i64MsgID;
  }
  g_stHook.acOfflineDev[0] = '\0';

  /* 第 1 批领队精确消费前 64 条 */
  memset(&stDispW, 0, sizeof(stDispW));
  stDispW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_dispatch_queued(i64ConvID, i64BotID, "human", on_dispatch_cb, &stDispW),
                DM_OK);
  wait_until_zero(&stDispW.iPending);
  ASSERT_EQ_INT(stDispW.iRc, DM_OK);
  ASSERT_EQ_INT(stDispW.u32FedCount, 64);
  ASSERT_EQ_INT(stDispW.i64FirstMsgID, ai64QueuedIDs[0]);
  ASSERT_EQ_INT(stDispW.i64LastMsgID, ai64QueuedIDs[63]);

  /* 剩余 6 条必须安全保持 QUEUED（通过 chat_msg_history 查尾部 10 条核验） */
  memset(&stListW, 0, sizeof(stListW));
  stListW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history(i64ConvID, 0, 10u, on_msg_list_cb, &stListW), DM_OK);
  wait_until_zero(&stListW.iPending);
  {
    uint32 u32Q = 0u;
    int64 i64FirstQ = 0;
    int64 i64LastQ = 0;
    for (uint32 u32K = 0u; (u32K < stListW.u32Count) && (u32K < 128u); u32K++)
    {
      if (BF_QSTATE_QUEUED == stListW.aeQState[u32K])
      {
        if (0 == i64FirstQ)
        {
          i64FirstQ = stListW.ai64IDs[u32K];
        }
        i64LastQ = stListW.ai64IDs[u32K];
        u32Q++;
      }
    }
    ASSERT_EQ_INT(u32Q, 6);
    ASSERT_EQ_INT(i64FirstQ, ai64QueuedIDs[64]);
    ASSERT_EQ_INT(i64LastQ, ai64QueuedIDs[69]);
  }

  /* BF-475: 第 1 批 done 后自动领队精确消费剩余 6 条 */
  {
    uint32 u32DispBefore = g_stHook.u32DispatchCbCount;
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64ConvID, i64BotID, "batch1", "{}",
                                      "done", on_id_cb, &stIdW),
                  DM_OK);
    wait_until_zero(&stIdW.iPending);
    for (int iW = 0; (iW < 50) && (g_stHook.u32DispatchCbCount == u32DispBefore); iW++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
    ASSERT_EQ_INT(g_stHook.u32LastDispatchFedCount, 6);
    stDispW.i64TurnID = g_stHook.i64LastDispatchTurnID;
    stDispW.i64FirstMsgID = g_stHook.i64LastDispatchFirstMsgID;
    stDispW.i64LastMsgID = g_stHook.i64LastDispatchLastMsgID;
  }
  ASSERT_EQ_INT(stDispW.i64FirstMsgID, ai64QueuedIDs[64]);
  ASSERT_EQ_INT(stDispW.i64LastMsgID, ai64QueuedIDs[69]);

  memset(&stListW, 0, sizeof(stListW));
  stListW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history(i64ConvID, 0, 100u, on_msg_list_cb, &stListW), DM_OK);
  wait_until_zero(&stListW.iPending);
  {
    uint32 u32Q = 0u;
    for (uint32 u32K = 0u; (u32K < stListW.u32Count) && (u32K < 128u); u32K++)
    {
      if (BF_QSTATE_QUEUED == stListW.aeQState[u32K])
      {
        u32Q++;
      }
    }
    ASSERT_EQ_INT(u32Q, 0);
  }
  bf_biz_chat_set_queue_limit(BF_CHAT_DEFAULT_QUEUE_MAX);

  /* 4. P2-5: user@FifoBot.com 与 @FifoBot.com 绝不误唤醒；推送 JSON 含引号/反斜杠可合法解析 */
  stCreateIn.pcName = "MailPeer";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  i64BotB = stBotW.stOut.i64BotID;

  ai64GrpM[0] = i64BotID;
  ai64GrpM[1] = i64BotB;
  memset(&stConvIn, 0, sizeof(stConvIn));
  stConvIn.i64ProjID = 3;
  stConvIn.pcKind = "named_group";
  stConvIn.pcTitle = "MentionGuard";
  stConvIn.pi64MemberBotIDs = ai64GrpM;
  stConvIn.u32MemberCount = 2u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stConvIn, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  i64GrpConv = stIdW.i64ID;

  memset(&stWakeReq, 0, sizeof(stWakeReq));
  stWakeReq.i64ConvID = i64GrpConv;
  stWakeReq.pcBodyText = "contact user@FifoBot.com or check @FifoBot.com now";
  stWakeReq.bTriggerWake = DM_TRUE;
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
  ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 0);

  /* 正常句号结尾的 @FifoBot. 应合法唤醒 */
  stWakeReq.pcBodyText = "ping @FifoBot. please check";
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
  ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 1);
  ASSERT_EQ_INT(stWakeW.stRes.ai64WokenBotIDs[0], i64BotID);

  /* 含特殊字符的设备名推送 JSON 必须通过 dm_json_read 严格校验 */
  memset(&stEpW, 0, sizeof(stEpW));
  stEpW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_commit_exec_switch(i64BotID, "dev_\"win\"\\01", 1, on_epoch_cb, &stEpW),
                DM_OK);
  wait_until_zero(&stEpW.iPending);
  ASSERT_EQ_INT(stEpW.iRc, DM_OK);
  {
    int iJErr = DM_OK;
    dm_json_doc_t *pstDoc =
        dm_json_read(g_stHook.acLastPushJson, strlen(g_stHook.acLastPushJson), 0u, &iJErr);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_EQ_STR(dm_json_str(dm_json_doc_root(pstDoc), "/exec_device_id", ""), "dev_\"win\"\\01");
    dm_json_doc_free(pstDoc);
  }

  printf("  [PASS] test_redteam_regressions\n");
}

/* ======================== 测试用例 8：PreCompact 水位预警去抖 + PostCompact 恢复前导
 * ======================== */

typedef struct precompact_cb_rec
{
  uint32 u32Calls;
  int64 i64LastBotID;
  int64 i64LastConvID;
  uint32 u32LastPct;
  uint32 u32LastThresh;
} precompact_cb_rec_st;

static void on_precompact_cb(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in uint32 u32Pct,
                             dm_in uint32 u32Thresh, dm_io void *pvUser)
{
  precompact_cb_rec_st *pstR = (precompact_cb_rec_st *)pvUser;
  pstR->u32Calls++;
  pstR->i64LastBotID = i64BotID;
  pstR->i64LastConvID = i64ConvID;
  pstR->u32LastPct = u32Pct;
  pstR->u32LastThresh = u32Thresh;
}

static void test_precompact_postcompact_loop(const char *pcDir)
{
  bf_chat_bot_create_in_st stCreateIn;
  bot_create_wait_st stBotW;
  bf_chat_compact_hook_cfg_st stCfg;
  bf_chat_compact_hook_cfg_st stGot;
  precompact_cb_rec_st stPreRec;
  bf_chat_usage_ev_st stUsage;
  bf_chat_metric_out_st stMetric;
  bf_chat_compaction_ev_st stComp;
  id_wait_st stIdW;
  rc_wait_st stRcW;
  char acStatePath[BF_CHAT_PATH_CAP];
  char acRosterPath[BF_CHAT_PATH_CAP];
  char acBigUtf8[4500];
  char acPreamble[BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u];
  size_t uPreLen = 0u;
  uint32 u32Runes = 0u;
  size_t uPos = 0u;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;

  /* 1. 默认配置应为 75%，超 100 返 DM_RANGE */
  memset(&stGot, 0, sizeof(stGot));
  ASSERT_EQ_INT(bf_chat_compact_hook_get(&stGot), DM_OK);
  ASSERT_EQ_INT(stGot.u32PreCompactPct, BF_CHAT_PRECOMPACT_DEFAULT_PCT);

  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.u32PreCompactPct = 101u;
  ASSERT_EQ_INT(bf_chat_compact_hook_set(&stCfg), DM_RANGE);

  /* 写入 > 4 KiB 中文状态文件，用于验证有界 <= 3072 字节 UTF-8 安全截断 */
  (void)snprintf(acStatePath, sizeof(acStatePath), "%s/state.md", pcDir);
  (void)snprintf(acRosterPath, sizeof(acRosterPath), "%s/roster.md", pcDir);
  memset(acBigUtf8, 0, sizeof(acBigUtf8));
  while ((uPos + 15u) < sizeof(acBigUtf8))
  {
    /* "状态进度块" (5 个 3 字节汉字 = 15 字节) */
    memcpy(acBigUtf8 + uPos, "\xE7\x8A\xB6\xE6\x80\x81\xE8\xBF\x9B\xE5\xBA\xA6\xE5\x9D\x97", 15u);
    uPos += 15u;
  }
  ASSERT_EQ_INT(dm_fs_write_atomic(acStatePath, acBigUtf8, uPos, 0600), DM_OK);

  memset(&stPreRec, 0, sizeof(stPreRec));
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.u32PreCompactPct = 75u;
  (void)snprintf(stCfg.acStateFile, sizeof(stCfg.acStateFile), "%s", acStatePath);
  (void)snprintf(stCfg.acRosterFile, sizeof(stCfg.acRosterFile), "%s", acRosterPath);
  stCfg.pfOnPreCompact = on_precompact_cb;
  stCfg.pvUser = &stPreRec;
  ASSERT_EQ_INT(bf_chat_compact_hook_set(&stCfg), DM_OK);
  ASSERT_EQ_INT(bf_chat_compact_hook_get(&stGot), DM_OK);
  ASSERT_EQ_INT(stGot.u32PreCompactPct, 75u);
  ASSERT_EQ_STR(stGot.acStateFile, acStatePath);
  ASSERT_EQ_STR(stGot.acRosterFile, acRosterPath);

  memset(&stCreateIn, 0, sizeof(stCreateIn));
  stCreateIn.i64ProjID = 4;
  stCreateIn.pcName = "CompactBot";
  stCreateIn.pcVendor = "agy";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  i64BotID = stBotW.stOut.i64BotID;
  i64ConvID = stBotW.stOut.i64DmConvID;

  /* 2. 74% 未越线不触发；75% 越线触发 EV_BOT_PRE_COMPACT 与回调 */
  memset(&stUsage, 0, sizeof(stUsage));
  stUsage.i64ProjID = 4;
  stUsage.i64ConvID = i64ConvID;
  stUsage.i64BotID = i64BotID;
  stUsage.u64ContextWindow = 100000ULL;
  stUsage.u64UsedTokens = 74000ULL;
  ASSERT_EQ_INT(bf_chat_on_usage(&stUsage, &stMetric), DM_OK);
  ASSERT_EQ_INT(stMetric.u32Pct, 74);
  ASSERT_TRUE(!stMetric.bPreCompactTriggered);
  ASSERT_EQ_INT(stPreRec.u32Calls, 0);

  stUsage.u64UsedTokens = 75000ULL;
  ASSERT_EQ_INT(bf_chat_on_usage(&stUsage, &stMetric), DM_OK);
  ASSERT_EQ_INT(stMetric.u32Pct, 75);
  ASSERT_TRUE(stMetric.bPreCompactTriggered);
  ASSERT_EQ_INT(stPreRec.u32Calls, 1);
  ASSERT_EQ_INT(stPreRec.i64LastBotID, i64BotID);
  ASSERT_EQ_INT(stPreRec.i64LastConvID, i64ConvID);
  ASSERT_EQ_INT(stPreRec.u32LastPct, 75);
  ASSERT_EQ_INT(stPreRec.u32LastThresh, 75);
  ASSERT_EQ_INT(g_stHook.u16LastPushTopic, BF_CHAT_TOPIC_BOT);
  {
    int iJErr = DM_OK;
    dm_json_doc_t *pstDoc =
        dm_json_read(g_stHook.acLastPushJson, strlen(g_stHook.acLastPushJson), 0u, &iJErr);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_EQ_STR(dm_json_str(dm_json_doc_root(pstDoc), "/event", ""), "EV_BOT_PRE_COMPACT");
    ASSERT_EQ_INT(dm_json_int(dm_json_doc_root(pstDoc), "/bot_id", 0), i64BotID);
    ASSERT_EQ_INT(dm_json_int(dm_json_doc_root(pstDoc), "/conv_id", 0), i64ConvID);
    ASSERT_EQ_INT(dm_json_int(dm_json_doc_root(pstDoc), "/context_pct", 0), 75);
    ASSERT_EQ_INT(dm_json_int(dm_json_doc_root(pstDoc), "/threshold_pct", 0), 75);
    ASSERT_EQ_STR(dm_json_str(dm_json_doc_root(pstDoc), "/state_file", ""), acStatePath);
    ASSERT_EQ_STR(dm_json_str(dm_json_doc_root(pstDoc), "/roster_file", ""), acRosterPath);
    dm_json_doc_free(pstDoc);
  }

  /* 3. 同周期去抖：80% / 92% 不重复触发 */
  stUsage.u64UsedTokens = 80000ULL;
  ASSERT_EQ_INT(bf_chat_on_usage(&stUsage, &stMetric), DM_OK);
  ASSERT_TRUE(!stMetric.bPreCompactTriggered);
  stUsage.u64UsedTokens = 92000ULL;
  ASSERT_EQ_INT(bf_chat_on_usage(&stUsage, &stMetric), DM_OK);
  ASSERT_TRUE(!stMetric.bPreCompactTriggered);
  ASSERT_EQ_INT(stPreRec.u32Calls, 1);

  /* 4. 水位回落 pct + 10 < threshold (64% < 65%) 复位去抖后可再触发 */
  stUsage.u64UsedTokens = 64000ULL;
  ASSERT_EQ_INT(bf_chat_on_usage(&stUsage, &stMetric), DM_OK);
  ASSERT_TRUE(!stMetric.bPreCompactTriggered);
  stUsage.u64UsedTokens = 76000ULL;
  ASSERT_EQ_INT(bf_chat_on_usage(&stUsage, &stMetric), DM_OK);
  ASSERT_TRUE(stMetric.bPreCompactTriggered);
  ASSERT_EQ_INT(stPreRec.u32Calls, 2);

  /* 5. compaction_done 复位去抖并组装 <= 3072 字节 UTF-8 安全恢复前导，且严格一次性消费 */
  memset(&stComp, 0, sizeof(stComp));
  stComp.i64ConvID = i64ConvID;
  stComp.i64BotID = i64BotID;
  stComp.i64TurnID = 10;
  stComp.u64BeforeTokens = 76000ULL;
  stComp.pcDeltaSummary = "Handoff summary for phase3 compact";
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_on_compaction_start(&stComp, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);

  stComp.i64MsgID = stIdW.i64ID;
  stComp.u64AfterTokens = 12000ULL;
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_on_compaction_done(&stComp, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  /* compaction_done 复位去抖，再次 75% 应触发 */
  stUsage.u64UsedTokens = 75000ULL;
  ASSERT_EQ_INT(bf_chat_on_usage(&stUsage, &stMetric), DM_OK);
  ASSERT_TRUE(stMetric.bPreCompactTriggered);
  ASSERT_EQ_INT(stPreRec.u32Calls, 3);

  /* 取出前导并校验边界、UTF-8 合法性、字段完整性与一次性消费 */
  ASSERT_EQ_INT(bf_chat_take_postcompact_preamble(i64BotID, i64ConvID, acPreamble,
                                                  sizeof(acPreamble), &uPreLen),
                DM_OK);
  ASSERT_TRUE(uPreLen > 0u);
  ASSERT_TRUE(uPreLen <= BF_CHAT_RECOVERY_PREAMBLE_MAX);
  ASSERT_EQ_INT(bf_chat_utf8_count_runes(acPreamble, uPreLen, &u32Runes), DM_OK);
  ASSERT_TRUE(u32Runes > 0u);
  ASSERT_TRUE(NULL != strstr(acPreamble, "[POST_COMPACT_RECOVERY]"));
  ASSERT_TRUE(NULL != strstr(acPreamble, "Handoff summary for phase3 compact"));
  ASSERT_TRUE(NULL != strstr(acPreamble, acStatePath));
  ASSERT_TRUE(NULL != strstr(acPreamble, acRosterPath));
  ASSERT_TRUE(NULL != strstr(acPreamble, "state_excerpt:"));

  /* 第二次取必须为空 */
  ASSERT_EQ_INT(bf_chat_take_postcompact_preamble(i64BotID, i64ConvID, acPreamble,
                                                  sizeof(acPreamble), &uPreLen),
                DM_OK);
  ASSERT_EQ_INT(uPreLen, 0);

  /* 6. state_file 不存在时不报错且照常产出前导；设为 0 禁用 PreCompact */
  stCfg.u32PreCompactPct = 0u;
  (void)snprintf(stCfg.acStateFile, sizeof(stCfg.acStateFile), "%s/not_exists_state.md", pcDir);
  ASSERT_EQ_INT(bf_chat_compact_hook_set(&stCfg), DM_OK);

  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_on_compaction_done(&stComp, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  stUsage.u64UsedTokens = 99000ULL;
  ASSERT_EQ_INT(bf_chat_on_usage(&stUsage, &stMetric), DM_OK);
  ASSERT_TRUE(!stMetric.bPreCompactTriggered);
  ASSERT_EQ_INT(stPreRec.u32Calls, 3);

  /* 验证未消费前导会在 bf_biz_chat_fini() 中零泄漏释放（此处不取走） */
  ASSERT_EQ_INT(bf_chat_compact_hook_set(NULL), DM_OK);
  printf("  [PASS] test_precompact_postcompact_loop\n");
}

static void test_p3_real_usability_rescue_pushes(void)
{
  id_wait_st stIdW;
  bot_create_wait_st stBotCreateW;
  bot_get_wait_st stBotW;
  send_wait_st stSendW;
  rc_wait_st stRcW;
  bf_chat_role_st stRole;
  bf_chat_bot_create_in_st stBotIn;
  bf_chat_bot_update_in_st stUpd;
  bf_chat_msg_send_in_st stMsgIn;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;
  int64 i64Turn1 = 0;
  int64 i64Turn2 = 0;
  uint32 u32I = 0u;
  bool_t bSawRoleUpd = DM_FALSE;
  bool_t bSawBotFullUpd = DM_FALSE;
  bool_t bSawFinishMsg = DM_FALSE;
  bool_t bSawFinishDone = DM_FALSE;
  bool_t bSawCancelTerm = DM_FALSE;

  g_stHook.u32PushCount = 0u;
  g_stHook.u32DispatchCbCount = 0u;

  /* 1. role.upsert 必推 role_updated */
  memset(&stRole, 0, sizeof(stRole));
  stRole.i64ProjID = 9001;
  (void)snprintf(stRole.acName, sizeof(stRole.acName), "Architect");
  (void)snprintf(stRole.acRolePrompt, sizeof(stRole.acRolePrompt), "Design clean systems");
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_role_upsert(&stRole, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);

  /* 2. 创建 Bot 并在不指定 device_id 时更新模型/档位 -> 必推全字段 bot_updated */
  memset(&stBotIn, 0, sizeof(stBotIn));
  stBotIn.i64ProjID = 9001;
  stBotIn.pcName = "PushBot";
  stBotIn.i64RoleID = stIdW.i64ID;
  stBotIn.pcVendor = "agy";
  stBotIn.pcModel = "gemini-2.5-pro";
  stBotIn.pcEffort = "medium";
  stBotIn.pcPermMode = "default";
  stBotIn.pcExecDeviceID = "dev_remote_gpu";
  memset(&stBotCreateW, 0, sizeof(stBotCreateW));
  stBotCreateW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBotIn, on_bot_create_cb, &stBotCreateW), DM_OK);
  wait_until_zero(&stBotCreateW.iPending);
  ASSERT_EQ_INT(stBotCreateW.iRc, DM_OK);
  i64BotID = stBotCreateW.stOut.i64BotID;

  memset(&stUpd, 0, sizeof(stUpd));
  stUpd.i64BotID = i64BotID;
  stUpd.u32BotMask = BF_BOT_UPD_NAME;
  stUpd.pcName = "PushBotV2";
  stUpd.stBindPatch.u32Mask = BF_BIND_MASK_MODEL | BF_BIND_MASK_EFFORT | BF_BIND_MASK_PERM_MODE;
  (void)snprintf(stUpd.stBindPatch.acModel, sizeof(stUpd.stBindPatch.acModel), "gemini-4-neon");
  (void)snprintf(stUpd.stBindPatch.acEffort, sizeof(stUpd.stBindPatch.acEffort), "xhigh");
  (void)snprintf(stUpd.stBindPatch.acPermMode, sizeof(stUpd.stBindPatch.acPermMode), "acceptEdits");
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_update(&stUpd, on_bot_get_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  ASSERT_EQ_INT(stBotW.iRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stBotW.stBot.acExecDeviceID, "dev_remote_gpu"));

  /* 3. 发带 path 的附件 -> pfOnDispatch 透传 path，turn_finish 必推 TOPIC_MSG + done 终态 */
  i64ConvID = stBotCreateW.stOut.i64DmConvID;
  ASSERT_TRUE(i64ConvID > 0);

  memset(&stMsgIn, 0, sizeof(stMsgIn));
  stMsgIn.i64ConvID = i64ConvID;
  stMsgIn.i64TargetBotID = i64BotID;
  stMsgIn.pcBodyText = "check attachment";
  stMsgIn.pcAttachmentsJson =
      "[{\"attachment_id\":\"att_x\",\"path\":\"/data/attachments/abc_pic.png\","
      "\"sha256\":\"deadbeef\",\"name\":\"pic.png\",\"mime_type\":\"image/"
      "png\",\"size_bytes\":321}]";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  i64Turn1 = stSendW.stOut.i64TurnID;
  ASSERT_TRUE(i64Turn1 > 0);
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchAttach, "/data/attachments/abc_pic.png"));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "path: /data/attachments/abc_pic.png"));

  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(i64Turn1, i64ConvID, i64BotID, "final answer", "{}", "done",
                                    on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);

  /* 4. 第二轮取消 -> 必推 cancelled 终态 */
  stMsgIn.pcBodyText = "cancel me";
  stMsgIn.pcAttachmentsJson = "[]";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  i64Turn2 = stSendW.stOut.i64TurnID;
  ASSERT_TRUE(i64Turn2 > 0);

  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_cancel(i64Turn2, i64BotID, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  /* 5. P0 回归：turn_id=0 按 bot_id 取消进行中 turn
   * 后，紧接着发带附件消息必立即直派（绝不永久卡队列） */
  stMsgIn.pcBodyText = "turn before bot-only cancel";
  stMsgIn.pcAttachmentsJson = "[]";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_DISPATCHED);
  ASSERT_TRUE(stSendW.stOut.i64TurnID > i64Turn2);
  {
    int64 i64Turn3 = stSendW.stOut.i64TurnID;
    memset(&stRcW, 0, sizeof(stRcW));
    stRcW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_turn_cancel(0, i64BotID, on_rc_cb, &stRcW), DM_OK);
    wait_until_zero(&stRcW.iPending);
    ASSERT_EQ_INT(stRcW.iRc, DM_OK);

    stMsgIn.pcBodyText = "send png immediately after cancel";
    stMsgIn.pcAttachmentsJson =
        "[{\"attachment_id\":\"att_after_cancel\",\"path\":\"/data/attachments/next.png\","
        "\"sha256\":\"1234abcd\",\"name\":\"next.png\",\"mime_type\":\"image/"
        "png\",\"size_bytes\":128}]";
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    ASSERT_EQ_INT(stSendW.iRc, DM_OK);
    ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_DISPATCHED);
    ASSERT_TRUE(stSendW.stOut.i64TurnID > i64Turn3);
  }

  for (u32I = 0u; (u32I < g_stHook.u32PushCount) && (u32I < TEST_PUSH_HIST_MAX); u32I++)
  {
    const char *pcJ = g_stHook.aacPushJson[u32I];
    uint16 u16T = g_stHook.au16PushTopic[u32I];
    if ((BF_CHAT_TOPIC_BOT == u16T) && (NULL != strstr(pcJ, "\"role_updated\"")) &&
        (NULL != strstr(pcJ, "Design clean systems")))
    {
      bSawRoleUpd = DM_TRUE;
    }
    if ((BF_CHAT_TOPIC_BOT == u16T) && (NULL != strstr(pcJ, "\"bot_updated\"")) &&
        (NULL != strstr(pcJ, "\"model\":\"gemini-4-neon\"")) &&
        (NULL != strstr(pcJ, "\"effort\":\"xhigh\"")) &&
        (NULL != strstr(pcJ, "\"exec_device_id\":\"dev_remote_gpu\"")))
    {
      bSawBotFullUpd = DM_TRUE;
    }
    if ((BF_CHAT_TOPIC_MSG == u16T) && (NULL != strstr(pcJ, "\"kind\":\"msg_created\"")) &&
        (NULL != strstr(pcJ, "final answer")) && (NULL != strstr(pcJ, "\"attachments_json\"")))
    {
      bSawFinishMsg = DM_TRUE;
    }
    if ((BF_CHAT_TOPIC_TURN_STREAM == u16T) && (NULL != strstr(pcJ, "\"kind\":\"done\"")))
    {
      bSawFinishDone = DM_TRUE;
    }
    if ((BF_CHAT_TOPIC_TURN_STREAM == u16T) && (NULL != strstr(pcJ, "\"kind\":\"cancelled\"")))
    {
      bSawCancelTerm = DM_TRUE;
    }
  }
  ASSERT_TRUE(bSawRoleUpd);
  ASSERT_TRUE(bSawBotFullUpd);
  ASSERT_TRUE(bSawFinishMsg);
  ASSERT_TRUE(bSawFinishDone);
  ASSERT_TRUE(bSawCancelTerm);
  printf("  [PASS] test_p3_real_usability_rescue_pushes\n");
}

typedef struct bf364_chat_sync_ctx
{
  int iPending;
  int iRc;
  uint32 u32DigestsValidated;
  uint32 u32ConvMembersParsed;
} bf364_chat_sync_ctx_st;

static int bf364_chat_sync_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf364_chat_sync_ctx_st *pstC = (bf364_chat_sync_ctx_st *)pvUser;
  const char *apcTypes[7] = {"role", "group", "bot", "conv", "msg", "mem_global", "mem_bot"};
  uint32 u32TI = 0u;

  for (u32TI = 0u; u32TI < 7u; u32TI++)
  {
    bf__sync_entity_st *pstEnt = sync__find_entity(apcTypes[u32TI]);
    bf_sync_digest_st stDig;
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = NULL;

    if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfDigest))
    {
      return DM_NOT_FOUND;
    }
    memset(&stDig, 0, sizeof(stDig));
    if ((DM_OK != pstEnt->stReg.pfDigest(pstDb, &stDig, pstEnt->stReg.pvCtx)) ||
        (NULL == stDig.pcLiveUidsJson))
    {
      return DM_INVALID;
    }
    pstDoc = dm_json_read(stDig.pcLiveUidsJson, strlen(stDig.pcLiveUidsJson), 65536u, &iErr);
    dm_free_tag(stDig.pcLiveUidsJson);
    if (NULL == pstDoc)
    {
      return DM_JSON_SYNTAX;
    }
    if ((0 == strcmp(apcTypes[u32TI], "conv")) && (NULL != pstEnt->stReg.pfSerialize))
    {
      const dm_json_val_t *pstArr = dm_json_doc_root(pstDoc);
      uint32 u32CI = 0u;
      for (u32CI = 0u; u32CI < 64u; u32CI++)
      {
        char acPtr[32];
        const char *pcConvUid = NULL;
        char *pcConvJson = NULL;
        dm_json_doc_t *pstCDoc = NULL;
        const char *pcMemsJson = NULL;
        dm_json_doc_t *pstMDoc = NULL;
        uint32 u32MI = 0u;

        (void)snprintf(acPtr, sizeof(acPtr), "/%u", (unsigned)u32CI);
        pcConvUid = dm_json_str(pstArr, acPtr, NULL);
        if (NULL == pcConvUid)
        {
          break;
        }
        if ((DM_OK !=
             pstEnt->stReg.pfSerialize(pstDb, pcConvUid, &pcConvJson, pstEnt->stReg.pvCtx)) ||
            (NULL == pcConvJson))
        {
          dm_json_doc_free(pstDoc);
          return DM_IO;
        }
        pstCDoc = dm_json_read(pcConvJson, strlen(pcConvJson), 65536u, &iErr);
        dm_free_tag(pcConvJson);
        if (NULL == pstCDoc)
        {
          dm_json_doc_free(pstDoc);
          return DM_JSON_SYNTAX;
        }
        pcMemsJson = dm_json_str(dm_json_doc_root(pstCDoc), "/member_bot_uids_json", NULL);
        pstMDoc = (NULL != pcMemsJson) ? dm_json_read(pcMemsJson, strlen(pcMemsJson), 32768u, &iErr)
                                       : NULL;
        dm_json_doc_free(pstCDoc);
        if (NULL == pstMDoc)
        {
          dm_json_doc_free(pstDoc);
          return DM_JSON_SYNTAX;
        }
        for (u32MI = 0u; u32MI < 64u; u32MI++)
        {
          char acMPtr[32];
          (void)snprintf(acMPtr, sizeof(acMPtr), "/%u", (unsigned)u32MI);
          if (NULL == dm_json_str(dm_json_doc_root(pstMDoc), acMPtr, NULL))
          {
            break;
          }
          pstC->u32ConvMembersParsed++;
        }
        dm_json_doc_free(pstMDoc);
      }
    }
    dm_json_doc_free(pstDoc);
    pstC->u32DigestsValidated++;
  }
  return DM_OK;
}

static void bf364_chat_sync_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf364_chat_sync_ctx_st *pstC = (bf364_chat_sync_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

typedef struct sess_find_wait
{
  int iPending;
  int iRc;
  bool_t bFound;
  bf_chat_session_ref_st stOut;
} sess_find_wait_st;

static void on_sess_find_cb(dm_in int iRc, dm_in bool_t bFound,
                            dm_in const bf_chat_session_ref_st *pstSess, dm_io void *pvUser)
{
  sess_find_wait_st *pstW = (sess_find_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->bFound = bFound;
  if ((DM_TRUE == bFound) && (NULL != pstSess))
  {
    pstW->stOut = *pstSess;
  }
  pstW->iPending = 0;
}

typedef struct rec_ctx_wait
{
  int iPending;
  int iRc;
  size_t uLen;
  char acBuf[BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u];
} rec_ctx_wait_st;

static void on_rec_ctx_cb(dm_in int iRc, dm_in const char *pcContext, dm_in size_t uLen,
                          dm_io void *pvUser)
{
  rec_ctx_wait_st *pstW = (rec_ctx_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->uLen = uLen;
  if ((NULL != pcContext) && (uLen > 0u))
  {
    size_t uCopy = (uLen < (sizeof(pstW->acBuf) - 1u)) ? uLen : (sizeof(pstW->acBuf) - 1u);
    memcpy(pstW->acBuf, pcContext, uCopy);
    pstW->acBuf[uCopy] = '\0';
  }
  else
  {
    pstW->acBuf[0] = '\0';
  }
  pstW->iPending = 0;
}

static void test_bf277_session_find_recovery_and_handoff(void)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stBW;
  bf_chat_session_ref_st stRef;
  rc_wait_st stRcW;
  sess_find_wait_st stFindW;
  bf_chat_msg_send_in_st stMIn;
  send_wait_st stSendW;
  id_wait_st stIdW;
  rec_ctx_wait_st stRecW;
  char acPre[BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u];
  size_t uPreLen = 0u;

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 1;
  stBIn.pcName = "BF277SessionBot";
  stBIn.pcVendor = "agy";
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW), DM_OK);
  wait_until_zero(&stBW.iPending);
  ASSERT_EQ_INT(stBW.iRc, DM_OK);

  /* 1. upsert + session_find 精确命中 */
  memset(&stRef, 0, sizeof(stRef));
  stRef.i64BotID = stBW.stOut.i64BotID;
  stRef.i64ConvID = stBW.stOut.i64DmConvID;
  (void)snprintf(stRef.acDeviceID, sizeof(stRef.acDeviceID), "local");
  (void)snprintf(stRef.acVendor, sizeof(stRef.acVendor), "agy");
  (void)snprintf(stRef.acNativeSessID, sizeof(stRef.acNativeSessID), "native_bf277_uuid_1");
  (void)snprintf(stRef.acCwdNorm, sizeof(stRef.acCwdNorm), "/work/bf277");
  stRef.bSkipPerms = DM_FALSE;

  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_session_upsert(&stRef, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  memset(&stFindW, 0, sizeof(stFindW));
  stFindW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_session_find(stBW.stOut.i64BotID, stBW.stOut.i64DmConvID, "local", "agy",
                                     on_sess_find_cb, &stFindW),
                DM_OK);
  wait_until_zero(&stFindW.iPending);
  ASSERT_EQ_INT(stFindW.iRc, DM_OK);
  ASSERT_EQ_INT(stFindW.bFound, DM_TRUE);
  ASSERT_EQ_STR(stFindW.stOut.acNativeSessID, "native_bf277_uuid_1");

  /* 2. 写入消息并构建 SQLite 恢复上下文摘要 */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stBW.stOut.i64DmConvID;
  stMIn.pcBodyText = "中文上下文恢复校验 ALPHA_277";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);

  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, stBW.stOut.i64DmConvID,
                                    stBW.stOut.i64BotID, "已收到 ALPHA_277 规划结论", "{}", "done",
                                    on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);

  memset(&stRecW, 0, sizeof(stRecW));
  stRecW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_build_recovery_context(stBW.stOut.i64DmConvID, stBW.stOut.i64BotID, 8u,
                                               1024u, on_rec_ctx_cb, &stRecW),
                DM_OK);
  wait_until_zero(&stRecW.iPending);
  ASSERT_EQ_INT(stRecW.iRc, DM_OK);
  ASSERT_TRUE(stRecW.uLen > 0u);
  ASSERT_TRUE(NULL != strstr(stRecW.acBuf, "[SESSION_RECOVERY_CONTEXT]"));
  ASSERT_TRUE(NULL != strstr(stRecW.acBuf, "ALPHA_277"));

  /* 3. bf_chat_handoff_persist 写入 compaction + 清旧 session_ref + 存下轮前导 */
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_persist(stBW.stOut.i64BotID, stBW.stOut.i64DmConvID, 90000u,
                                        100000u, NULL, on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  ASSERT_TRUE(stIdW.i64ID > 0);

  memset(&stFindW, 0, sizeof(stFindW));
  stFindW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_session_find(stBW.stOut.i64BotID, stBW.stOut.i64DmConvID, "local", "agy",
                                     on_sess_find_cb, &stFindW),
                DM_OK);
  wait_until_zero(&stFindW.iPending);
  ASSERT_EQ_INT(stFindW.bFound, DM_FALSE);

  ASSERT_EQ_INT(bf_chat_take_postcompact_preamble(stBW.stOut.i64BotID, stBW.stOut.i64DmConvID,
                                                  acPre, sizeof(acPre), &uPreLen),
                DM_OK);
  ASSERT_TRUE(uPreLen > 0u);
  ASSERT_TRUE(NULL != strstr(acPre, "handoff_summary"));
  printf("  [PASS] test_bf277_session_find_recovery_and_handoff\n");
}

/* ======================== 测试用例 10：BF-265 / BF-266 统一管道 + 排队撤回合并 + 多键去重
 * ======================== */

static void test_bf265_bf266_ordered_pipe_and_merge(void)
{
  bf_chat_bot_create_in_st stCreateIn;
  bot_create_wait_st stBotW;
  send_wait_st stSendW;
  withdraw_wait_st stWdW;
  msg_list_wait_st stListW;
  dispatch_wait_st stDispW;
  id_wait_st stIdW;
  bf_chat_msg_send_in_st stMsgIn;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;
  int64 i64T1 = 0;
  int64 i64M1 = 0;
  int64 i64M2 = 0;
  int64 i64M3 = 0;
  int64 i64M4 = 0;
  int64 i64SeqPrev = 0;
  uint32 u32I = 0u;
  bool_t bSawCreatedMeta = DM_FALSE;
  bool_t bSawDispatchedPush = DM_FALSE;
  char acExpectedIds[96];

  g_stHook.u32PushCount = 0u;

  memset(&stCreateIn, 0, sizeof(stCreateIn));
  stCreateIn.i64ProjID = 1;
  stCreateIn.pcName = "PipeMergeBot";
  stCreateIn.pcVendor = "agy";
  stCreateIn.pcExecDeviceID = "local";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  ASSERT_EQ_INT(stBotW.iRc, DM_OK);
  i64BotID = stBotW.stOut.i64BotID;
  i64ConvID = stBotW.stOut.i64DmConvID;

  /* 1. T1 进入活跃态，验证 msg_created 推 fed_turn_id 与 created_ms */
  memset(&stMsgIn, 0, sizeof(stMsgIn));
  stMsgIn.i64ConvID = i64ConvID;
  stMsgIn.pcClientMsgID = "bf266-seed-1";
  stMsgIn.pcBodyText = "run initial turn";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_DISPATCHED);
  i64T1 = stSendW.stOut.i64TurnID;
  ASSERT_TRUE(i64T1 > 0);

  /* 2. 忙碌期间连发 4 条 QUEUED：M1(sha+path附件), M2(将被撤回), M3(path与aid重复+新附件),
   * M4(纯附件) */
  memset(&stMsgIn, 0, sizeof(stMsgIn));
  stMsgIn.i64ConvID = i64ConvID;
  stMsgIn.pcClientMsgID = "bf265-q1";
  stMsgIn.pcBodyText = "part one";
  stMsgIn.pcAttachmentsJson =
      "[{\"attachment_id\":\"aid_img1\",\"sha256\":\"1111222233334444\","
      "\"name\":\"img1.png\",\"mime_type\":\"image/png\",\"size_bytes\":256},"
      "{\"attachment_id\":\"aid_vid1\",\"path\":\"/tmp/demo/clip.mp4\","
      "\"name\":\"clip.mp4\",\"mime_type\":\"video/mp4\",\"size_bytes\":4096}]";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
  i64M1 = stSendW.stOut.i64MsgID;

  stMsgIn.pcClientMsgID = "bf265-q2";
  stMsgIn.pcBodyText = "withdraw me before dispatch";
  stMsgIn.pcAttachmentsJson = "[]";
  stMsgIn.i64ReplyToMsgID = i64M1;
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
  i64M2 = stSendW.stOut.i64MsgID;

  stMsgIn.pcClientMsgID = "bf265-q3";
  stMsgIn.pcBodyText = "part three";
  stMsgIn.i64ReplyToMsgID = i64M1;
  stMsgIn.pcAttachmentsJson =
      "[{\"attachment_id\":\"aid_img1\",\"name\":\"img1_alias.png\","
      "\"mime_type\":\"image/png\",\"size_bytes\":256},"
      "{\"attachment_id\":\"aid_vid2\",\"path\":\"/tmp/demo/clip.mp4\","
      "\"name\":\"clip_dup.mp4\",\"mime_type\":\"video/mp4\",\"size_bytes\":4096},"
      "{\"attachment_id\":\"aid_doc1\",\"path\":\"/tmp/demo/spec.pdf\","
      "\"name\":\"spec.pdf\",\"mime_type\":\"application/pdf\",\"size_bytes\":8192}]";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
  i64M3 = stSendW.stOut.i64MsgID;

  stMsgIn.pcClientMsgID = "bf265-q4";
  stMsgIn.pcBodyText = "";
  stMsgIn.i64ReplyToMsgID = 0;
  stMsgIn.pcAttachmentsJson =
      "[{\"attachment_id\":\"aid_note\",\"path\":\"/tmp/demo/note.txt\","
      "\"name\":\"note.txt\",\"mime_type\":\"text/plain\",\"size_bytes\":64}]";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
  i64M4 = stSendW.stOut.i64MsgID;

  /* 3. 发送前撤回 M2，剩余 3 条仍按 conv_seq ASC 排队 */
  memset(&stWdW, 0, sizeof(stWdW));
  stWdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_withdraw(i64ConvID, i64M2, on_withdraw_cb, &stWdW), DM_OK);
  wait_until_zero(&stWdW.iPending);
  ASSERT_EQ_INT(stWdW.iRc, DM_OK);
  ASSERT_EQ_STR(stWdW.acBody, "withdraw me before dispatch");

  memset(&stListW, 0, sizeof(stListW));
  stListW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history(i64ConvID, 0, 20u, on_msg_list_cb, &stListW), DM_OK);
  wait_until_zero(&stListW.iPending);
  {
    int64 ai64Q[8];
    uint32 u32Q = 0u;
    for (uint32 u32K = 0u; (u32K < stListW.u32Count) && (u32Q < 8u); u32K++)
    {
      if (BF_QSTATE_QUEUED == stListW.aeQState[u32K])
      {
        ai64Q[u32Q++] = stListW.ai64IDs[u32K];
      }
    }
    ASSERT_EQ_INT(u32Q, 3);
    ASSERT_EQ_INT(ai64Q[0], i64M1);
    ASSERT_EQ_INT(ai64Q[1], i64M3);
    ASSERT_EQ_INT(ai64Q[2], i64M4);
  }

  /* 4. BF-475: 结束 T1(done) 自动唤醒排空：剩余 3 条合并为 1 个 Turn，多键去重 2 份重复附件 */
  {
    uint32 u32DispBefore = g_stHook.u32DispatchCbCount;
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(
        bf_chat_turn_finish(i64T1, i64ConvID, i64BotID, "T1 reply", "{}", "done", on_id_cb, &stIdW),
        DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);

    for (int iW = 0; (iW < 50) && (g_stHook.u32DispatchCbCount == u32DispBefore); iW++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
    ASSERT_TRUE(g_stHook.i64LastDispatchTurnID > i64T1);
    ASSERT_EQ_INT(g_stHook.u32LastDispatchFedCount, 3);
    ASSERT_EQ_INT(g_stHook.i64LastDispatchFirstMsgID, i64M1);
    ASSERT_EQ_INT(g_stHook.i64LastDispatchLastMsgID, i64M4);
    ASSERT_EQ_INT(g_stHook.ai64LastDispatchFedIDs[0], i64M1);
    ASSERT_EQ_INT(g_stHook.ai64LastDispatchFedIDs[1], i64M3);
    ASSERT_EQ_INT(g_stHook.ai64LastDispatchFedIDs[2], i64M4);
    ASSERT_EQ_INT(g_stHook.u32LastDispatchUniqueAttach, 4);
    ASSERT_EQ_INT(g_stHook.u32LastDispatchDedupSkipped, 2);
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "[1]\npart one"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "part three"));
    ASSERT_TRUE(NULL == strstr(g_stHook.acLastDispatchPrompt, "withdraw me before dispatch"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "img1_alias.png"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "clip_dup.mp4"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "spec.pdf"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "note.txt"));
    stDispW.i64TurnID = g_stHook.i64LastDispatchTurnID;
  }

  /* 5. 验证 TOPIC_MSG 推送携带 fed_turn_id/created_ms 以及 msg_dispatched 批次同步 */
  (void)snprintf(acExpectedIds, sizeof(acExpectedIds), "\"fed_msg_ids\":[%lld,%lld,%lld]",
                 (long long)i64M1, (long long)i64M3, (long long)i64M4);
  for (u32I = 0u; (u32I < g_stHook.u32PushCount) && (u32I < TEST_PUSH_HIST_MAX); u32I++)
  {
    const char *pcJ = g_stHook.aacPushJson[u32I];
    if (BF_CHAT_TOPIC_MSG != g_stHook.au16PushTopic[u32I])
    {
      continue;
    }
    if ((NULL != strstr(pcJ, "\"event\":\"msg_created\"")) &&
        (NULL != strstr(pcJ, "\"fed_turn_id\":")) && (NULL != strstr(pcJ, "\"created_ms\":")))
    {
      bSawCreatedMeta = DM_TRUE;
    }
    if ((NULL != strstr(pcJ, "\"event\":\"msg_dispatched\"")) &&
        (NULL != strstr(pcJ, "\"queue_state\":\"DISPATCHED\"")) &&
        (NULL != strstr(pcJ, acExpectedIds)))
    {
      bSawDispatchedPush = DM_TRUE;
    }
  }
  ASSERT_TRUE(bSawCreatedMeta);
  ASSERT_TRUE(bSawDispatchedPush);

  /* 6. 结束 T2 后校验严格 conv_seq 单调递增且历史不含被撤回的 M2 */
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64ConvID, i64BotID, "T2 merged reply", "{}",
                                    "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);

  memset(&stListW, 0, sizeof(stListW));
  stListW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history(i64ConvID, 0, 50, on_msg_list_cb, &stListW), DM_OK);
  wait_until_zero(&stListW.iPending);
  ASSERT_EQ_INT(stListW.u32Count, 6);
  for (u32I = 0u; u32I < stListW.u32Count; u32I++)
  {
    ASSERT_TRUE(stListW.ai64IDs[u32I] != i64M2);
    ASSERT_TRUE(stListW.ai64Seqs[u32I] > i64SeqPrev);
    i64SeqPrev = stListW.ai64Seqs[u32I];
  }
  ASSERT_EQ_INT(stListW.ai64ReplyTo[stListW.u32Count - 1u], i64M1);
  ASSERT_TRUE(NULL != strstr(stListW.aacCard[stListW.u32Count - 1u], "\"count\":3"));

  /* 7. 全部排队消息均被撤回后唤醒不产生空 Turn */
  (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "local");
  memset(&stMsgIn, 0, sizeof(stMsgIn));
  stMsgIn.i64ConvID = i64ConvID;
  stMsgIn.pcBodyText = "only queued then withdrawn";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMsgIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  g_stHook.acOfflineDev[0] = '\0';
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);

  memset(&stWdW, 0, sizeof(stWdW));
  stWdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_withdraw(i64ConvID, stSendW.stOut.i64MsgID, on_withdraw_cb, &stWdW),
                DM_OK);
  wait_until_zero(&stWdW.iPending);
  ASSERT_EQ_INT(stWdW.iRc, DM_OK);

  memset(&stDispW, 0, sizeof(stDispW));
  stDispW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_wake_dispatch_queued(i64ConvID, i64BotID, on_dispatch_cb, &stDispW), DM_OK);
  wait_until_zero(&stDispW.iPending);
  ASSERT_EQ_INT(stDispW.iRc, DM_OK);
  ASSERT_EQ_INT(stDispW.u32FedCount, 0);
  ASSERT_EQ_INT(stDispW.i64TurnID, 0);

  printf("  [PASS] test_bf265_bf266_ordered_pipe_and_merge\n");
}

typedef struct bf265_sync_verify_ctx
{
  int iPending;
  int iRc;
  int64 i64ConvID;
  int64 i64ExpectedTurnID;
  char aacUids[3][BF_CHAT_UID_CAP];
  int64 ai64Seqs[3];
  int64 i64FollowerQueuedAfter;
  uint32 u32VerifiedDispatched;
  char aacDissolveUids[2][BF_CHAT_UID_CAP];
  uint32 u32VerifiedWithdrawn;
} bf265_sync_verify_ctx_st;

static int bf265_sync_verify_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf265_sync_verify_ctx_st *pstC = (bf265_sync_verify_ctx_st *)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("msg");
  char *apcPayloads[3] = {NULL, NULL, NULL};
  dm_stmt_st *pstS = NULL;
  uint32 u32I = 0u;
  int iErr = DM_OK;
  int iRc = DM_OK;

  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfSerialize) || (NULL == pstEnt->stReg.pfApply))
  {
    return DM_NOT_FOUND;
  }

  /* 1. 导出主机排空合并后的 3 条 msg sync payload，断言含 DISPATCHED + fed_turn_id + conv_seq */
  for (u32I = 0u; u32I < 3u; u32I++)
  {
    dm_json_doc_t *pstDoc = NULL;
    const dm_json_val_t *pstR = NULL;
    iRc = pstEnt->stReg.pfSerialize(pstDb, pstC->aacUids[u32I], &apcPayloads[u32I],
                                    pstEnt->stReg.pvCtx);
    if ((DM_OK != iRc) || (NULL == apcPayloads[u32I]))
    {
      iRc = (DM_OK != iRc) ? iRc : DM_IO;
      goto cleanup;
    }
    pstDoc = dm_json_read(apcPayloads[u32I], strlen(apcPayloads[u32I]), 65536u, &iErr);
    if (NULL == pstDoc)
    {
      iRc = DM_JSON_SYNTAX;
      goto cleanup;
    }
    pstR = dm_json_doc_root(pstDoc);
    if ((0 != strcmp(dm_json_str(pstR, "/queue_state", ""), "DISPATCHED")) ||
        (dm_json_int(pstR, "/fed_turn_id", 0) != pstC->i64ExpectedTurnID) ||
        (dm_json_int(pstR, "/conv_seq", 0) != pstC->ai64Seqs[u32I]))
    {
      dm_json_doc_free(pstDoc);
      iRc = DM_INVALID;
      goto cleanup;
    }
    dm_json_doc_free(pstDoc);
  }

  /* 2. 模拟从机 SQLite 仍滞留在旧 QUEUED(fed_turn_id=0) 状态，回放 3 条 delta 后 0 条残留 QUEUED */
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_msg SET queue_state='QUEUED', fed_turn_id=0 "
                   "WHERE conv_id=?1 AND msg_uid IN (?2, ?3, ?4);",
                   &pstS);
  if (DM_OK != iRc)
  {
    goto cleanup;
  }
  (void)dm_db_bind_int64(pstS, 1, pstC->i64ConvID);
  (void)dm_db_bind_text(pstS, 2, pstC->aacUids[0], -1);
  (void)dm_db_bind_text(pstS, 3, pstC->aacUids[1], -1);
  (void)dm_db_bind_text(pstS, 4, pstC->aacUids[2], -1);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  pstS = NULL;
  if (DM_OK != iRc)
  {
    goto cleanup;
  }

  for (u32I = 0u; u32I < 3u; u32I++)
  {
    iRc = pstEnt->stReg.pfApply(pstDb, pstC->aacUids[u32I], apcPayloads[u32I], pstEnt->stReg.pvCtx);
    if (DM_OK != iRc)
    {
      goto cleanup;
    }
  }

  iRc = dm_db_prep(
      pstDb, "SELECT COUNT(1) FROM chat_msg WHERE conv_id=?1 AND queue_state='QUEUED';", &pstS);
  if (DM_OK != iRc)
  {
    goto cleanup;
  }
  (void)dm_db_bind_int64(pstS, 1, pstC->i64ConvID);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstC->i64FollowerQueuedAfter = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  pstS = NULL;

  for (u32I = 0u; u32I < 3u; u32I++)
  {
    iRc = dm_db_prep(
        pstDb, "SELECT queue_state, fed_turn_id, conv_seq FROM chat_msg WHERE msg_uid=?1;", &pstS);
    if (DM_OK != iRc)
    {
      goto cleanup;
    }
    (void)dm_db_bind_text(pstS, 1, pstC->aacUids[u32I], -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      if ((0 == strcmp(dm_db_col_text(pstS, 0), "DISPATCHED")) &&
          (dm_db_col_int64(pstS, 1) == pstC->i64ExpectedTurnID) &&
          (dm_db_col_int64(pstS, 2) == pstC->ai64Seqs[u32I]))
      {
        pstC->u32VerifiedDispatched++;
      }
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }

  /* 3. 验证群解散退队消息同样序列化为 WITHDRAWN */
  for (u32I = 0u; u32I < 2u; u32I++)
  {
    char *pcJson = NULL;
    dm_json_doc_t *pstDoc = NULL;
    iRc =
        pstEnt->stReg.pfSerialize(pstDb, pstC->aacDissolveUids[u32I], &pcJson, pstEnt->stReg.pvCtx);
    if ((DM_OK != iRc) || (NULL == pcJson))
    {
      iRc = (DM_OK != iRc) ? iRc : DM_IO;
      goto cleanup;
    }
    pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
    dm_free_tag(pcJson);
    if (NULL == pstDoc)
    {
      iRc = DM_JSON_SYNTAX;
      goto cleanup;
    }
    if (0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/queue_state", ""), "WITHDRAWN"))
    {
      pstC->u32VerifiedWithdrawn++;
    }
    dm_json_doc_free(pstDoc);
  }

cleanup:
  for (u32I = 0u; u32I < 3u; u32I++)
  {
    if (NULL != apcPayloads[u32I])
    {
      dm_free_tag(apcPayloads[u32I]);
    }
  }
  return iRc;
}

static void bf265_sync_verify_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf265_sync_verify_ctx_st *pstC = (bf265_sync_verify_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static void test_bf265_sync_dispatch_clears_follower_queue(void)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stBW;
  bf_chat_conv_create_in_st stCIn;
  bf_chat_msg_send_in_st stMIn;
  send_wait_st stSendW;
  id_wait_st stIdW;
  rc_wait_st stRcW;
  bf265_sync_verify_ctx_st stV;
  bf__sync_entity_st *pstMsgEnt = NULL;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;
  int64 i64GrpConvID = 0;
  int64 i64T1 = 0;
  int64 ai64Mem[1];
  uint32 u32I = 0u;

  memset(&stV, 0, sizeof(stV));
  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 1;
  stBIn.pcName = "BF265SyncQueueBot";
  stBIn.pcVendor = "agy";
  stBIn.pcExecDeviceID = "local";
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW), DM_OK);
  wait_until_zero(&stBW.iPending);
  ASSERT_EQ_INT(stBW.iRc, DM_OK);
  i64BotID = stBW.stOut.i64BotID;
  i64ConvID = stBW.stOut.i64DmConvID;
  stV.i64ConvID = i64ConvID;

  /* 1. 占用 T1 后连续排队 3 条消息 */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64ConvID;
  stMIn.pcBodyText = "bf265 sync busy turn";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  i64T1 = stSendW.stOut.i64TurnID;
  ASSERT_TRUE(i64T1 > 0);

  for (u32I = 0u; u32I < 3u; u32I++)
  {
    char acTxt[32];
    (void)snprintf(acTxt, sizeof(acTxt), "bf265 sync queued %u", (unsigned)u32I);
    stMIn.pcBodyText = acTxt;
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    ASSERT_EQ_INT(stSendW.iRc, DM_OK);
    ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
    ASSERT_TRUE('\0' != stSendW.stOut.acMsgUID[0]);
    (void)snprintf(stV.aacUids[u32I], BF_CHAT_UID_CAP, "%s", stSendW.stOut.acMsgUID);
    stV.ai64Seqs[u32I] = stSendW.stOut.i64ConvSeq;
  }

  /* 2. BF-475: 结束 T1(done) 自动排空合并 3 条 -> 必为全部 3 条触发 sync delta */
  {
    uint32 u32DispBefore = g_stHook.u32DispatchCbCount;
    g_stHook.u32SyncMsgCount = 0u;
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(
        bf_chat_turn_finish(i64T1, i64ConvID, i64BotID, "T1 done", "{}", "done", on_id_cb, &stIdW),
        DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);

    for (int iW = 0; (iW < 50) && (g_stHook.u32DispatchCbCount == u32DispBefore); iW++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
    ASSERT_EQ_INT(g_stHook.u32LastDispatchFedCount, 3);
    ASSERT_TRUE(g_stHook.i64LastDispatchTurnID > i64T1);
    stV.i64ExpectedTurnID = g_stHook.i64LastDispatchTurnID;
    /* 1 条 bot reply + 3 条 DISPATCHED msg delta */
    ASSERT_TRUE(g_stHook.u32SyncMsgCount >= 3u);
    for (u32I = 0u; u32I < 3u; u32I++)
    {
      bool_t bFoundUid = DM_FALSE;
      uint32 u32S = 0u;
      for (u32S = 0u; (u32S < g_stHook.u32SyncMsgCount) && (u32S < TEST_SYNC_HIST_MAX); u32S++)
      {
        if (0 == strcmp(g_stHook.aacSyncMsgUIDs[u32S], stV.aacUids[u32I]))
        {
          bFoundUid = DM_TRUE;
          break;
        }
      }
      ASSERT_TRUE(bFoundUid);
    }
  }

  /* 3. 群解散退队（QUEUED -> WITHDRAWN）同样触发 2 条 msg sync delta */
  ai64Mem[0] = i64BotID;
  memset(&stCIn, 0, sizeof(stCIn));
  stCIn.i64ProjID = 1;
  stCIn.pcKind = "named_group";
  stCIn.pcTitle = "BF265DissolveSyncGroup";
  stCIn.pi64MemberBotIDs = ai64Mem;
  stCIn.u32MemberCount = 1u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64GrpConvID = stIdW.i64ID;

  (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "local");
  for (u32I = 0u; u32I < 2u; u32I++)
  {
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = i64GrpConvID;
    stMIn.i64TargetBotID = i64BotID;
    stMIn.pcBodyText = (0u == u32I) ? "dissolve q1" : "dissolve q2";
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    ASSERT_EQ_INT(stSendW.iRc, DM_OK);
    ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);
    (void)snprintf(stV.aacDissolveUids[u32I], BF_CHAT_UID_CAP, "%s", stSendW.stOut.acMsgUID);
  }
  g_stHook.acOfflineDev[0] = '\0';

  g_stHook.u32SyncMsgCount = 0u;
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_dissolve(i64GrpConvID, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);
  ASSERT_EQ_INT(g_stHook.u32SyncMsgCount, 2);
  ASSERT_EQ_STR(g_stHook.aacSyncMsgUIDs[0], stV.aacDissolveUids[0]);
  ASSERT_EQ_STR(g_stHook.aacSyncMsgUIDs[1], stV.aacDissolveUids[1]);

  /* 4. 验证 sync 序列化与从机 apply 全链路：0 幽灵 QUEUED，fed_turn_id 一致，且触发 UI sync 刷新 */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);
  bf_chat__sync_register();

  stV.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf265_sync_verify_db_job, bf265_sync_verify_db_done, &stV), DM_OK);
  wait_until_zero(&stV.iPending);
  ASSERT_EQ_INT(stV.iRc, DM_OK);
  ASSERT_EQ_INT(stV.i64FollowerQueuedAfter, 0);
  ASSERT_EQ_INT(stV.u32VerifiedDispatched, 3);
  ASSERT_EQ_INT(stV.u32VerifiedWithdrawn, 2);

  pstMsgEnt = sync__find_entity("msg");
  ASSERT_TRUE((NULL != pstMsgEnt) && (NULL != pstMsgEnt->stReg.pfAfterCommit));
  g_stHook.u16LastPushTopic = 0u;
  g_stHook.acLastPushJson[0] = '\0';
  pstMsgEnt->stReg.pfAfterCommit(3u, pstMsgEnt->stReg.pvCtx);
  ASSERT_EQ_INT(g_stHook.u16LastPushTopic, BF_CHAT_TOPIC_MSG);
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"event\":\"sync\""));

  bf_svc_sync_fini();
  printf("  [PASS] test_bf265_sync_dispatch_clears_follower_queue\n");
}

typedef struct bf385_sync_chk
{
  int iPending;
  int iRc;
  char acOrigUid[BF_CHAT_UID_CAP];
  char acCloneUid[BF_CHAT_UID_CAP];
  char acSerJson[2048];
} bf385_sync_chk_st;

static int bf385_sync_chk_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf385_sync_chk_st *pstC = (bf385_sync_chk_st *)pvUser;
  bf__sync_entity_st *pstMsgEnt = sync__find_entity("msg");
  char *pcJson = NULL;
  int iRc = DM_OK;

  if ((NULL == pstMsgEnt) || (NULL == pstMsgEnt->stReg.pfSerialize) ||
      (NULL == pstMsgEnt->stReg.pfApply))
  {
    return DM_NOT_FOUND;
  }
  iRc = pstMsgEnt->stReg.pfSerialize(pstDb, pstC->acOrigUid, &pcJson, pstMsgEnt->stReg.pvCtx);
  if ((DM_OK != iRc) || (NULL == pcJson))
  {
    return (DM_OK != iRc) ? iRc : DM_IO;
  }
  (void)snprintf(pstC->acSerJson, sizeof(pstC->acSerJson), "%s", pcJson);
  /* 模拟从机节点把序列化 JSON 写入新 msg_uid（同 conv）并验证 thinking_text / thinking_ms 保留 */
  iRc = pstMsgEnt->stReg.pfApply(pstDb, pstC->acCloneUid, pcJson, pstMsgEnt->stReg.pvCtx);
  dm_json_free(pcJson);
  return iRc;
}

static void bf385_sync_chk_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf385_sync_chk_st *pstC = (bf385_sync_chk_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static void test_bf385_thinking_persist_and_sync(void)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stBotW;
  bf_chat_msg_send_in_st stMIn;
  send_wait_st stSendW;
  id_wait_st stFinW;
  msg_list_wait_st stHistW;
  bf385_sync_chk_st stSChk;
  uint32 u32I = 0u;
  bool_t bFoundOrig = DM_FALSE;
  bool_t bFoundClone = DM_FALSE;

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 1;
  stBIn.pcName = "BF385_ThinkBot";
  stBIn.pcVendor = "claude";
  stBIn.pcModel = "sonnet";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  ASSERT_EQ_INT(stBotW.iRc, DM_OK);

  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stBotW.stOut.i64DmConvID;
  stMIn.pcBodyText = "Explain BF-385 thinking persistence";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_TRUE(stSendW.stOut.i64TurnID > 0);

  g_stHook.acLastPushJson[0] = '\0';
  memset(&stFinW, 0, sizeof(stFinW));
  stFinW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish_ex(stSendW.stOut.i64TurnID, stBotW.stOut.i64DmConvID,
                                       stBotW.stOut.i64BotID, "Here is the final reply.",
                                       "Step 1: check timestamps.\nStep 2: verify dedup.", 3420,
                                       "{}", "done", on_id_cb, &stFinW),
                DM_OK);
  wait_until_zero(&stFinW.iPending);
  ASSERT_EQ_INT(stFinW.iRc, DM_OK);
  ASSERT_TRUE(stFinW.i64ID > 0);
  ASSERT_TRUE('\0' != stFinW.acUid[0]);

  /* 1. 验证持久化读回（chat.msg.history）包含 thinking_text 与 thinking_ms */
  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history(stBotW.stOut.i64DmConvID, 0, 20u, on_msg_list_cb, &stHistW),
                DM_OK);
  wait_until_zero(&stHistW.iPending);
  ASSERT_EQ_INT(stHistW.iRc, DM_OK);
  for (u32I = 0u; u32I < stHistW.u32Count; u32I++)
  {
    if (stHistW.ai64IDs[u32I] == stFinW.i64ID)
    {
      ASSERT_EQ_STR(stHistW.aacBody[u32I], "Here is the final reply.");
      ASSERT_EQ_STR(stHistW.aacThinking[u32I], "Step 1: check timestamps.\nStep 2: verify dedup.");
      ASSERT_EQ_INT(stHistW.ai64ThinkingMs[u32I], 3420);
      bFoundOrig = DM_TRUE;
    }
  }
  ASSERT_TRUE(bFoundOrig);

  /* 2. 验证 M3 集群同步序列化与回放完整保留 thinking_text 与 thinking_ms */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);
  bf_chat__sync_register();

  memset(&stSChk, 0, sizeof(stSChk));
  stSChk.iPending = 1;
  (void)snprintf(stSChk.acOrigUid, sizeof(stSChk.acOrigUid), "%s", stFinW.acUid);
  (void)snprintf(stSChk.acCloneUid, sizeof(stSChk.acCloneUid), "msg_bf385_synced_clone");
  ASSERT_EQ_INT(dm_db_submit(bf385_sync_chk_db_job, bf385_sync_chk_db_done, &stSChk), DM_OK);
  wait_until_zero(&stSChk.iPending);
  ASSERT_EQ_INT(stSChk.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stSChk.acSerJson, "\"thinking_text\":"));
  ASSERT_TRUE(NULL != strstr(stSChk.acSerJson, "\"thinking_ms\":3420"));

  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history(stBotW.stOut.i64DmConvID, 0, 20u, on_msg_list_cb, &stHistW),
                DM_OK);
  wait_until_zero(&stHistW.iPending);
  for (u32I = 0u; u32I < stHistW.u32Count; u32I++)
  {
    if ((stHistW.ai64IDs[u32I] != stFinW.i64ID) &&
        (0 ==
         strcmp(stHistW.aacThinking[u32I], "Step 1: check timestamps.\nStep 2: verify dedup.")) &&
        (3420 == stHistW.ai64ThinkingMs[u32I]))
    {
      bFoundClone = DM_TRUE;
    }
  }
  ASSERT_TRUE(bFoundClone);
  bf_svc_sync_fini();
  printf("  [PASS] test_bf385_thinking_persist_and_sync\n");
}

typedef struct closeout_role_list_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  bf_chat_role_st astRoles[16];
} closeout_role_list_wait_st;

static void on_closeout_role_list_cb(dm_in int iRc, dm_in const bf_chat_role_st *pastRoles,
                                     dm_in uint32 u32Count, dm_io void *pvUser)
{
  closeout_role_list_wait_st *pstW = (closeout_role_list_wait_st *)pvUser;
  uint32 u32N = (u32Count < 16u) ? u32Count : 16u;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  if ((NULL != pastRoles) && (u32N > 0u))
  {
    memcpy(pstW->astRoles, pastRoles, (size_t)u32N * sizeof(bf_chat_role_st));
  }
  pstW->iPending--;
}

static void test_mac_p0p1_closeout_chat_regressions(void)
{
  bf_chat_role_st stRoleIn;
  id_wait_st stRoleW;
  closeout_role_list_wait_st stRoleListW;
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stSrcBotW, stForkBotW;
  bf_chat_bot_update_in_st stUpd;
  bot_get_wait_st stGetW;
  mem_wait_st stMemW;
  bf_chat_session_ref_st stSessIn;
  rc_wait_st stRcW;
  sess_wait_st stSessW;
  int64 i64ProjID = 77;
  int64 i64RoleID = 0;
  int64 i64ForkRoleID = 0;
  uint32 u32I = 0u;
  bool_t bFoundOrig = DM_FALSE;
  bool_t bFoundFork = DM_FALSE;

  /* 1. Bot create/update 持久化 role_name 并支持空字符串清空 */
  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = i64ProjID;
  stBIn.pcName = "CloseoutBot";
  stBIn.pcRole = "后端架构师";
  stBIn.pcVendor = "claude";
  memset(&stSrcBotW, 0, sizeof(stSrcBotW));
  stSrcBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stSrcBotW), DM_OK);
  wait_until_zero(&stSrcBotW.iPending);
  ASSERT_EQ_INT(stSrcBotW.iRc, DM_OK);

  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_get(stSrcBotW.stOut.i64BotID, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_OK);
  ASSERT_EQ_STR(stGetW.stBot.acRole, "后端架构师");

  memset(&stUpd, 0, sizeof(stUpd));
  stUpd.i64BotID = stSrcBotW.stOut.i64BotID;
  stUpd.u32BotMask = BF_BOT_UPD_ROLE_NAME;
  stUpd.pcRole = "核心开发";
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_update(&stUpd, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_OK);
  ASSERT_EQ_STR(stGetW.stBot.acRole, "核心开发");
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"role\":\"核心开发\""));

  stUpd.pcRole = "";
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_update(&stUpd, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_OK);
  ASSERT_EQ_STR(stGetW.stBot.acRole, "");

  /* 2. chat_role 更新区分 bKeepExistingPrompt=DM_TRUE(保留原值) vs role_prompt=""(显式清空) */
  memset(&stRoleIn, 0, sizeof(stRoleIn));
  stRoleIn.i64ProjID = i64ProjID;
  (void)snprintf(stRoleIn.acName, sizeof(stRoleIn.acName), "原角色");
  (void)snprintf(stRoleIn.acRolePrompt, sizeof(stRoleIn.acRolePrompt), "保持严格代码风格");
  memset(&stRoleW, 0, sizeof(stRoleW));
  stRoleW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_role_upsert(&stRoleIn, on_id_cb, &stRoleW), DM_OK);
  wait_until_zero(&stRoleW.iPending);
  ASSERT_EQ_INT(stRoleW.iRc, DM_OK);
  i64RoleID = stRoleW.i64ID;

  stRoleIn.i64ID = i64RoleID;
  (void)snprintf(stRoleIn.acName, sizeof(stRoleIn.acName), "改名不清空");
  stRoleIn.acRolePrompt[0] = '\0';
  stRoleIn.bKeepExistingPrompt = DM_TRUE;
  memset(&stRoleW, 0, sizeof(stRoleW));
  stRoleW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_role_upsert(&stRoleIn, on_id_cb, &stRoleW), DM_OK);
  wait_until_zero(&stRoleW.iPending);
  ASSERT_EQ_INT(stRoleW.iRc, DM_OK);

  memset(&stRoleListW, 0, sizeof(stRoleListW));
  stRoleListW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_role_list(i64ProjID, on_closeout_role_list_cb, &stRoleListW), DM_OK);
  wait_until_zero(&stRoleListW.iPending);
  ASSERT_EQ_INT(stRoleListW.iRc, DM_OK);
  ASSERT_EQ_INT(stRoleListW.u32Count, 1);
  ASSERT_EQ_STR(stRoleListW.astRoles[0].acName, "改名不清空");
  ASSERT_EQ_STR(stRoleListW.astRoles[0].acRolePrompt, "保持严格代码风格");

  stRoleIn.acRolePrompt[0] = '\0';
  stRoleIn.bKeepExistingPrompt = DM_FALSE;
  memset(&stRoleW, 0, sizeof(stRoleW));
  stRoleW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_role_upsert(&stRoleIn, on_id_cb, &stRoleW), DM_OK);
  wait_until_zero(&stRoleW.iPending);
  ASSERT_EQ_INT(stRoleW.iRc, DM_OK);

  memset(&stRoleListW, 0, sizeof(stRoleListW));
  stRoleListW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_role_list(i64ProjID, on_closeout_role_list_cb, &stRoleListW), DM_OK);
  wait_until_zero(&stRoleListW.iPending);
  ASSERT_EQ_STR(stRoleListW.astRoles[0].acRolePrompt, "");

  /* 3. i64ForkFromBotID 原子复制 chat_mem_bot + 克隆独立 chat_role + 继承 role_name + 0 session */
  (void)snprintf(stRoleIn.acRolePrompt, sizeof(stRoleIn.acRolePrompt), "原始角色提示词");
  stRoleIn.bKeepExistingPrompt = DM_FALSE;
  memset(&stRoleW, 0, sizeof(stRoleW));
  stRoleW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_role_upsert(&stRoleIn, on_id_cb, &stRoleW), DM_OK);
  wait_until_zero(&stRoleW.iPending);
  ASSERT_EQ_INT(stRoleW.iRc, DM_OK);

  memset(&stUpd, 0, sizeof(stUpd));
  stUpd.i64BotID = stSrcBotW.stOut.i64BotID;
  stUpd.u32BotMask = BF_BOT_UPD_ROLE | BF_BOT_UPD_ROLE_NAME;
  stUpd.i64RoleID = i64RoleID;
  stUpd.pcRole = "安全审计专家";
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_update(&stUpd, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_OK);

  memset(&stMemW, 0, sizeof(stMemW));
  stMemW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_mem_set("bot", stSrcBotW.stOut.i64BotID, "私有记忆_分叉必带",
                                strlen("私有记忆_分叉必带"), DM_FALSE, i64ProjID, 0, on_mem_cb,
                                &stMemW),
                DM_OK);
  wait_until_zero(&stMemW.iPending);
  ASSERT_EQ_INT(stMemW.iRc, DM_OK);

  memset(&stSessIn, 0, sizeof(stSessIn));
  stSessIn.i64BotID = stSrcBotW.stOut.i64BotID;
  stSessIn.i64ConvID = stSrcBotW.stOut.i64DmConvID;
  (void)snprintf(stSessIn.acDeviceID, sizeof(stSessIn.acDeviceID), "dev_local");
  (void)snprintf(stSessIn.acVendor, sizeof(stSessIn.acVendor), "claude");
  (void)snprintf(stSessIn.acNativeSessID, sizeof(stSessIn.acNativeSessID), "src-native-sess-1");
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_session_upsert(&stSessIn, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = i64ProjID;
  stBIn.pcName = "CloseoutBot（分叉）";
  stBIn.pcVendor = "claude";
  stBIn.i64ForkFromBotID = stSrcBotW.stOut.i64BotID;
  memset(&stForkBotW, 0, sizeof(stForkBotW));
  stForkBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stForkBotW), DM_OK);
  wait_until_zero(&stForkBotW.iPending);
  ASSERT_EQ_INT(stForkBotW.iRc, DM_OK);
  ASSERT_TRUE(stForkBotW.stOut.i64RoleID > 0);
  ASSERT_TRUE(stForkBotW.stOut.i64RoleID != i64RoleID);
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"role_id\":"));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"role\":\"安全审计专家\""));

  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_get(stForkBotW.stOut.i64BotID, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_STR(stGetW.stBot.acRole, "安全审计专家");
  ASSERT_EQ_INT(stGetW.stBot.i64RoleID, stForkBotW.stOut.i64RoleID);
  i64ForkRoleID = stGetW.stBot.i64RoleID;

  /* 改分叉 Bot 的 Role Prompt 绝不串改原 Bot 的 Role */
  memset(&stRoleIn, 0, sizeof(stRoleIn));
  stRoleIn.i64ID = i64ForkRoleID;
  stRoleIn.i64ProjID = i64ProjID;
  (void)snprintf(stRoleIn.acName, sizeof(stRoleIn.acName), "分叉角色");
  (void)snprintf(stRoleIn.acRolePrompt, sizeof(stRoleIn.acRolePrompt), "仅改分叉提示词");
  memset(&stRoleW, 0, sizeof(stRoleW));
  stRoleW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_role_upsert(&stRoleIn, on_id_cb, &stRoleW), DM_OK);
  wait_until_zero(&stRoleW.iPending);
  ASSERT_EQ_INT(stRoleW.iRc, DM_OK);

  memset(&stRoleListW, 0, sizeof(stRoleListW));
  stRoleListW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_role_list(i64ProjID, on_closeout_role_list_cb, &stRoleListW), DM_OK);
  wait_until_zero(&stRoleListW.iPending);
  for (u32I = 0u; u32I < stRoleListW.u32Count; u32I++)
  {
    if (stRoleListW.astRoles[u32I].i64ID == i64RoleID)
    {
      ASSERT_EQ_STR(stRoleListW.astRoles[u32I].acRolePrompt, "原始角色提示词");
      bFoundOrig = DM_TRUE;
    }
    if (stRoleListW.astRoles[u32I].i64ID == i64ForkRoleID)
    {
      ASSERT_EQ_STR(stRoleListW.astRoles[u32I].acRolePrompt, "仅改分叉提示词");
      bFoundFork = DM_TRUE;
    }
  }
  ASSERT_TRUE(bFoundOrig && bFoundFork);

  memset(&stMemW, 0, sizeof(stMemW));
  stMemW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_mem_get("bot", stForkBotW.stOut.i64BotID, on_mem_cb, &stMemW), DM_OK);
  wait_until_zero(&stMemW.iPending);
  ASSERT_EQ_INT(stMemW.iRc, DM_OK);
  ASSERT_EQ_STR(stMemW.acHead, "私有记忆_分叉必带");

  memset(&stSessW, 0, sizeof(stSessW));
  stSessW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_session_list(stForkBotW.stOut.i64BotID, on_sess_cb, &stSessW), DM_OK);
  wait_until_zero(&stSessW.iPending);
  ASSERT_EQ_INT(stSessW.u32Count, 0);
  printf("  [PASS] test_mac_p0p1_closeout_chat_regressions\n");
}

typedef struct bf475_hist_ex_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  bf_chat_conv_telemetry_st stTel;
  char aacSender[16][16];
  char aacBody[16][128];
  char aacCard[16][128];
} bf475_hist_ex_wait_st;

static void bf475_on_hist_ex_cb(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs,
                                dm_in uint32 u32Count, dm_in bool_t bHasMore,
                                dm_in const bf_chat_conv_telemetry_st *pstTelOpt,
                                dm_io void *pvUser)
{
  bf475_hist_ex_wait_st *pstW = (bf475_hist_ex_wait_st *)pvUser;
  uint32 u32I = 0u;
  (void)bHasMore;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  if (NULL != pstTelOpt)
  {
    pstW->stTel = *pstTelOpt;
  }
  for (u32I = 0u; (u32I < u32Count) && (u32I < 16u); u32I++)
  {
    (void)snprintf(pstW->aacSender[u32I], sizeof(pstW->aacSender[0]), "%s",
                   pastMsgs[u32I].acSenderType);
    (void)snprintf(pstW->aacBody[u32I], sizeof(pstW->aacBody[0]), "%s",
                   (NULL != pastMsgs[u32I].pcBodyText) ? pastMsgs[u32I].pcBodyText : "");
    (void)snprintf(pstW->aacCard[u32I], sizeof(pstW->aacCard[0]), "%s",
                   (NULL != pastMsgs[u32I].pcCardJson) ? pastMsgs[u32I].pcCardJson : "{}");
  }
  pstW->iPending--;
}

static uint32 g_u32Bf475SteerCnt = 0u;
static char g_acBf475LastSteerPrompt[256];
static uint32 g_u32Bf475InterruptCnt = 0u;
static int64 g_i64Bf475InterruptMsgID = 0;

static bool_t bf475_hook_can_steer(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                   dm_in const char *pcVendorOpt, dm_io void *pvUser)
{
  (void)i64BotID;
  (void)i64ConvID;
  (void)pvUser;
  if ((NULL != pcVendorOpt) &&
      ((0 == strcmp(pcVendorOpt, "agy")) || (0 == strcmp(pcVendorOpt, "claude")) ||
       (0 == strcmp(pcVendorOpt, "codex")) || (0 == strcmp(pcVendorOpt, "opencode"))))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static int bf475_hook_on_steer(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  (void)pvUser;
  g_u32Bf475SteerCnt++;
  if ((NULL != pstDisp) && (NULL != pstDisp->pcMergedPrompt))
  {
    (void)snprintf(g_acBf475LastSteerPrompt, sizeof(g_acBf475LastSteerPrompt), "%s",
                   pstDisp->pcMergedPrompt);
  }
  return DM_OK;
}

static bool_t g_bBf475InterruptResumeOld = DM_FALSE;

static int bf475_hook_on_interrupt(dm_in int64 i64TurnID, dm_in int64 i64BotID,
                                   dm_in int64 i64ConvID, dm_in int64 i64MsgID,
                                   dm_in bool_t bResumeOldConv, dm_io void *pvUser)
{
  (void)i64TurnID;
  (void)i64BotID;
  (void)i64ConvID;
  (void)pvUser;
  g_u32Bf475InterruptCnt++;
  g_i64Bf475InterruptMsgID = i64MsgID;
  g_bBf475InterruptResumeOld = bResumeOldConv;
  return DM_OK;
}

static void test_bf475_steer_and_queue_safety(void)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stAgyW;
  bot_create_wait_st stDsW;
  bf_chat_msg_send_in_st stMIn;
  send_wait_st stSW1, stSW2, stSW3;
  id_wait_st stIdW;
  bf475_hist_ex_wait_st stHexW;
  bf_biz_chat_hooks_st stSavedHooks = g_stBfChatMgr.stHooks;
  uint32 u32DispBefore = 0u;
  bool_t bSawSegReset = DM_FALSE;
  uint32 u32I = 0u;

  /* 创建 agy（原生 steer）与 deepseek（非原生 steer）两个 Bot */
  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 4;
  stBIn.pcName = "BF475AgyBot";
  stBIn.pcVendor = "agy";
  stBIn.pcModel = "gemini-4-neon-high";
  stBIn.pcPermMode = "default";
  memset(&stAgyW, 0, sizeof(stAgyW));
  stAgyW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stAgyW), DM_OK);
  wait_until_zero(&stAgyW.iPending);
  ASSERT_EQ_INT(stAgyW.iRc, DM_OK);

  stBIn.pcName = "BF475DeepSeekBot";
  stBIn.pcVendor = "deepseek";
  stBIn.pcModel = "deepseek-reasoner";
  memset(&stDsW, 0, sizeof(stDsW));
  stDsW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stDsW), DM_OK);
  wait_until_zero(&stDsW.iPending);
  ASSERT_EQ_INT(stDsW.iRc, DM_OK);

  /* 1. 队列安全状态机：error 终态安全暂停 QUEUED，绝不自动误发；history_ex 返
   * last_turn_status="error" */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stDsW.stOut.i64DmConvID;
  stMIn.pcBodyText = "turn1 will fail";
  memset(&stSW1, 0, sizeof(stSW1));
  stSW1.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW1), DM_OK);
  wait_until_zero(&stSW1.iPending);
  ASSERT_EQ_INT(stSW1.iRc, DM_OK);
  ASSERT_EQ_STR(stSW1.stOut.acActualDeliveryMode, "immediate");

  (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "local");
  stMIn.pcBodyText = "queued_a";
  memset(&stSW2, 0, sizeof(stSW2));
  stSW2.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW2), DM_OK);
  wait_until_zero(&stSW2.iPending);
  ASSERT_EQ_INT(stSW2.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ_STR(stSW2.stOut.acActualDeliveryMode, "queued");

  stMIn.pcBodyText = "queued_b";
  memset(&stSW3, 0, sizeof(stSW3));
  stSW3.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW3), DM_OK);
  wait_until_zero(&stSW3.iPending);
  g_stHook.acOfflineDev[0] = '\0';
  ASSERT_EQ_INT(stSW3.stOut.eQueueState, BF_QSTATE_QUEUED);

  u32DispBefore = g_stHook.u32DispatchCbCount;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSW1.stOut.i64TurnID, stDsW.stOut.i64DmConvID,
                                    stDsW.stOut.i64BotID, "[ACP Error] boom", "{}", "error",
                                    on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  for (int iW = 0; iW < 20; iW++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore);

  memset(&stHexW, 0, sizeof(stHexW));
  stHexW.iPending = 1;
  ASSERT_EQ_INT(
      bf_chat_msg_history_ex(stDsW.stOut.i64DmConvID, 0, 20, bf475_on_hist_ex_cb, &stHexW), DM_OK);
  wait_until_zero(&stHexW.iPending);
  ASSERT_EQ_STR(stHexW.stTel.acLastTurnStatus, "error");

  /* 2. BF-622 F-1b: 单条公开 API bf_chat_dispatch_single_msg 仅派发 stSW2，stSW3 仍留 QUEUED */
  u32DispBefore = g_stHook.u32DispatchCbCount;
  ASSERT_EQ_INT(bf_chat_dispatch_single_msg(stDsW.stOut.i64DmConvID, stDsW.stOut.i64BotID,
                                            stSW2.stOut.i64MsgID, NULL, NULL),
                DM_OK);
  for (int iW = 0; (iW < 50) && (g_stHook.u32DispatchCbCount == u32DispBefore); iW++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "queued_a"));

  /* 撤回 stSW3，保持队列干净以便下方测试 immediate 发送 */
  {
    withdraw_wait_st stWd;
    memset(&stWd, 0, sizeof(stWd));
    stWd.iPending = 1;
    ASSERT_EQ_INT(
        bf_chat_msg_withdraw(stDsW.stOut.i64DmConvID, stSW3.stOut.i64MsgID, on_withdraw_cb, &stWd),
        DM_OK);
    wait_until_zero(&stWd.iPending);
    ASSERT_EQ_INT(stWd.iRc, DM_OK);
  }

  /* 模拟核心重启僵尸回收（interrupted）并校验 last_turn_status="interrupted" */
  dm_set_init_phase(DM_TRUE);
  bf_chat__recover_zombies_init(dm_db_init_handle(), "local");
  dm_set_init_phase(DM_FALSE);
  memset(&stHexW, 0, sizeof(stHexW));
  stHexW.iPending = 1;
  ASSERT_EQ_INT(
      bf_chat_msg_history_ex(stDsW.stOut.i64DmConvID, 0, 20, bf475_on_hist_ex_cb, &stHexW), DM_OK);
  wait_until_zero(&stHexW.iPending);
  ASSERT_EQ_STR(stHexW.stTel.acLastTurnStatus, "interrupted");

  /* 5. 挂载 Steer/Interrupt 钩子，验证决策1=A + 决策3=A（前半段分段落盘 -> 用户插话 -> 后半段） */
  g_u32Bf475SteerCnt = 0u;
  g_u32Bf475InterruptCnt = 0u;
  g_i64Bf475InterruptMsgID = 0;
  g_stBfChatMgr.stHooks.pfCanSteer = bf475_hook_can_steer;
  g_stBfChatMgr.stHooks.pfOnSteer = bf475_hook_on_steer;
  g_stBfChatMgr.stHooks.pfOnInterruptAndSend = bf475_hook_on_interrupt;

  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stAgyW.stOut.i64DmConvID;
  stMIn.pcBodyText = "start long task";
  memset(&stSW1, 0, sizeof(stSW1));
  stSW1.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW1), DM_OK);
  wait_until_zero(&stSW1.iPending);
  ASSERT_EQ_STR(stSW1.stOut.acActualDeliveryMode, "immediate");

  /* 前半段回复分段落盘 -> 推 msg_created + turn_segment_reset */
  g_stHook.u32PushCount = 0u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_flush_segment(stSW1.stOut.i64TurnID, stAgyW.stOut.i64DmConvID,
                                           stAgyW.stOut.i64BotID, "AI part 1", "think 1", 120, NULL,
                                           on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  ASSERT_TRUE(stIdW.i64ID > 0);
  for (u32I = 0u; (u32I < g_stHook.u32PushCount) && (u32I < TEST_PUSH_HIST_MAX); u32I++)
  {
    if ((BF_CHAT_TOPIC_TURN_STREAM == g_stHook.au16PushTopic[u32I]) &&
        (NULL != strstr(g_stHook.aacPushJson[u32I], "\"event\":\"turn_snapshot\"")) &&
        (NULL != strstr(g_stHook.aacPushJson[u32I], "\"reason\":\"segment_reset\"")) &&
        (NULL != strstr(g_stHook.aacPushJson[u32I], "\"flushed_msg_id\":")))
    {
      bSawSegReset = DM_TRUE;
    }
  }
  ASSERT_TRUE(bSawSegReset);

  /* agy 忙碌 + delivery_mode=auto -> 直接走原生轮中插队 */
  stMIn.pcBodyText = "steer right now";
  stMIn.eDeliveryMode = BF_DELIVERY_AUTO;
  memset(&stSW2, 0, sizeof(stSW2));
  stSW2.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW2), DM_OK);
  wait_until_zero(&stSW2.iPending);
  ASSERT_EQ_INT(stSW2.iRc, DM_OK);
  ASSERT_EQ_INT(stSW2.stOut.eQueueState, BF_QSTATE_DISPATCHED);
  ASSERT_EQ_INT(stSW2.stOut.i64TurnID, stSW1.stOut.i64TurnID);
  ASSERT_EQ_STR(stSW2.stOut.acActualDeliveryMode, "steered");
  ASSERT_EQ_INT(g_u32Bf475SteerCnt, 1);
  ASSERT_EQ_STR(g_acBf475LastSteerPrompt, "steer right now");

  /* 离线排队 -> 恢复在线且轮末 done 后自动排空 */
  (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "local");
  stMIn.pcBodyText = "explicitly queued";
  memset(&stSW3, 0, sizeof(stSW3));
  stSW3.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW3), DM_OK);
  wait_until_zero(&stSW3.iPending);
  g_stHook.acOfflineDev[0] = '\0';
  ASSERT_EQ_INT(stSW3.stOut.eQueueState, BF_QSTATE_QUEUED);
  ASSERT_EQ_STR(stSW3.stOut.acActualDeliveryMode, "queued");

  /* 结束轮次落盘后半段 -> 验证因果顺序：user1 -> AI part 1 -> user steer(steered:true) -> AI part 2
   */
  {
    uint32 u32DispBefore = g_stHook.u32DispatchCbCount;
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_turn_finish(stSW1.stOut.i64TurnID, stAgyW.stOut.i64DmConvID,
                                      stAgyW.stOut.i64BotID, "AI part 2", "{}", "done", on_id_cb,
                                      &stIdW),
                  DM_OK);
    wait_until_zero(&stIdW.iPending);
    /* stSW3 ("explicitly queued") 应在 done 后自动派发，等待异步派发落盘避免退出竞态 */
    while (g_stHook.u32DispatchCbCount == u32DispBefore)
    {
      dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
  }

  memset(&stHexW, 0, sizeof(stHexW));
  stHexW.iPending = 1;
  ASSERT_EQ_INT(
      bf_chat_msg_history_ex(stAgyW.stOut.i64DmConvID, 0, 20, bf475_on_hist_ex_cb, &stHexW), DM_OK);
  wait_until_zero(&stHexW.iPending);
  ASSERT_TRUE(stHexW.u32Count >= 4u);
  ASSERT_EQ_STR(stHexW.aacBody[0], "start long task");
  ASSERT_EQ_STR(stHexW.aacBody[1], "AI part 1");
  ASSERT_EQ_STR(stHexW.aacBody[2], "steer right now");
  ASSERT_TRUE(NULL != strstr(stHexW.aacCard[2], "\"steered\":true"));
  ASSERT_EQ_STR(stHexW.aacBody[4], "AI part 2");

  /* 6. 非原生引擎 deepseek：auto 入队；steer + allow_interrupt=true 触发中断插队钩子 */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stDsW.stOut.i64DmConvID;
  stMIn.pcBodyText = "ds run";
  memset(&stSW1, 0, sizeof(stSW1));
  stSW1.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW1), DM_OK);
  wait_until_zero(&stSW1.iPending);
  ASSERT_EQ_STR(stSW1.stOut.acActualDeliveryMode, "immediate");

  stMIn.pcBodyText = "ds steer with interrupt";
  stMIn.eDeliveryMode = BF_DELIVERY_STEER;
  memset(&stSW2, 0, sizeof(stSW2));
  stSW2.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW2), DM_OK);
  wait_until_zero(&stSW2.iPending);
  ASSERT_EQ_STR(stSW2.stOut.acActualDeliveryMode, "steered");
  ASSERT_EQ_INT(g_u32Bf475InterruptCnt, 1);
  ASSERT_EQ_INT(g_i64Bf475InterruptMsgID, stSW2.stOut.i64MsgID);

  g_stBfChatMgr.stHooks = stSavedHooks;
  printf("  [PASS] test_bf475_steer_and_queue_safety\n");
}

typedef struct bf490_status_wait
{
  int iPending;
  int iRc;
  bf_chat_handoff_status_st stSt;
} bf490_status_wait_st;

static void bf490_on_status_cb(dm_in int iRc, dm_in const bf_chat_handoff_status_st *pstSt,
                               dm_io void *pvUser)
{
  bf490_status_wait_st *pstW = (bf490_status_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstSt)
  {
    pstW->stSt = *pstSt;
  }
  pstW->iPending--;
}

typedef struct bf490_trig_wait
{
  int iPending;
  int iRc;
  bf_chat_handoff_trigger_out_st stOut;
} bf490_trig_wait_st;

static void bf490_on_trig_cb(dm_in int iRc, dm_in const bf_chat_handoff_trigger_out_st *pstOut,
                             dm_io void *pvUser)
{
  bf490_trig_wait_st *pstW = (bf490_trig_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending--;
}

typedef struct bf491_conv_list_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  bf_chat_conv_st astConvs[16];
} bf491_conv_list_wait_st;

static void bf491_on_conv_list_cb(dm_in int iRc, dm_in const bf_chat_conv_st *pastConvs,
                                  dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf491_conv_list_wait_st *pstW = (bf491_conv_list_wait_st *)pvUser;
  uint32 u32I = 0u;
  pstW->iRc = iRc;
  pstW->u32Count = (u32Count < 16u) ? u32Count : 16u;
  for (u32I = 0u; u32I < pstW->u32Count; u32I++)
  {
    pstW->astConvs[u32I] = pastConvs[u32I];
  }
  pstW->iPending--;
}

typedef struct bf497_hist_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  int64 ai64IDs[16];
  int64 ai64ReplyTo[16];
  int64 ai64FinishedAt[16];
  char aacKind[16][24];
  char aacBlocks[16][512];
  char aacCard[16][512];
} bf497_hist_wait_st;

static void bf497_on_hist_cb(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs,
                             dm_in uint32 u32Count, dm_in bool_t bHasMore,
                             dm_in const bf_chat_conv_telemetry_st *pstTel, dm_io void *pvUser)
{
  bf497_hist_wait_st *pstW = (bf497_hist_wait_st *)pvUser;
  uint32 u32I = 0u;
  (void)bHasMore;
  (void)pstTel;
  pstW->iRc = iRc;
  pstW->u32Count = (u32Count < 16u) ? u32Count : 16u;
  for (u32I = 0u; u32I < pstW->u32Count; u32I++)
  {
    pstW->ai64IDs[u32I] = pastMsgs[u32I].i64ID;
    pstW->ai64ReplyTo[u32I] = pastMsgs[u32I].i64ReplyToMsgID;
    pstW->ai64FinishedAt[u32I] = pastMsgs[u32I].i64FinishedAtMs;
    (void)snprintf(pstW->aacKind[u32I], sizeof(pstW->aacKind[u32I]), "%s",
                   pastMsgs[u32I].acMsgKind);
    (void)snprintf(pstW->aacBlocks[u32I], sizeof(pstW->aacBlocks[u32I]), "%s",
                   (NULL != pastMsgs[u32I].pcBlocksJson) ? pastMsgs[u32I].pcBlocksJson : "");
    (void)snprintf(pstW->aacCard[u32I], sizeof(pstW->aacCard[u32I]), "%s",
                   (NULL != pastMsgs[u32I].pcCardJson) ? pastMsgs[u32I].pcCardJson : "");
  }
  pstW->iPending--;
}

static void test_bf490_handoff_dual_table_and_guards(dm_in const char *pcWorkDir)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stBW;
  bf_chat_session_ref_st stSRef;
  rc_wait_st stRcW;
  bf_chat_compact_hook_cfg_st stCfg;
  bf_chat_handoff_eval_in_st stEv;
  bf_chat_handoff_eval_out_st stOut;
  bf_chat_handoff_trigger_in_st stTr;
  bf490_trig_wait_st stTrW;
  bf490_status_wait_st stStW;
  bf497_hist_wait_st stHW;
  char acStatePath[384];
  char *pcStateDisk = NULL;
  size_t uStateLen = 0u;
  char acPreamble[BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u];
  size_t uPreLen = 0u;
  int64 i64Bot = 0;
  int64 i64Conv = 0;
  int64 i64BaseMs = bf_now_utc_ms();

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 490;
  stBIn.pcName = "BF490HandoffBot";
  stBIn.pcVendor = "agy";
  stBIn.pcModel = "gemini-4-neon-high";
  stBIn.pcPermMode = "default";
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW), DM_OK);
  wait_until_zero(&stBW.iPending);
  ASSERT_EQ_INT(stBW.iRc, DM_OK);
  i64Bot = stBW.stOut.i64BotID;
  i64Conv = stBW.stOut.i64DmConvID;

  /* 写入原生 session 与 STATE.md 路径（预置原文件验证 BF-533 绝不覆写 STATE.md） */
  (void)snprintf(acStatePath, sizeof(acStatePath), "%s/BF490_STATE.md", pcWorkDir);
  ASSERT_EQ_INT(dm_fs_write_atomic(acStatePath, "ORIGINAL_STATE_MD_DO_NOT_OVERWRITE", 34u, 0600),
                DM_OK);
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.u32PreCompactPct = 70u;
  (void)snprintf(stCfg.acStateFile, sizeof(stCfg.acStateFile), "%s", acStatePath);
  ASSERT_EQ_INT(bf_chat_compact_hook_set(&stCfg), DM_OK);

  memset(&stSRef, 0, sizeof(stSRef));
  stSRef.i64BotID = i64Bot;
  stSRef.i64ConvID = i64Conv;
  (void)snprintf(stSRef.acDeviceID, sizeof(stSRef.acDeviceID), "local");
  (void)snprintf(stSRef.acVendor, sizeof(stSRef.acVendor), "agy");
  (void)snprintf(stSRef.acNativeSessID, sizeof(stSRef.acNativeSessID), "sess_old_490");
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_session_upsert(&stSRef, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  /* 1. 表 A >=70% 仅发 PRE_COMPACT_SYNC_ADVISED 不换班；表 B 0-2 绿绝不换 */
  memset(&stEv, 0, sizeof(stEv));
  stEv.i64BotID = i64Bot;
  stEv.i64ConvID = i64Conv;
  stEv.u32ContextPct = 75u;
  stEv.u32CompactCount = 2u;
  stEv.bIsIdleBoundary = DM_TRUE;
  stEv.i64NowMs = i64BaseMs;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eTableAZone, BF_WM_ZONE_YELLOW);
  ASSERT_EQ_INT(stOut.eTableBZone, BF_WM_ZONE_GREEN);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_PRE_COMPACT_SYNC_ADVISED);

  /* 2. 表 B 3-4 黄区：非任务边界不换；进入空闲后先因轮次 <2 触发 G2，满足 2 轮+边界才放行 */
  stEv.u32ContextPct = 50u;
  stEv.u32CompactCount = 3u;
  stEv.bTaskBoundary = DM_FALSE;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eTableBZone, BF_WM_ZONE_YELLOW);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_YELLOW_BOUNDARY_ONLY);

  /* 3. 表 B >=5 红区：非空闲边界触发 G1；空闲但 <2 轮触发 G2 */
  stEv.u32CompactCount = 5u;
  stEv.bIsIdleBoundary = DM_FALSE;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_BLOCKED_GUARD);
  ASSERT_EQ_STR(stOut.acGuardCode, "G1");

  stEv.bIsIdleBoundary = DM_TRUE;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_BLOCKED_GUARD);
  ASSERT_EQ_STR(stOut.acGuardCode, "G2");

  /* 模拟完成 2 轮后再评红区 -> 放行自动换班 */
  bf_chat__handoff_on_turn_finished(i64Bot, i64Conv, 1000ULL, 100000ULL);
  bf_chat__handoff_on_turn_finished(i64Bot, i64Conv, 1000ULL, 100000ULL);
  stEv.u32CompactCount = 5u;
  stEv.u32ContextPct = 60u;
  stEv.bIsIdleBoundary = DM_TRUE;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_AUTO_HANDOFF);
  ASSERT_EQ_STR(stOut.acReason, "compact_red");

  /* 4. 表 A >=92% 连续 2 轮无法压缩兜底 */
  stEv.u32CompactCount = 1u;
  stEv.u32ContextPct = 93u;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_PRE_COMPACT_SYNC_ADVISED);
  ASSERT_EQ_INT(stOut.u32HighPctStreak, 1);
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_AUTO_HANDOFF);
  ASSERT_EQ_STR(stOut.acReason, "context_92_2turns");

  /* 5. 主路径自写交接单落 STATE.md + chat_bot.handoff_summary_text + session_handoff 消息 */
  memset(&stTr, 0, sizeof(stTr));
  stTr.i64BotID = i64Bot;
  stTr.i64ConvID = i64Conv;
  stTr.pcReasonOpt = "compact_red";
  stTr.pcSelfSummaryOpt = "## Session Handoff\n- **Goal**: BF-490 verify\n- **Next Step**: run A3";
  stTr.pcNewSessOpt = "sess_new_490_1";
  stTr.pcBlockerFpOpt = "err_same_490";
  stTr.u64BeforeTokens = 180000ULL;
  stTr.u64ContextWindow = 200000ULL;
  memset(&stTrW, 0, sizeof(stTrW));
  stTrW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_trigger(&stTr, bf490_on_trig_cb, &stTrW), DM_OK);
  wait_until_zero(&stTrW.iPending);
  ASSERT_EQ_INT(stTrW.iRc, DM_OK);
  ASSERT_TRUE(stTrW.stOut.bOk);
  ASSERT_EQ_STR(stTrW.stOut.acMode, "self_write");
  ASSERT_EQ_STR(stTrW.stOut.acOldSess, "sess_old_490");
  ASSERT_EQ_STR(stTrW.stOut.acNewSess, "sess_new_490_1");
  ASSERT_TRUE(DM_OK == dm_fs_read_file(acStatePath, 65536u, &pcStateDisk, &uStateLen));
  ASSERT_TRUE((NULL != pcStateDisk) &&
              (0 == strcmp(pcStateDisk, "ORIGINAL_STATE_MD_DO_NOT_OVERWRITE")));
  dm_free(pcStateDisk);
  ASSERT_EQ_INT(
      bf_chat_take_postcompact_preamble(i64Bot, i64Conv, acPreamble, sizeof(acPreamble), &uPreLen),
      DM_OK);
  ASSERT_TRUE(uPreLen > 0u);
  ASSERT_TRUE(NULL != strstr(acPreamble, "[SESSION_HANDOFF mode="));
  ASSERT_TRUE(NULL != strstr(acPreamble, "BF-490 verify"));
  ASSERT_TRUE(NULL == strstr(acPreamble, "ORIGINAL_STATE_MD_DO_NOT_OVERWRITE"));

  /* 历史消息中必有 msg_kind='session_handoff' 且 card_json 含 5 大固定字段 */
  memset(&stHW, 0, sizeof(stHW));
  stHW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history_ex(i64Conv, 0, 10, bf497_on_hist_cb, &stHW), DM_OK);
  wait_until_zero(&stHW.iPending);
  ASSERT_EQ_INT(stHW.iRc, DM_OK);
  ASSERT_TRUE(stHW.u32Count >= 1u);
  ASSERT_EQ_STR(stHW.aacKind[stHW.u32Count - 1u], "session_handoff");
  ASSERT_TRUE(NULL != strstr(stHW.aacCard[stHW.u32Count - 1u], "\"kind\":\"handoff\""));
  ASSERT_TRUE(NULL != strstr(stHW.aacCard[stHW.u32Count - 1u], "\"old_sess\":\"sess_old_490\""));
  ASSERT_TRUE(NULL != strstr(stHW.aacCard[stHW.u32Count - 1u], "\"new_sess\":\"sess_new_490_1\""));
  ASSERT_TRUE(NULL != strstr(stHW.aacCard[stHW.u32Count - 1u], "\"reason\":\"compact_red\""));

  /* 6. 兜底路径 kernel_fallback + 同卡点第 2 次换班 -> G4 熔断上报用户 */
  memset(&stTr, 0, sizeof(stTr));
  stTr.i64BotID = i64Bot;
  stTr.i64ConvID = i64Conv;
  stTr.pcReasonOpt = "crash_recovery";
  stTr.bForceFallback = DM_TRUE;
  stTr.pcNewSessOpt = "sess_new_490_2";
  stTr.pcBlockerFpOpt = "err_same_490";
  memset(&stTrW, 0, sizeof(stTrW));
  stTrW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_trigger(&stTr, bf490_on_trig_cb, &stTrW), DM_OK);
  wait_until_zero(&stTrW.iPending);
  ASSERT_EQ_INT(stTrW.iRc, DM_OK);
  ASSERT_EQ_STR(stTrW.stOut.acMode, "kernel_fallback");
  ASSERT_TRUE(NULL != strstr(stTrW.stOut.acSummary, "## Session Handoff"));

  stEv.u32CompactCount = 5u;
  stEv.bIsIdleBoundary = DM_TRUE;
  stEv.pcBlockerFpOpt = "err_same_490";
  stEv.i64NowMs = bf_now_utc_ms() + 180000LL;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_CIRCUIT_OPEN);
  ASSERT_EQ_STR(stOut.acGuardCode, "G4");

  /* 7. 状态查询 5930 后端 API + 第 3 次手动换班后验证 G3 小时上限 */
  memset(&stTr, 0, sizeof(stTr));
  stTr.i64BotID = i64Bot;
  stTr.i64ConvID = i64Conv;
  stTr.bManual = DM_TRUE;
  stTr.pcSelfSummaryOpt = "manual reset blocker";
  memset(&stTrW, 0, sizeof(stTrW));
  stTrW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_trigger(&stTr, bf490_on_trig_cb, &stTrW), DM_OK);
  wait_until_zero(&stTrW.iPending);
  ASSERT_EQ_INT(stTrW.iRc, DM_OK);

  bf_chat__handoff_on_turn_finished(i64Bot, i64Conv, 1000ULL, 100000ULL);
  bf_chat__handoff_on_turn_finished(i64Bot, i64Conv, 1000ULL, 100000ULL);
  stEv.pcBlockerFpOpt = NULL;
  stEv.u32CompactCount = 5u;
  stEv.bIsIdleBoundary = DM_TRUE;
  stEv.i64NowMs = bf_now_utc_ms() + 200000LL;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_BLOCKED_GUARD);
  ASSERT_EQ_STR(stOut.acGuardCode, "G3");

  memset(&stStW, 0, sizeof(stStW));
  stStW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_status_get(i64Bot, i64Conv, bf490_on_status_cb, &stStW), DM_OK);
  wait_until_zero(&stStW.iPending);
  ASSERT_EQ_INT(stStW.iRc, DM_OK);
  ASSERT_TRUE(stStW.stSt.u32HandoffCount >= 3u);
  ASSERT_TRUE(NULL != strstr(stStW.stSt.acSummary, "manual reset blocker"));

  ASSERT_EQ_INT(bf_chat_compact_hook_set(NULL), DM_OK);
  printf("  [PASS] test_bf490_handoff_dual_table_and_guards\n");
}

static void test_bf491_bf563_dm_human_and_collab_push(void)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stBA;
  bot_create_wait_st stBB;
  bot_create_wait_st stBOther;
  bf_chat_conv_create_in_st stCIn;
  id_wait_st stIdDm;
  bf491_conv_list_wait_st stCLW;
  bf_chat_wake_req_st stWake;
  wake_wait_st stWW;
  int64 ai64Pair[2];
  int64 ai64Cross[2];
  uint32 u32PushBefore = 0u;
  uint32 u32I = 0u;
  bool_t bFoundDmHuman = DM_FALSE;
  bool_t bFoundCollabPush = DM_FALSE;

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 491;
  stBIn.pcName = "BF491Alpha";
  stBIn.pcVendor = "agy";
  stBIn.pcModel = "gemini-4-neon-high";
  stBIn.pcPermMode = "default";
  memset(&stBA, 0, sizeof(stBA));
  stBA.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBA), DM_OK);
  wait_until_zero(&stBA.iPending);

  stBIn.pcName = "BF491Beta";
  memset(&stBB, 0, sizeof(stBB));
  stBB.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBB), DM_OK);
  wait_until_zero(&stBB.iPending);

  stBIn.i64ProjID = 492;
  stBIn.pcName = "BF491Outsider";
  memset(&stBOther, 0, sizeof(stBOther));
  stBOther.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBOther), DM_OK);
  wait_until_zero(&stBOther.iPending);

  /* BF-571: 2 成员 direct/dm 规范为 dm_bot 且幂等复用；跨项目 dm_bot 返 BF_MCP_E_FORBIDDEN */
  ai64Pair[0] = stBA.stOut.i64BotID;
  ai64Pair[1] = stBB.stOut.i64BotID;
  memset(&stCIn, 0, sizeof(stCIn));
  stCIn.i64ProjID = 491;
  stCIn.pcKind = "direct";
  stCIn.pi64MemberBotIDs = ai64Pair;
  stCIn.u32MemberCount = 2u;
  memset(&stIdDm, 0, sizeof(stIdDm));
  stIdDm.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stIdDm), DM_OK);
  wait_until_zero(&stIdDm.iPending);
  ASSERT_EQ_INT(stIdDm.iRc, DM_OK);
  ASSERT_TRUE(stIdDm.i64ID > 0);
  {
    int64 i64DmBotID = stIdDm.i64ID;
    bool_t bFoundDmBot = DM_FALSE;

    stCIn.pcKind = "dm";
    memset(&stIdDm, 0, sizeof(stIdDm));
    stIdDm.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stIdDm), DM_OK);
    wait_until_zero(&stIdDm.iPending);
    ASSERT_EQ_INT(stIdDm.iRc, DM_OK);
    ASSERT_EQ_INT(stIdDm.i64ID, i64DmBotID);

    ai64Cross[0] = stBA.stOut.i64BotID;
    ai64Cross[1] = stBOther.stOut.i64BotID;
    stCIn.pcKind = "dm_bot";
    stCIn.pi64MemberBotIDs = ai64Cross;
    memset(&stIdDm, 0, sizeof(stIdDm));
    stIdDm.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stIdDm), DM_OK);
    wait_until_zero(&stIdDm.iPending);
    ASSERT_EQ_INT(stIdDm.iRc, BF_MCP_E_FORBIDDEN);

    /* ANOM-5: 当双方均为各自项目主控（is_manager==true）时，允许跨项目 dm_bot 且双向复用同一会话 */
    {
      int64 i64PrevMgr1 = g_stHook.i64ManagerBotID;
      int64 i64PrevMgr2 = g_stHook.i64ManagerBotID2;
      int64 i64CrossMgrConvID = 0;

      g_stHook.i64ManagerBotID = stBA.stOut.i64BotID;
      g_stHook.i64ManagerBotID2 = stBOther.stOut.i64BotID;
      memset(&stIdDm, 0, sizeof(stIdDm));
      stIdDm.iPending = 1;
      ASSERT_EQ_INT(bf_chat_conv_ensure_dm_bot(491, stBA.stOut.i64BotID, stBOther.stOut.i64BotID,
                                               on_id_cb, &stIdDm),
                    DM_OK);
      wait_until_zero(&stIdDm.iPending);
      ASSERT_EQ_INT(stIdDm.iRc, DM_OK);
      ASSERT_TRUE(stIdDm.i64ID > 0);
      i64CrossMgrConvID = stIdDm.i64ID;

      memset(&stIdDm, 0, sizeof(stIdDm));
      stIdDm.iPending = 1;
      ASSERT_EQ_INT(bf_chat_conv_ensure_dm_bot(492, stBOther.stOut.i64BotID, stBA.stOut.i64BotID,
                                               on_id_cb, &stIdDm),
                    DM_OK);
      wait_until_zero(&stIdDm.iPending);
      ASSERT_EQ_INT(stIdDm.iRc, DM_OK);
      ASSERT_EQ_INT(stIdDm.i64ID, i64CrossMgrConvID);

      g_stHook.i64ManagerBotID = i64PrevMgr1;
      g_stHook.i64ManagerBotID2 = i64PrevMgr2;
    }

    /* BF-571: conv_list 返回活跃 dm_bot 与 dm_human */
    memset(&stCLW, 0, sizeof(stCLW));
    stCLW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_list(491, DM_FALSE, bf491_on_conv_list_cb, &stCLW), DM_OK);
    wait_until_zero(&stCLW.iPending);
    ASSERT_EQ_INT(stCLW.iRc, DM_OK);
    for (u32I = 0u; u32I < stCLW.u32Count; u32I++)
    {
      if (stCLW.astConvs[u32I].i64ID == i64DmBotID)
      {
        bFoundDmBot = DM_TRUE;
        ASSERT_EQ_STR(stCLW.astConvs[u32I].acKind, "dm_bot");
        ASSERT_EQ_INT(stCLW.astConvs[u32I].u32MemberCount, 2);
      }
      if (stCLW.astConvs[u32I].i64ID == stBB.stOut.i64DmConvID)
      {
        bFoundDmHuman = DM_TRUE;
        ASSERT_EQ_STR(stCLW.astConvs[u32I].acKind, "dm_human");
        ASSERT_EQ_INT(stCLW.astConvs[u32I].u32MemberCount, 1);
      }
    }
    ASSERT_TRUE(bFoundDmBot);
    ASSERT_TRUE(bFoundDmHuman);

    /* BF-571: 无论跨项目还是同项目，非成员他 Bot 写 dm_human 均强制拒绝 BF_MCP_E_FORBIDDEN */
    memset(&stWake, 0, sizeof(stWake));
    stWake.i64ConvID = stBOther.stOut.i64DmConvID;
    stWake.i64SenderBotID = stBA.stOut.i64BotID;
    stWake.pcSenderType = "bot";
    stWake.pcBodyText = "cross project probe";
    stWake.bTriggerWake = DM_TRUE;
    memset(&stWW, 0, sizeof(stWW));
    stWW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWake, on_wake_cb, &stWW), DM_OK);
    wait_until_zero(&stWW.iPending);
    ASSERT_EQ_INT(stWW.iRc, BF_MCP_E_FORBIDDEN);

    stWake.i64ConvID = stBB.stOut.i64DmConvID;
    stWake.pcBodyText = "same proj non-member probe";
    memset(&stWW, 0, sizeof(stWW));
    stWW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWake, on_wake_cb, &stWW), DM_OK);
    wait_until_zero(&stWW.iPending);
    ASSERT_EQ_INT(stWW.iRc, BF_MCP_E_FORBIDDEN);

    /* 同项目 bot_send_and_wake 在 dm_bot 投递唤醒对端并实时推送 msg.send */
    u32PushBefore = g_stHook.u32PushCount;
    stWake.i64ConvID = i64DmBotID;
    stWake.pcBodyText = "hello peer realtime push bf571";
    memset(&stWW, 0, sizeof(stWW));
    stWW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWake, on_wake_cb, &stWW), DM_OK);
    wait_until_zero(&stWW.iPending);
    ASSERT_EQ_INT(stWW.iRc, DM_OK);
    ASSERT_EQ_INT(stWW.stRes.u32WokenCount, 1);
    ASSERT_EQ_INT(stWW.stRes.ai64WokenBotIDs[0], stBB.stOut.i64BotID);
    ASSERT_EQ_INT(stWW.stRes.au32WantWake[0], 2);
    for (u32I = u32PushBefore; (u32I < g_stHook.u32PushCount) && (u32I < 128u); u32I++)
    {
      if ((BF_CHAT_TOPIC_MSG == g_stHook.au16PushTopic[u32I]) &&
          (NULL != strstr(g_stHook.aacPushJson[u32I], "hello peer realtime push bf571")))
      {
        bFoundCollabPush = DM_TRUE;
      }
    }
    ASSERT_TRUE(bFoundCollabPush);
  }
  printf("  [PASS] test_bf491_bf571_dm_bot_and_collab_push\n");
}

static void test_bf497_and_bf479_blocks_and_reply_ref(void)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stB1;
  bot_create_wait_st stB2;
  bf_chat_msg_send_in_st stMIn;
  send_wait_st stSW1;
  send_wait_st stSW2;
  send_wait_st stSWCross;
  bf_chat_turn_finish_in_st stFinIn;
  id_wait_st stIdW;
  bf497_hist_wait_st stHW;
  char *pcNorm = NULL;
  int64 i64ReplyMsgA = 0;
  int64 i64OtherConvMsg = 0;

  /* 1. BF-497: blocks_json 归一化（合并相邻 thinking/text、标准化 tool status 与 summary） */
  ASSERT_EQ_INT(
      bf_chat_timeline_normalize_blocks(
          "[{\"kind\":\"thinking\",\"text\":\"step1 \",\"ms\":100},"
          "{\"kind\":\"thinking\",\"text\":\"step2\",\"ms\":200},"
          "{\"kind\":\"tool\",\"tool_id\":\"t1\",\"name\":\"read\",\"status\":\"completed\","
          "\"title\":\"read file\"},"
          "{\"kind\":\"tool\",\"tool_id\":\"t2\",\"name\":\"run\",\"status\":\"failed\","
          "\"summary\":\"exit 1\"},"
          "{\"kind\":\"text\",\"text\":\"final answer\"}]",
          &pcNorm),
      DM_OK);
  ASSERT_TRUE(NULL != pcNorm);
  ASSERT_TRUE(NULL != strstr(pcNorm, "\"seq\":0"));
  ASSERT_TRUE(NULL != strstr(pcNorm, "step1 step2"));
  ASSERT_TRUE(NULL != strstr(pcNorm, "\"status\":\"done\""));
  ASSERT_TRUE(NULL != strstr(pcNorm, "\"summary\":\"read file\""));
  ASSERT_TRUE(NULL != strstr(pcNorm, "\"status\":\"error\""));
  dm_free_tag(pcNorm);
  pcNorm = NULL;

  /* 1b. BF-517: 200+B 工具名（长图片路径）及 >511B 中文工具名归一化不截断/不劈半 UTF-8 */
  {
    static const char s_acLongName[] =
        "File ../../../../Users/example/.gemini/antigravity-cli/brain/"
        "e723c5c0-82a4-4844-a434-3551acf75903/scratch/l3_bf510/"
        "very_deep_nested_capture_directory_for_bf517_long_path_regression_checks/"
        "01_settings_general_clean.png";
    char acLongBlocks[1024];
    char acUtf8Name[640];
    char acUtf8Blocks[1024];
    size_t uOff = 0u;
    uint32 u32K = 0u;
    dm_json_doc_t *pstDoc = NULL;
    int iJErr = DM_OK;
    const char *pcParsedName = NULL;

    ASSERT_TRUE(strlen(s_acLongName) > 200u);
    (void)snprintf(acLongBlocks, sizeof(acLongBlocks),
                   "[{\"kind\":\"tool\",\"tool_id\":\"tc_long_1\",\"name\":\"%s\","
                   "\"status\":\"done\",\"summary\":\"\"}]",
                   s_acLongName);
    ASSERT_EQ_INT(bf_chat_timeline_normalize_blocks(acLongBlocks, &pcNorm), DM_OK);
    ASSERT_TRUE(NULL != pcNorm);
    ASSERT_TRUE(NULL != strstr(pcNorm, s_acLongName));
    ASSERT_TRUE(NULL != strstr(pcNorm, "01_settings_general_clean.png"));
    dm_free_tag(pcNorm);
    pcNorm = NULL;

    for (u32K = 0u; u32K < 45u; u32K++)
    {
      const char *pcSeg = "\xE6\x9F\xA5\xE7\x9C\x8B\xE6\x96\x87\xE4\xBB\xB6/";
      size_t uSL = strlen(pcSeg);
      memcpy(acUtf8Name + uOff, pcSeg, uSL);
      uOff += uSL;
    }
    acUtf8Name[uOff] = '\0';
    (void)snprintf(acUtf8Blocks, sizeof(acUtf8Blocks),
                   "[{\"kind\":\"tool\",\"tool_id\":\"tc_utf8_2\",\"name\":\"%s\","
                   "\"status\":\"done\",\"summary\":\"\"}]",
                   acUtf8Name);
    ASSERT_EQ_INT(bf_chat_timeline_normalize_blocks(acUtf8Blocks, &pcNorm), DM_OK);
    ASSERT_TRUE(NULL != pcNorm);
    pstDoc = dm_json_read(pcNorm, strlen(pcNorm), 4096u, &iJErr);
    ASSERT_TRUE(NULL != pstDoc);
    pcParsedName = dm_json_str(dm_json_doc_root(pstDoc), "/0/name", "");
    ASSERT_TRUE(strlen(pcParsedName) > 490u);
    ASSERT_TRUE(strlen(pcParsedName) <= 511u);
    /* Valid UTF-8 boundary: trailing byte must not be an orphan lead byte */
    ASSERT_TRUE(((uint8)pcParsedName[strlen(pcParsedName) - 1u] < 0x80u) ||
                (0x80u == ((uint8)pcParsedName[strlen(pcParsedName) - 1u] & 0xC0u)));
    dm_json_doc_free(pstDoc);
    dm_free_tag(pcNorm);
    pcNorm = NULL;
  }

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 497;
  stBIn.pcName = "BF497Architect";
  stBIn.pcVendor = "agy";
  stBIn.pcModel = "gemini-4-neon-high";
  stBIn.pcPermMode = "default";
  memset(&stB1, 0, sizeof(stB1));
  stB1.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stB1), DM_OK);
  wait_until_zero(&stB1.iPending);

  stBIn.pcName = "BF497OtherBot";
  memset(&stB2, 0, sizeof(stB2));
  stB2.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stB2), DM_OK);
  wait_until_zero(&stB2.iPending);

  /* 发首条消息并用 bf_chat_turn_finish_v2 落库 blocks_json 与 finished_at_ms */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stB1.stOut.i64DmConvID;
  stMIn.pcBodyText = "run timeline check";
  memset(&stSW1, 0, sizeof(stSW1));
  stSW1.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW1), DM_OK);
  wait_until_zero(&stSW1.iPending);
  ASSERT_EQ_INT(stSW1.iRc, DM_OK);

  memset(&stFinIn, 0, sizeof(stFinIn));
  stFinIn.i64TurnID = stSW1.stOut.i64TurnID;
  stFinIn.i64ConvID = stB1.stOut.i64DmConvID;
  stFinIn.i64BotID = stB1.stOut.i64BotID;
  stFinIn.pcReplyText = "Line one\n\nLine two with rich detail for quote verification.";
  stFinIn.pcThinkingText = "plan";
  stFinIn.i64ThinkingMs = 350;
  stFinIn.pcBlocksJson =
      "[{\"seq\":0,\"kind\":\"thinking\",\"text\":\"plan\"},"
      "{\"seq\":1,\"kind\":\"tool\",\"tool_id\":\"c1\",\"name\":\"grep\",\"status\":\"done\","
      "\"summary\":\"matched 3\"},"
      "{\"seq\":2,\"kind\":\"text\",\"text\":\"Line one\"}]";
  stFinIn.pcUsageJson = "{}";
  stFinIn.pcStatus = "done";
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish_v2(&stFinIn, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64ReplyMsgA = stIdW.i64ID;

  /* 读取历史核验 blocks_json 与 finished_at_ms > 0 */
  memset(&stHW, 0, sizeof(stHW));
  stHW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history_ex(stB1.stOut.i64DmConvID, 0, 10, bf497_on_hist_cb, &stHW),
                DM_OK);
  wait_until_zero(&stHW.iPending);
  ASSERT_EQ_INT(stHW.iRc, DM_OK);
  ASSERT_EQ_INT(stHW.u32Count, 2);
  ASSERT_EQ_STR(stHW.aacBlocks[0], "[]");
  ASSERT_EQ_INT(stHW.ai64FinishedAt[0], 0);
  ASSERT_TRUE(NULL != strstr(stHW.aacBlocks[1], "\"summary\":\"matched 3\""));
  ASSERT_TRUE(stHW.ai64FinishedAt[1] > 0);

  /* 2. BF-479: 同会话引用注入发送者 + 摘录 */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stB1.stOut.i64DmConvID;
  stMIn.pcBodyText = "follow up on quote";
  stMIn.i64ReplyToMsgID = i64ReplyMsgA;
  memset(&stSW2, 0, sizeof(stSW2));
  stSW2.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW2), DM_OK);
  wait_until_zero(&stSW2.iPending);
  ASSERT_EQ_INT(stSW2.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "BF497Architect"));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "Line one Line two"));

  /* 结束该轮，再测试跨会话引用隔离（绝不泄露他会话内容！） */
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSW2.stOut.i64TurnID, stB1.stOut.i64DmConvID,
                                    stB1.stOut.i64BotID, "ack", "{}", "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);

  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stB2.stOut.i64DmConvID;
  stMIn.pcBodyText = "TOP_SECRET_OTHER_CONV_MSG";
  memset(&stSWCross, 0, sizeof(stSWCross));
  stSWCross.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSWCross), DM_OK);
  wait_until_zero(&stSWCross.iPending);
  i64OtherConvMsg = stSWCross.stOut.i64MsgID;

  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stB1.stOut.i64DmConvID;
  stMIn.pcBodyText = "try cross conv quote";
  stMIn.i64ReplyToMsgID = i64OtherConvMsg;
  memset(&stSWCross, 0, sizeof(stSWCross));
  stSWCross.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSWCross), DM_OK);
  wait_until_zero(&stSWCross.iPending);
  ASSERT_EQ_INT(stSWCross.iRc, DM_OK);
  ASSERT_TRUE(NULL == strstr(g_stHook.acLastDispatchPrompt, "TOP_SECRET_OTHER_CONV_MSG"));

  /* 历史查询回传 reply_to_msg_id */
  memset(&stHW, 0, sizeof(stHW));
  stHW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history_ex(stB1.stOut.i64DmConvID, 0, 10, bf497_on_hist_cb, &stHW),
                DM_OK);
  wait_until_zero(&stHW.iPending);
  ASSERT_EQ_INT(stHW.ai64ReplyTo[2], i64ReplyMsgA);

  printf("  [PASS] test_bf497_and_bf479_blocks_and_reply_ref\n");
}

typedef struct w1b_peek_wait
{
  int iPending;
  int iRc;
  bool_t bPending;
  char acBuf[BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u];
  size_t uLen;
} w1b_peek_wait_st;

static void w1b_on_peek_cb(dm_in int iRc, dm_in bool_t bPending, dm_in const char *pcPre,
                           dm_in size_t uLen, dm_io void *pvUser)
{
  w1b_peek_wait_st *pstW = (w1b_peek_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->bPending = bPending;
  pstW->uLen = uLen;
  if ((NULL != pcPre) && (uLen > 0u))
  {
    size_t uCp = (uLen < sizeof(pstW->acBuf) - 1u) ? uLen : (sizeof(pstW->acBuf) - 1u);
    memcpy(pstW->acBuf, pcPre, uCp);
    pstW->acBuf[uCp] = '\0';
  }
  else
  {
    pstW->acBuf[0] = '\0';
  }
  pstW->iPending = 0;
}

static void test_w1b_bf529_bf532_bf533_chat_core(const char *pcWorkDir)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stBW;
  bf_chat_conv_create_in_st stCIn;
  id_wait_st stIdW;
  send_wait_st stSendW;
  bf_chat_msg_send_in_st stMIn;
  rc_wait_st stRcW;
  slash_wait_st stSlashW;
  bf_chat_handoff_trigger_in_st stTr;
  bf490_trig_wait_st stTrW;
  bf490_status_wait_st stStW;
  w1b_peek_wait_st stPeekW;
  bf_slash_cmd_st astCmds[2];
  bf_chat_compact_hook_cfg_st stCfg;
  char acStatePath[384];
  char acExpectConv[64];
  char *pcDisk = NULL;
  size_t uDiskLen = 0u;
  int64 i64Bot = 0;
  int64 i64ConvA = 0;
  int64 i64ConvB = 0;
  int64 ai64Mem[1];

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 533;
  stBIn.pcName = "W1B_HandoffBot";
  stBIn.pcVendor = "agy";
  stBIn.pcModel = "gemini-4-neon-high";
  stBIn.pcPermMode = "default";
  stBIn.bHandoffSummary = DM_TRUE;
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW), DM_OK);
  wait_until_zero(&stBW.iPending);
  ASSERT_EQ_INT(stBW.iRc, DM_OK);
  i64Bot = stBW.stOut.i64BotID;
  i64ConvA = stBW.stOut.i64DmConvID;

  ai64Mem[0] = i64Bot;
  memset(&stCIn, 0, sizeof(stCIn));
  stCIn.i64ProjID = 533;
  stCIn.pcKind = "named_group";
  stCIn.pcTitle = "W1B_ConvB";
  stCIn.pi64MemberBotIDs = ai64Mem;
  stCIn.u32MemberCount = 1u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64ConvB = stIdW.i64ID;

  /* 1. TC-L1-24 (S-11): bf_chat_on_plan 补 conv_id/bot_id，不存在的 turn 不发无效帧 */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64ConvA;
  stMIn.pcBodyText = "hello w1b plan and history";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_TRUE(stSendW.stOut.i64TurnID > 0);

  g_stHook.acLastPushJson[0] = '\0';
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_on_plan(stSendW.stOut.i64TurnID,
                                "[{\"title\":\"step_w1b\",\"status\":\"done\"}]", on_rc_cb, &stRcW),
                DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);
  (void)snprintf(acExpectConv, sizeof(acExpectConv), "\"conv_id\":%lld", (long long)i64ConvA);
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"kind\":\"plan\""));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, acExpectConv));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "step_w1b"));

  g_stHook.acLastPushJson[0] = '\0';
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_on_plan(9999999, "[]", on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(g_stHook.acLastPushJson[0], '\0');

  /* 2. TC-L1-31 (S-18): 活跃轮次内 defer_after_turn=true 仅挂起不中断，turn_finish 后原子落库 */
  (void)snprintf(acStatePath, sizeof(acStatePath), "%s/W1B_STATE.md", pcWorkDir);
  ASSERT_EQ_INT(dm_fs_write_atomic(acStatePath, "W1B_STATE_UNTOUCHED_SENTINEL", 28u, 0600), DM_OK);
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.u32PreCompactPct = 70u;
  (void)snprintf(stCfg.acStateFile, sizeof(stCfg.acStateFile), "%s", acStatePath);
  ASSERT_EQ_INT(bf_chat_compact_hook_set(&stCfg), DM_OK);

  memset(&stTr, 0, sizeof(stTr));
  stTr.i64BotID = i64Bot;
  stTr.i64ConvID = i64ConvA;
  stTr.pcReasonOpt = "ai_self_handoff";
  stTr.pcSelfSummaryOpt = "W1B_DEFERRED_MARKER_9527";
  stTr.pcStateFileOpt = acStatePath;
  stTr.pcMustReadJsonOpt = "docs/spec.md";
  stTr.bDeferAfterTurn = DM_TRUE;
  memset(&stTrW, 0, sizeof(stTrW));
  stTrW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_trigger(&stTr, bf490_on_trig_cb, &stTrW), DM_OK);
  wait_until_zero(&stTrW.iPending);
  ASSERT_EQ_INT(stTrW.iRc, DM_OK);
  ASSERT_TRUE(stTrW.stOut.bOk);
  ASSERT_TRUE(stTrW.stOut.bDeferred);
  ASSERT_EQ_STR(stTrW.stOut.acMode, "deferred");

  /* 尚未结束轮次：DB 尚无 pending handoff */
  memset(&stPeekW, 0, sizeof(stPeekW));
  stPeekW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_peek_persisted(i64Bot, i64ConvA, w1b_on_peek_cb, &stPeekW), DM_OK);
  wait_until_zero(&stPeekW.iPending);
  ASSERT_EQ_INT(stPeekW.bPending, DM_FALSE);

  /* 结束当前轮次 -> 空闲边界自动触发延迟交接落库 */
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, i64ConvA, i64Bot, "turn done reply",
                                    "{}", "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  for (int iW = 0; iW < 40; iW++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }

  /* 3. BF-622 F-1a: 重启清内存 -> 全脑按 bot_id 跨会话共享交接单（i64ConvB 同样可见 pending=1） */
  bf_chat__compact_reset_state();
  bf_chat__handoff_reset_state();

  memset(&stPeekW, 0, sizeof(stPeekW));
  stPeekW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_peek_persisted(i64Bot, i64ConvB, w1b_on_peek_cb, &stPeekW), DM_OK);
  wait_until_zero(&stPeekW.iPending);
  ASSERT_EQ_INT(stPeekW.iRc, DM_OK);
  ASSERT_EQ_INT(stPeekW.bPending, DM_TRUE);

  memset(&stPeekW, 0, sizeof(stPeekW));
  stPeekW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_peek_persisted(i64Bot, i64ConvA, w1b_on_peek_cb, &stPeekW), DM_OK);
  wait_until_zero(&stPeekW.iPending);
  ASSERT_EQ_INT(stPeekW.iRc, DM_OK);
  ASSERT_EQ_INT(stPeekW.bPending, DM_TRUE);
  ASSERT_TRUE(NULL != strstr(stPeekW.acBuf, "[SESSION_HANDOFF mode="));
  ASSERT_TRUE(NULL != strstr(stPeekW.acBuf, "[/SESSION_HANDOFF]"));
  ASSERT_TRUE(NULL != strstr(stPeekW.acBuf, "W1B_DEFERRED_MARKER_9527"));
  ASSERT_TRUE(NULL != strstr(stPeekW.acBuf, acStatePath));
  ASSERT_TRUE(NULL != strstr(stPeekW.acBuf, "docs/spec.md"));
  ASSERT_TRUE(NULL == strstr(stPeekW.acBuf, "W1B_STATE_UNTOUCHED_SENTINEL"));

  /* 未调 mark_injected 前再次 peek 仍为 pending=1（send_prompt 失败不丢交接单） */
  memset(&stPeekW, 0, sizeof(stPeekW));
  stPeekW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_peek_persisted(i64Bot, i64ConvA, w1b_on_peek_cb, &stPeekW), DM_OK);
  wait_until_zero(&stPeekW.iPending);
  ASSERT_EQ_INT(stPeekW.bPending, DM_TRUE);

  /* mark_injected 后严格归 0 */
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_mark_injected(i64Bot, i64ConvA, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);

  memset(&stPeekW, 0, sizeof(stPeekW));
  stPeekW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_peek_persisted(i64Bot, i64ConvA, w1b_on_peek_cb, &stPeekW), DM_OK);
  wait_until_zero(&stPeekW.iPending);
  ASSERT_EQ_INT(stPeekW.bPending, DM_FALSE);

  /* 验证磁盘 STATE.md 字节 0 改动 */
  ASSERT_EQ_INT(dm_fs_read_file(acStatePath, 65536u, &pcDisk, &uDiskLen), DM_OK);
  ASSERT_TRUE((NULL != pcDisk) && (0 == strcmp(pcDisk, "W1B_STATE_UNTOUCHED_SENTINEL")));
  dm_free(pcDisk);

  /* 4. TC-L1-28 (S-15): bf_chat_handoff_compact_sync 回写 DB 与水位区 */
  ASSERT_EQ_INT(bf_chat_handoff_compact_sync(i64Bot, i64ConvA, 5u), DM_OK);
  for (int iW = 0; iW < 20; iW++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  memset(&stStW, 0, sizeof(stStW));
  stStW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_status_get(i64Bot, i64ConvA, bf490_on_status_cb, &stStW), DM_OK);
  wait_until_zero(&stStW.iPending);
  ASSERT_EQ_INT(stStW.iRc, DM_OK);
  ASSERT_EQ_INT(stStW.stSt.u32CompactCount, 5);
  ASSERT_EQ_STR(stStW.stSt.acWatermarkZone, "RED");

  /* 5. TC-L1-25 (S-12): ACP_U_COMMANDS 含 commands 数组 + /history + /compact 软重置 */
  memset(astCmds, 0, sizeof(astCmds));
  (void)snprintf(astCmds[0].acName, sizeof(astCmds[0].acName), "review");
  (void)snprintf(astCmds[0].acDesc, sizeof(astCmds[0].acDesc), "Review changes");
  (void)snprintf(astCmds[0].acArgHint, sizeof(astCmds[0].acArgHint), "[path]");
  ASSERT_EQ_INT(bf_chat_slash_update_acp(i64Bot, "sess_w1b", astCmds, 1u), DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"type\":\"ACP_U_COMMANDS\""));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"commands\":["));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"name\":\"review\""));

  memset(&stSlashW, 0, sizeof(stSlashW));
  stSlashW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_slash_exec(533, i64ConvA, i64Bot, "history", "", on_slash_cb, &stSlashW),
                DM_OK);
  wait_until_zero(&stSlashW.iPending);
  ASSERT_EQ_INT(stSlashW.iRc, DM_OK);
  ASSERT_EQ_STR(stSlashW.stOut.acMode, "builtin");
  ASSERT_TRUE(NULL != strstr(stSlashW.stOut.acOutput, "hello w1b plan and history"));

  memset(&stSlashW, 0, sizeof(stSlashW));
  stSlashW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_slash_exec(533, i64ConvA, i64Bot, "compact", "", on_slash_cb, &stSlashW),
                DM_OK);
  wait_until_zero(&stSlashW.iPending);
  ASSERT_EQ_INT(stSlashW.iRc, DM_OK);
  ASSERT_EQ_STR(stSlashW.stOut.acMode, "handoff_fallback");
  ASSERT_TRUE(stSlashW.stOut.bSessionReset);

  bf_chat__compact_reset_state();
  memset(&stPeekW, 0, sizeof(stPeekW));
  stPeekW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_peek_persisted(i64Bot, i64ConvA, w1b_on_peek_cb, &stPeekW), DM_OK);
  wait_until_zero(&stPeekW.iPending);
  ASSERT_EQ_INT(stPeekW.bPending, DM_TRUE);
  ASSERT_TRUE(NULL != strstr(stPeekW.acBuf, "[SESSION_HANDOFF mode="));

  printf("  [PASS] test_w1b_bf529_bf532_bf533_chat_core\n");
}

static void test_w1_qa_rework_error_frame_and_handoff_circuit(void)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stBW;
  bf_chat_msg_send_in_st stMIn;
  send_wait_st stSW;
  id_wait_st stIdW;
  bf_chat_handoff_trigger_in_st stTr;
  bf490_trig_wait_st stTrW;
  int64 i64Bot = 0;
  int64 i64Conv = 0;

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 534;
  stBIn.pcName = "QaW1ReworkBot";
  stBIn.pcVendor = "gemini";
  stBIn.pcModel = "gemini-3-flash";
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW), DM_OK);
  wait_until_zero(&stBW.iPending);
  ASSERT_EQ_INT(stBW.iRc, DM_OK);
  i64Bot = stBW.stOut.i64BotID;
  i64Conv = stBW.stOut.i64DmConvID;

  /* QA-W1-01: turn.finish error 首帧即带真实非空 error_code 与 error_message */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64Conv;
  stMIn.pcBodyText = "trigger missing cli error";
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_EQ_INT(stSW.iRc, DM_OK);

  g_stHook.acLastPushJson[0] = '\0';
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSW.stOut.i64TurnID, i64Conv, i64Bot,
                                    "[ACP Error] CLI executable not found for vendor 'gemini'",
                                    "{}", "error", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"kind\":\"error\""));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"error_code\":\"CLI_NOT_FOUND\""));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson,
                             "\"error_message\":\"CLI executable not found for vendor 'gemini'\""));

  /* QA-W1-03: 同一 blocker_fp 连续 2 次后第 3 次硬拦并推 HANDOFF_SAME_BLOCKER_CIRCUIT_OPEN */
  memset(&stTr, 0, sizeof(stTr));
  stTr.i64BotID = i64Bot;
  stTr.i64ConvID = i64Conv;
  stTr.pcReasonOpt = "manual";
  stTr.pcSelfSummaryOpt = "attempt 1";
  stTr.pcBlockerFpOpt = "fp_w1_qa_same_001";
  stTr.bManual = DM_TRUE;
  memset(&stTrW, 0, sizeof(stTrW));
  stTrW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_trigger(&stTr, bf490_on_trig_cb, &stTrW), DM_OK);
  wait_until_zero(&stTrW.iPending);
  ASSERT_EQ_INT(stTrW.iRc, DM_OK);

  stTr.pcSelfSummaryOpt = "attempt 2";
  memset(&stTrW, 0, sizeof(stTrW));
  stTrW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_trigger(&stTr, bf490_on_trig_cb, &stTrW), DM_OK);
  wait_until_zero(&stTrW.iPending);
  ASSERT_EQ_INT(stTrW.iRc, DM_OK);

  g_stHook.acLastPushJson[0] = '\0';
  stTr.pcSelfSummaryOpt = "attempt 3 must trip";
  ASSERT_EQ_INT(bf_chat_handoff_trigger(&stTr, bf490_on_trig_cb, &stTrW), DM_BUSY);
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "HANDOFF_SAME_BLOCKER_CIRCUIT_OPEN"));

  /* 手工无 blocker_fp 强制解封熔断 */
  stTr.pcBlockerFpOpt = NULL;
  stTr.pcSelfSummaryOpt = "manual clear circuit";
  stTr.bManual = DM_TRUE;
  memset(&stTrW, 0, sizeof(stTrW));
  stTrW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_trigger(&stTr, bf490_on_trig_cb, &stTrW), DM_OK);
  wait_until_zero(&stTrW.iPending);
  ASSERT_EQ_INT(stTrW.iRc, DM_OK);

  /* 非手工触发第 4 次/小时 -> 硬拦并推 HANDOFF_HOURLY_CAP_REACHED */
  g_stHook.acLastPushJson[0] = '\0';
  stTr.bManual = DM_FALSE;
  stTr.pcReasonOpt = "ai_self_handoff";
  ASSERT_EQ_INT(bf_chat_handoff_trigger(&stTr, bf490_on_trig_cb, &stTrW), DM_BUSY);
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "HANDOFF_HOURLY_CAP_REACHED"));

  printf("  [PASS] test_w1_qa_rework_error_frame_and_handoff_circuit\n");
}

typedef struct w2b_asset_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
} w2b_asset_wait_st;

static void on_w2b_asset_id(dm_in int iRc, dm_in int64 i64AssetID, dm_io void *pvUser)
{
  w2b_asset_wait_st *pstW = (w2b_asset_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64ID = i64AssetID;
  pstW->iPending--;
}

static void on_w2b_asset_op(dm_in int iRc, dm_io void *pvUser)
{
  w2b_asset_wait_st *pstW = (w2b_asset_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static void test_w2b_chat_features(void)
{
  bf_chat_role_st stRole;
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stBW;
  bot_get_wait_st stBotGetW;
  id_wait_st stIdW;
  send_wait_st stSendW;
  wake_wait_st stWakeW;
  unread_wait_st stUnrW;
  bf_chat_wake_req_st stWakeReq;
  bf_chat_msg_send_in_st stMIn;
  int64 i64Proj = 9701;
  int64 i64RoleID = 0;
  int64 i64BotA = 0;
  int64 i64BotB = 0;
  int64 i64ConvA = 0;
  int64 i64ConvB = 0;
  int64 i64GroupConv = 0;
  int64 i64MgrBot = 0;

  /* 1. TC-L1-49: W1 P2 空指针判空顺序防崩溃 */
  bf_chat__timeline_emit_finish_msg_push(NULL);

  /* 2. BF-540: chat_bot LEFT JOIN chat_role 联查回填 role_prompt */
  memset(&stRole, 0, sizeof(stRole));
  stRole.i64ProjID = i64Proj;
  (void)snprintf(stRole.acName, sizeof(stRole.acName), "W2BCoreDev");
  (void)snprintf(stRole.acRolePrompt, sizeof(stRole.acRolePrompt),
                 "Strict C11 systems engineer role prompt");
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_role_upsert(&stRole, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64RoleID = stIdW.i64ID;

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = i64Proj;
  stBIn.pcName = "W2BMgr";
  stBIn.pcVendor = "claude";
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW), DM_OK);
  wait_until_zero(&stBW.iPending);
  ASSERT_EQ_INT(stBW.iRc, DM_OK);
  i64MgrBot = stBW.stOut.i64BotID;

  stBIn.pcName = "W2BBotA";
  stBIn.i64RoleID = i64RoleID;
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW), DM_OK);
  wait_until_zero(&stBW.iPending);
  ASSERT_EQ_INT(stBW.iRc, DM_OK);
  i64BotA = stBW.stOut.i64BotID;
  i64ConvA = stBW.stOut.i64DmConvID;

  memset(&stBotGetW, 0, sizeof(stBotGetW));
  stBotGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_get(i64BotA, on_bot_get_cb, &stBotGetW), DM_OK);
  wait_until_zero(&stBotGetW.iPending);
  ASSERT_EQ_INT(stBotGetW.iRc, DM_OK);
  ASSERT_EQ_STR(stBotGetW.stBot.acRolePrompt, "Strict C11 systems engineer role prompt");

  stBIn.pcName = "W2BBotB";
  stBIn.i64RoleID = 0;
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW), DM_OK);
  wait_until_zero(&stBW.iPending);
  ASSERT_EQ_INT(stBW.iRc, DM_OK);
  i64BotB = stBW.stOut.i64BotID;
  i64ConvB = stBW.stOut.i64DmConvID;

  /* 3. BF-537: bf_chat_conv_ensure_dm_human 幂等返回现有 dm_human */
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_ensure_dm_human(i64Proj, i64BotA, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  ASSERT_EQ_INT(stIdW.i64ID, i64ConvA);

  /* 4. TC-L1-13 & TC-L1-14: Skills/Prompts 按 acct_asset_assign & enabled 过滤与首轮 <=2KB 注入 */
  {
    w2b_asset_wait_st stAW;
    bf_acct_asset_in_st stAIn;
    int64 i64S1 = 0;
    int64 i64S2 = 0;
    int64 i64S3 = 0;
    int64 i64P1 = 0;
    int64 i64P2 = 0;
    bf_slash_cmd_st astCmds[64];
    uint32 u32CmdCnt = 0u;
    uint32 u32I = 0u;
    bool_t bFoundS1 = DM_FALSE;
    bool_t bFoundS2 = DM_FALSE;
    bool_t bFoundS3 = DM_FALSE;
    bool_t bFoundP1 = DM_FALSE;
    bool_t bFoundP2 = DM_FALSE;
    bf_biz_chat_hooks_st stDefHooks;

    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
    dm_set_init_phase(DM_FALSE);

    /* S1: 分配给 BotA 且 enabled=true */
    memset(&stAIn, 0, sizeof(stAIn));
    stAIn.pcKind = "skill";
    stAIn.pcName = "skill-alpha";
    stAIn.pcSource = "custom";
    stAIn.pcSpecJson =
        "{\"enabled\":true,\"summary\":\"Alpha skill summary\",\"path\":\"/s/a.md\"}";
    memset(&stAW, 0, sizeof(stAW));
    stAW.iPending = 1;
    ASSERT_EQ_INT(acct_asset_upsert(&stAIn, on_w2b_asset_id, &stAW), DM_OK);
    wait_until_zero(&stAW.iPending);
    ASSERT_EQ_INT(stAW.iRc, DM_OK);
    i64S1 = stAW.i64ID;

    memset(&stAW, 0, sizeof(stAW));
    stAW.iPending = 1;
    ASSERT_EQ_INT(acct_asset_assign(i64Proj, i64BotA, i64S1, DM_TRUE, on_w2b_asset_op, &stAW),
                  DM_OK);
    wait_until_zero(&stAW.iPending);
    ASSERT_EQ_INT(stAW.iRc, DM_OK);

    /* S2: 分配给 BotB 且 enabled=true（BotA 不可见） */
    stAIn.pcName = "skill-beta";
    stAIn.pcSpecJson = "{\"enabled\":true,\"summary\":\"Beta skill summary\"}";
    memset(&stAW, 0, sizeof(stAW));
    stAW.iPending = 1;
    ASSERT_EQ_INT(acct_asset_upsert(&stAIn, on_w2b_asset_id, &stAW), DM_OK);
    wait_until_zero(&stAW.iPending);
    i64S2 = stAW.i64ID;
    memset(&stAW, 0, sizeof(stAW));
    stAW.iPending = 1;
    ASSERT_EQ_INT(acct_asset_assign(i64Proj, i64BotB, i64S2, DM_TRUE, on_w2b_asset_op, &stAW),
                  DM_OK);
    wait_until_zero(&stAW.iPending);

    /* S3: 分配给 BotA 但 enabled=false */
    stAIn.pcName = "skill-disabled";
    stAIn.pcSpecJson = "{\"enabled\":false,\"summary\":\"Disabled skill\"}";
    memset(&stAW, 0, sizeof(stAW));
    stAW.iPending = 1;
    ASSERT_EQ_INT(acct_asset_upsert(&stAIn, on_w2b_asset_id, &stAW), DM_OK);
    wait_until_zero(&stAW.iPending);
    i64S3 = stAW.i64ID;
    memset(&stAW, 0, sizeof(stAW));
    stAW.iPending = 1;
    ASSERT_EQ_INT(acct_asset_assign(i64Proj, i64BotA, i64S3, DM_TRUE, on_w2b_asset_op, &stAW),
                  DM_OK);
    wait_until_zero(&stAW.iPending);

    /* P1: slash_template（仅出现在 / 菜单，不注入系统提示） */
    stAIn.pcKind = "prompt";
    stAIn.pcName = "prompt-tpl";
    stAIn.pcSpecJson =
        "{\"enabled\":true,\"mode\":\"slash_template\",\"content\":\"Review checklist template\"}";
    memset(&stAW, 0, sizeof(stAW));
    stAW.iPending = 1;
    ASSERT_EQ_INT(acct_asset_upsert(&stAIn, on_w2b_asset_id, &stAW), DM_OK);
    wait_until_zero(&stAW.iPending);
    i64P1 = stAW.i64ID;
    memset(&stAW, 0, sizeof(stAW));
    stAW.iPending = 1;
    ASSERT_EQ_INT(acct_asset_assign(i64Proj, i64BotA, i64P1, DM_TRUE, on_w2b_asset_op, &stAW),
                  DM_OK);
    wait_until_zero(&stAW.iPending);

    /* P2: system_append（仅注入 BotA 首轮系统提示，不进入 / 模板） */
    stAIn.pcName = "prompt-sys";
    stAIn.pcSpecJson = "{\"enabled\":true,\"mode\":\"system_append\",\"content\":\"Always output "
                       "concise Chinese\"}";
    memset(&stAW, 0, sizeof(stAW));
    stAW.iPending = 1;
    ASSERT_EQ_INT(acct_asset_upsert(&stAIn, on_w2b_asset_id, &stAW), DM_OK);
    wait_until_zero(&stAW.iPending);
    i64P2 = stAW.i64ID;
    memset(&stAW, 0, sizeof(stAW));
    stAW.iPending = 1;
    ASSERT_EQ_INT(acct_asset_assign(i64Proj, i64BotA, i64P2, DM_TRUE, on_w2b_asset_op, &stAW),
                  DM_OK);
    wait_until_zero(&stAW.iPending);

    /* 验证默认 pfListSkills 钩子严格过滤 S1 + P1（排除 S2/S3/P2） */
    memset(&stDefHooks, 0, sizeof(stDefHooks));
    bf_chat_wire_default_hooks(&stDefHooks);
    ASSERT_TRUE(NULL != stDefHooks.pfListSkills);
    ASSERT_EQ_INT(stDefHooks.pfListSkills(i64Proj, i64BotA, astCmds, 64u, &u32CmdCnt, NULL), DM_OK);
    for (u32I = 0u; u32I < u32CmdCnt; u32I++)
    {
      if (0 == strcmp(astCmds[u32I].acName, "skill-alpha"))
        bFoundS1 = DM_TRUE;
      if (0 == strcmp(astCmds[u32I].acName, "skill-beta"))
        bFoundS2 = DM_TRUE;
      if (0 == strcmp(astCmds[u32I].acName, "skill-disabled"))
        bFoundS3 = DM_TRUE;
      if (0 == strcmp(astCmds[u32I].acName, "prompt-tpl"))
        bFoundP1 = DM_TRUE;
      if (0 == strcmp(astCmds[u32I].acName, "prompt-sys"))
        bFoundP2 = DM_TRUE;
    }
    ASSERT_TRUE(bFoundS1);
    ASSERT_TRUE(!bFoundS2);
    ASSERT_TRUE(!bFoundS3);
    ASSERT_TRUE(bFoundP1);
    ASSERT_TRUE(!bFoundP2);

    /* 追加 30 个长摘要 Skill 给 BotA 检验 [AVAILABLE_SKILLS] 严格 <= 2048B */
    for (u32I = 0u; u32I < 30u; u32I++)
    {
      char acSName[64];
      char acSpec[384];
      (void)snprintf(acSName, sizeof(acSName), "skill-bulk-%02u", (unsigned)u32I);
      (void)snprintf(
          acSpec, sizeof(acSpec),
          "{\"enabled\":true,\"summary\":\"Bulk skill %02u description text padding to verify "
          "strict 2048 byte progressive index budget limit without overflowing context\","
          "\"path\":\"/skills/bulk_%02u.md\"}",
          (unsigned)u32I, (unsigned)u32I);
      stAIn.pcKind = "skill";
      stAIn.pcName = acSName;
      stAIn.pcSpecJson = acSpec;
      int64 i64BulkID = 0;
      memset(&stAW, 0, sizeof(stAW));
      stAW.iPending = 1;
      ASSERT_EQ_INT(acct_asset_upsert(&stAIn, on_w2b_asset_id, &stAW), DM_OK);
      wait_until_zero(&stAW.iPending);
      i64BulkID = stAW.i64ID;
      memset(&stAW, 0, sizeof(stAW));
      stAW.iPending = 1;
      ASSERT_EQ_INT(acct_asset_assign(i64Proj, i64BotA, i64BulkID, DM_TRUE, on_w2b_asset_op, &stAW),
                    DM_OK);
      wait_until_zero(&stAW.iPending);
    }

    /* BotA 新建会话首轮消息 -> 注入 [AVAILABLE_SKILLS] (<=2048B) + [BOT_SYSTEM_PROMPTS] (P2 仅) */
    g_stHook.acLastDispatchPrompt[0] = '\0';
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = i64ConvA;
    stMIn.pcBodyText = "First turn check";
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    ASSERT_EQ_INT(stSendW.iRc, DM_OK);
    {
      const char *pcSkStart = strstr(g_stHook.acLastDispatchPrompt, "[AVAILABLE_SKILLS]");
      const char *pcPrStart = strstr(g_stHook.acLastDispatchPrompt, "[BOT_SYSTEM_PROMPTS]");
      ASSERT_TRUE(NULL != pcSkStart);
      ASSERT_TRUE(NULL != pcPrStart);
      ASSERT_TRUE((size_t)(pcPrStart - pcSkStart) <= 2048u);
      ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "skill-alpha"));
      ASSERT_TRUE(NULL == strstr(g_stHook.acLastDispatchPrompt, "skill-beta"));
      ASSERT_TRUE(NULL == strstr(g_stHook.acLastDispatchPrompt, "skill-disabled"));
      ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "Always output concise Chinese"));
      ASSERT_TRUE(NULL == strstr(g_stHook.acLastDispatchPrompt, "Review checklist template"));
    }

    /* 结束首轮并发第二轮：不再重复注入 */
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, i64ConvA, i64BotA, "done1", "{}",
                                      "done", on_id_cb, &stIdW),
                  DM_OK);
    wait_until_zero(&stIdW.iPending);

    g_stHook.acLastDispatchPrompt[0] = '\0';
    stMIn.pcBodyText = "Second turn check";
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    ASSERT_TRUE(NULL == strstr(g_stHook.acLastDispatchPrompt, "[AVAILABLE_SKILLS]"));
    ASSERT_TRUE(NULL == strstr(g_stHook.acLastDispatchPrompt, "[BOT_SYSTEM_PROMPTS]"));

    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, i64ConvA, i64BotA, "done2", "{}",
                                      "done", on_id_cb, &stIdW),
                  DM_OK);
    wait_until_zero(&stIdW.iPending);

    bf_svc_usage_fini();
  }

  /* 5. TC-L1-39: 分级防乒乓（有序任务链放宽 12/32 + 自由聊同对无进展 4 轮熔断 + 重置） */
  {
    int64 ai64Members[3];
    uint32 u32R = 0u;

    bf_chat_conv_create_in_st stCIn;
    ai64Members[0] = i64MgrBot;
    ai64Members[1] = i64BotA;
    ai64Members[2] = i64BotB;
    memset(&stCIn, 0, sizeof(stCIn));
    stCIn.i64ProjID = i64Proj;
    stCIn.pcKind = "named_group";
    stCIn.pcTitle = "W2BGroup";
    stCIn.pi64MemberBotIDs = ai64Members;
    stCIn.u32MemberCount = 3u;
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stIdW), DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);
    i64GroupConv = stIdW.i64ID;

    /* 有序任务链（真实 system 派发）：depth=10, count=20 放行；depth=12 -> next 13 截断；count=32
     * -> next 33 截断 */
    memset(&stWakeReq, 0, sizeof(stWakeReq));
    stWakeReq.i64ConvID = i64GroupConv;
    stWakeReq.i64SenderBotID = 0;
    stWakeReq.pcSenderType = "system";
    stWakeReq.pcBodyText = "[任务派发 #1] 请 @W2BBotA 执行";
    stWakeReq.bTriggerWake = DM_TRUE;
    stWakeReq.u32CurChainDepth = 10u;
    stWakeReq.u32CurChainCount = 20u;
    memset(&stWakeW, 0, sizeof(stWakeW));
    stWakeW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
    wait_until_zero(&stWakeW.iPending);
    ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
    ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 1);
    ASSERT_EQ_INT(stWakeW.stRes.au32WantWake[0], 3);

    stWakeReq.u32CurChainDepth = 12u;
    stWakeReq.u32CurChainCount = 21u;
    memset(&stWakeW, 0, sizeof(stWakeW));
    stWakeW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
    wait_until_zero(&stWakeW.iPending);
    ASSERT_EQ_INT(stWakeW.iRc, BF_CHAT_E_PINGPONG_LIMIT);

    stWakeReq.u32CurChainDepth = 5u;
    stWakeReq.u32CurChainCount = 32u;
    memset(&stWakeW, 0, sizeof(stWakeW));
    stWakeW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
    wait_until_zero(&stWakeW.iPending);
    ASSERT_EQ_INT(stWakeW.iRc, BF_CHAT_E_PINGPONG_LIMIT);

    /* 非任务自由聊天：同对 (BotA, BotB) 无任务进展下前 3 轮放行、第 4 轮精准熔断 */
    /* BF-649: 先消费前序系统任务派发留下的 BotA 待醒行，并逐轮模拟对端消费与收尾 */
    {
      dispatch_wait_st stDispW;
      memset(&stDispW, 0, sizeof(stDispW));
      stDispW.iPending = 1;
      ASSERT_EQ_INT(bf_chat_wake_dispatch_queued(i64GroupConv, i64BotA, on_dispatch_cb, &stDispW),
                    DM_OK);
      wait_until_zero(&stDispW.iPending);
      if ((DM_OK == stDispW.iRc) && (stDispW.i64TurnID > 0))
      {
        memset(&stIdW, 0, sizeof(stIdW));
        stIdW.iPending = 1;
        ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64GroupConv, i64BotA, "init", "{}",
                                          "done", on_id_cb, &stIdW),
                      DM_OK);
        wait_until_zero(&stIdW.iPending);
      }
    }
    bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE);
    stWakeReq.pcSenderType = "bot";
    stWakeReq.u32CurChainDepth = 0u;
    stWakeReq.u32CurChainCount = 0u;
    for (u32R = 0u; u32R < (BF_CHAT_PAIR_PINGPONG_MAX - 1u); u32R++)
    {
      char acRoundBody[64];
      int64 i64TargetBot = (0u == (u32R % 2u)) ? i64BotB : i64BotA;
      dispatch_wait_st stDispW;
      (void)snprintf(acRoundBody, sizeof(acRoundBody),
                     (0u == (u32R % 2u)) ? "你好 @W2BBotB 聊聊 #%u" : "收到 @W2BBotA 继续聊 #%u",
                     (unsigned)u32R);
      stWakeReq.i64SenderBotID = (0u == (u32R % 2u)) ? i64BotA : i64BotB;
      stWakeReq.pcBodyText = acRoundBody;
      memset(&stWakeW, 0, sizeof(stWakeW));
      stWakeW.iPending = 1;
      ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
      wait_until_zero(&stWakeW.iPending);
      ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
      /* 模拟对端完成本轮消费与收尾，保证下轮是真实交替回复而非未消费突发连发 */
      memset(&stDispW, 0, sizeof(stDispW));
      stDispW.iPending = 1;
      ASSERT_EQ_INT(
          bf_chat_wake_dispatch_queued(i64GroupConv, i64TargetBot, on_dispatch_cb, &stDispW),
          DM_OK);
      wait_until_zero(&stDispW.iPending);
      if ((DM_OK == stDispW.iRc) && (stDispW.i64TurnID > 0))
      {
        memset(&stIdW, 0, sizeof(stIdW));
        stIdW.iPending = 1;
        ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64GroupConv, i64TargetBot, "ok", "{}",
                                          "done", on_id_cb, &stIdW),
                      DM_OK);
        wait_until_zero(&stIdW.iPending);
      }
    }
    /* 第 4 轮（达到同对无进展 4 轮阈值）必须熔断 */
    stWakeReq.i64SenderBotID = i64BotB;
    stWakeReq.pcBodyText = "再来一轮 @W2BBotA";
    memset(&stWakeW, 0, sizeof(stWakeW));
    stWakeW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
    wait_until_zero(&stWakeW.iPending);
    ASSERT_EQ_INT(stWakeW.iRc, BF_CHAT_E_PINGPONG_LIMIT);

    /* 进展重置（bf_chat_reset_proj_pingpong）后可恢复通信 */
    bf_chat_reset_proj_pingpong(i64Proj, DM_FALSE);
    memset(&stWakeW, 0, sizeof(stWakeW));
    stWakeW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
    wait_until_zero(&stWakeW.iPending);
    ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
  }

  /* 6. TC-L1-41: 本轮调用 bf_chat_mark_bot_task_submitted 后严格抑制二次 [子 Bot 回复] 800 字中继
   */
  {
    int64 i64TurnB = 0;

    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = i64ConvB;
    stMIn.i64TargetBotID = i64BotB;
    stMIn.pcSenderType = "system";
    stMIn.pcBodyText = "[任务派发 #99] 请执行并提审";
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    ASSERT_EQ_INT(stSendW.iRc, DM_OK);
    i64TurnB = stSendW.stOut.i64TurnID;

    /* 模拟 BotB 在本轮中调用了 bf_task_submit -> 置位抑制标记 */
    bf_chat_mark_bot_task_submitted(i64BotB);

    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_turn_finish(i64TurnB, i64ConvB, i64BotB,
                                      "任务已完成并提审，附带超长 1200 字报告", "{}", "done",
                                      on_id_cb, &stIdW),
                  DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);

    /* 管理 Bot 严禁收到任何二次 [子 Bot 回复 @W2BBotB] 中继唤醒（want_wake>0 为 0 且未派发） */
    {
      uint32 u32W = 0u;
      uint32 u32WakeRows = 0u;
      memset(&stUnrW, 0, sizeof(stUnrW));
      stUnrW.iPending = 1;
      ASSERT_EQ_INT(bf_chat_unread_list(i64MgrBot, DM_TRUE, on_unread_cb, &stUnrW), DM_OK);
      wait_until_zero(&stUnrW.iPending);
      ASSERT_EQ_INT(stUnrW.iRc, DM_OK);
      for (u32W = 0u; u32W < stUnrW.u32Count; u32W++)
      {
        if (stUnrW.astItems[u32W].u32WantWake > 0u)
        {
          u32WakeRows++;
        }
      }
      ASSERT_EQ_INT(u32WakeRows, 0);
      ASSERT_TRUE(g_stHook.i64LastDispatchBotID != i64MgrBot);
    }
  }

  printf("  [PASS] test_w2b_chat_features (TC-L1-13/14/39/41/49 + BF-537/540)\n");
}

static void test_w3_bf543_bf544_steer_and_lifecycle_push(void)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stAgyW;
  bot_create_wait_st stClW;
  bf_chat_conv_create_in_st stCIn;
  id_wait_st stIdW;
  rc_wait_st stRcW;
  bf_chat_msg_send_in_st stMIn;
  send_wait_st stSW1;
  send_wait_st stSW2;
  bf_biz_chat_hooks_st stSavedHooks = g_stBfChatMgr.stHooks;
  bool_t bSawBotCreated = DM_FALSE;
  bool_t bSawDmConvCreated = DM_FALSE;
  bool_t bSawBotDeleted = DM_FALSE;
  bool_t bSawGrpConvCreated = DM_FALSE;
  uint32 u32I = 0u;

  /* 1. BF-544: bot_created 21+ 键正本 + 同步 dm_human conv_created（kind 严禁错写） */
  g_stHook.u32PushCount = 0u;
  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 4;
  stBIn.pcName = "W3AgyBot";
  stBIn.pcRole = "核心研发";
  stBIn.pcVendor = "agy";
  stBIn.pcModel = "gemini-4-neon-high";
  stBIn.pcEffort = "high";
  stBIn.pcPermMode = "default";
  stBIn.pcAvatarJson = "{\"icon\":\"bot\"}";
  stBIn.bPinned = DM_TRUE;
  stBIn.bHandoffSummary = DM_TRUE;
  memset(&stAgyW, 0, sizeof(stAgyW));
  stAgyW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stAgyW), DM_OK);
  wait_until_zero(&stAgyW.iPending);
  ASSERT_EQ_INT(stAgyW.iRc, DM_OK);
  ASSERT_TRUE(stAgyW.stOut.i64BotID > 0);
  ASSERT_TRUE(stAgyW.stOut.i64DmConvID > 0);

  for (u32I = 0u; (u32I < g_stHook.u32PushCount) && (u32I < TEST_PUSH_HIST_MAX); u32I++)
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD =
        dm_json_read(g_stHook.aacPushJson[u32I], strlen(g_stHook.aacPushJson[u32I]), 16384u, &iErr);
    const dm_json_val_t *pstR = (NULL != pstD) ? dm_json_doc_root(pstD) : NULL;
    if ((BF_CHAT_TOPIC_BOT == g_stHook.au16PushTopic[u32I]) && (NULL != pstR) &&
        (0 == strcmp(dm_json_str(pstR, "/event", ""), "bot_created")))
    {
      ASSERT_EQ_STR(dm_json_str(pstR, "/kind", ""), "bot_created");
      ASSERT_EQ_INT(dm_json_int(pstR, "/bot_id", 0), stAgyW.stOut.i64BotID);
      ASSERT_EQ_STR(dm_json_str(pstR, "/bot_uid", ""), stAgyW.stOut.acBotUID);
      ASSERT_EQ_INT(dm_json_int(pstR, "/proj_id", 0), 4);
      ASSERT_EQ_INT(dm_json_int(pstR, "/group_id", -1), 0);
      ASSERT_EQ_STR(dm_json_str(pstR, "/name", ""), "W3AgyBot");
      ASSERT_EQ_STR(dm_json_str(pstR, "/role", ""), "核心研发");
      ASSERT_EQ_STR(dm_json_str(pstR, "/vendor", ""), "agy");
      ASSERT_EQ_STR(dm_json_str(pstR, "/model", ""), "gemini-4-neon-high");
      ASSERT_EQ_STR(dm_json_str(pstR, "/effort", ""), "high");
      ASSERT_EQ_STR(dm_json_str(pstR, "/perm_mode", ""), "default");
      ASSERT_EQ_STR(dm_json_str(pstR, "/avatar_json", ""), "{\"icon\":\"bot\"}");
      ASSERT_TRUE('\0' != dm_json_str(pstR, "/exec_device_id", "")[0]);
      ASSERT_EQ_INT(dm_json_int(pstR, "/dm_conv_id", 0), stAgyW.stOut.i64DmConvID);
      ASSERT_EQ_INT(dm_json_bool(pstR, "/pinned", DM_FALSE), DM_TRUE);
      ASSERT_EQ_INT(dm_json_bool(pstR, "/hidden", DM_TRUE), DM_FALSE);
      ASSERT_EQ_INT(dm_json_int(pstR, "/sort_order", -1), 0);
      ASSERT_EQ_INT(dm_json_int(pstR, "/bind_epoch", 0), 1);
      ASSERT_EQ_INT(dm_json_bool(pstR, "/handoff_summary", DM_FALSE), DM_TRUE);
      bSawBotCreated = DM_TRUE;
    }
    if ((BF_CHAT_TOPIC_CONV == g_stHook.au16PushTopic[u32I]) && (NULL != pstR) &&
        (0 == strcmp(dm_json_str(pstR, "/event", ""), "conv_created")))
    {
      ASSERT_EQ_INT(dm_json_int(pstR, "/conv_id", 0), stAgyW.stOut.i64DmConvID);
      ASSERT_EQ_INT(dm_json_int(pstR, "/proj_id", 0), 4);
      ASSERT_EQ_STR(dm_json_str(pstR, "/kind", ""), "dm_human");
      ASSERT_EQ_STR(dm_json_str(pstR, "/title", ""), "W3AgyBot");
      ASSERT_EQ_INT(dm_json_int(pstR, "/member_bot_ids/0", 0), stAgyW.stOut.i64BotID);
      bSawDmConvCreated = DM_TRUE;
    }
    if (NULL != pstD)
    {
      dm_json_doc_free(pstD);
    }
  }
  ASSERT_TRUE(bSawBotCreated);
  ASSERT_TRUE(bSawDmConvCreated);

  /* 2. BF-622 F-1b 纯透传：同会话就绪原生 steer；跨会话人类发话走 PREEMPT_HUMAN（0 DM_BUSY） */
  g_stBfChatMgr.stHooks.pfCanSteer = bf475_hook_can_steer;
  g_stBfChatMgr.stHooks.pfOnSteer = bf475_hook_on_steer;
  g_stBfChatMgr.stHooks.pfOnInterruptAndSend = bf475_hook_on_interrupt;

  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stAgyW.stOut.i64DmConvID;
  stMIn.pcBodyText = "agy active turn";
  memset(&stSW1, 0, sizeof(stSW1));
  stSW1.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW1), DM_OK);
  wait_until_zero(&stSW1.iPending);
  ASSERT_EQ_INT(stSW1.iRc, DM_OK);

  /* 2a. agy 同会话忙碌发话 -> 纯透传原生插队 steered */
  g_u32Bf475SteerCnt = 0u;
  stMIn.pcBodyText = "agy steer ready msg";
  stMIn.eDeliveryMode = BF_DELIVERY_AUTO;
  memset(&stSW2, 0, sizeof(stSW2));
  stSW2.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW2), DM_OK);
  wait_until_zero(&stSW2.iPending);
  ASSERT_EQ_INT(stSW2.iRc, DM_OK);
  ASSERT_EQ_STR(stSW2.stOut.acActualDeliveryMode, "steered");
  ASSERT_EQ_INT(g_u32Bf475SteerCnt, 1u);

  /* 2b. BF-648: agy 跨会话活跃轮（DM 活跃，群聊人类发话） -> 废除跨窗硬掐断，改为真 DB
   * 入队等待自然结束 */
  g_u32Bf475InterruptCnt = 0u;
  {
    int64 ai64CrossM[1];
    id_wait_st stCrossConvW;
    send_wait_st stCrossQ;
    ai64CrossM[0] = stAgyW.stOut.i64BotID;
    memset(&stCIn, 0, sizeof(stCIn));
    stCIn.i64ProjID = 4;
    stCIn.pcKind = "named_group";
    stCIn.pcTitle = "W3CrossConvSteer";
    stCIn.pi64MemberBotIDs = ai64CrossM;
    stCIn.u32MemberCount = 1u;
    memset(&stCrossConvW, 0, sizeof(stCrossConvW));
    stCrossConvW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stCrossConvW), DM_OK);
    wait_until_zero(&stCrossConvW.iPending);
    ASSERT_EQ_INT(stCrossConvW.iRc, DM_OK);

    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = stCrossConvW.i64ID;
    stMIn.pcBodyText = "@W3AgyBot cross conv queue";
    stMIn.eDeliveryMode = BF_DELIVERY_AUTO;
    memset(&stCrossQ, 0, sizeof(stCrossQ));
    stCrossQ.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stCrossQ), DM_OK);
    wait_until_zero(&stCrossQ.iPending);
    ASSERT_EQ_INT(stCrossQ.iRc, DM_OK);
    ASSERT_EQ_STR(stCrossQ.stOut.acActualDeliveryMode, "queued");
    ASSERT_EQ_INT(stCrossQ.stOut.eQueueState, BF_QSTATE_QUEUED);
    ASSERT_EQ_INT(stCrossQ.stOut.bExecDeviceOffline, DM_FALSE);
    ASSERT_EQ_INT(g_u32Bf475InterruptCnt, 0u);
  }

  /* 3. 创建第二个 Bot 用于下方 BF-544 群聊测试 */
  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 4;
  stBIn.pcName = "W3GeminiNoSteerBot";
  stBIn.pcVendor = "gemini";
  stBIn.pcModel = "gemini-2.5-pro";
  memset(&stClW, 0, sizeof(stClW));
  stClW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stClW), DM_OK);
  wait_until_zero(&stClW.iPending);
  ASSERT_EQ_INT(stClW.iRc, DM_OK);
  g_stBfChatMgr.stHooks = stSavedHooks;

  /* 4. BF-544: named_group conv_created 补齐完整字段 + bot_deleted 推送 */
  g_stHook.u32PushCount = 0u;
  {
    int64 ai64Members[2];
    ai64Members[0] = stAgyW.stOut.i64BotID;
    ai64Members[1] = stClW.stOut.i64BotID;
    memset(&stCIn, 0, sizeof(stCIn));
    stCIn.i64ProjID = 4;
    stCIn.pcKind = "named_group";
    stCIn.pcTitle = "W3讨论组";
    stCIn.pi64MemberBotIDs = ai64Members;
    stCIn.u32MemberCount = 2u;
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stIdW), DM_OK);
  }
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  for (u32I = 0u; (u32I < g_stHook.u32PushCount) && (u32I < TEST_PUSH_HIST_MAX); u32I++)
  {
    if ((BF_CHAT_TOPIC_CONV == g_stHook.au16PushTopic[u32I]) &&
        (NULL != strstr(g_stHook.aacPushJson[u32I], "\"kind\":\"named_group\"")) &&
        (NULL != strstr(g_stHook.aacPushJson[u32I], "\"proj_id\":4")) &&
        (NULL != strstr(g_stHook.aacPushJson[u32I], "\"title\":\"W3讨论组\"")) &&
        (NULL != strstr(g_stHook.aacPushJson[u32I], "\"member_bot_ids\":[")))
    {
      bSawGrpConvCreated = DM_TRUE;
    }
  }
  ASSERT_TRUE(bSawGrpConvCreated);

  g_stHook.u32PushCount = 0u;
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_delete(stAgyW.stOut.i64BotID, on_rc_cb, &stRcW), DM_OK);
  wait_until_zero(&stRcW.iPending);
  ASSERT_EQ_INT(stRcW.iRc, DM_OK);
  for (u32I = 0u; (u32I < g_stHook.u32PushCount) && (u32I < TEST_PUSH_HIST_MAX); u32I++)
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD =
        dm_json_read(g_stHook.aacPushJson[u32I], strlen(g_stHook.aacPushJson[u32I]), 4096u, &iErr);
    const dm_json_val_t *pstR = (NULL != pstD) ? dm_json_doc_root(pstD) : NULL;
    if ((BF_CHAT_TOPIC_BOT == g_stHook.au16PushTopic[u32I]) && (NULL != pstR) &&
        (0 == strcmp(dm_json_str(pstR, "/event", ""), "bot_deleted")))
    {
      ASSERT_EQ_INT(dm_json_int(pstR, "/bot_id", 0), stAgyW.stOut.i64BotID);
      ASSERT_EQ_INT(dm_json_int(pstR, "/proj_id", 0), 4);
      bSawBotDeleted = DM_TRUE;
    }
    if (NULL != pstD)
    {
      dm_json_doc_free(pstD);
    }
  }
  ASSERT_TRUE(bSawBotDeleted);
  printf("  [PASS] test_w3_bf543_bf544_steer_and_lifecycle_push\n");
}

typedef struct w4_rl_wait
{
  int iPending;
  int iRc;
  bf_chat_redline_state_st stState;
} w4_rl_wait_st;

static void on_w4_rl_cb(dm_in int iRc, dm_in const bf_chat_redline_state_st *pstState,
                        dm_io void *pvUser)
{
  w4_rl_wait_st *pstW = (w4_rl_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstState)
    pstW->stState = *pstState;
  pstW->iPending = 0;
}

typedef struct w4_memsnap_wait
{
  int iPending;
  int iRc;
  int64 i64GMs;
  int64 i64BMs;
  char acGlobal[512];
  char acBot[512];
} w4_memsnap_wait_st;

static void on_w4_memsnap_cb(dm_in int iRc, dm_in const bf_chat_memory_snapshot_st *pstSnap,
                             dm_io void *pvUser)
{
  w4_memsnap_wait_st *pstW = (w4_memsnap_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstSnap)
  {
    pstW->i64GMs = pstSnap->i64GlobalUpdatedMs;
    pstW->i64BMs = pstSnap->i64BotUpdatedMs;
    if (NULL != pstSnap->pcGlobalContent)
      (void)snprintf(pstW->acGlobal, sizeof(pstW->acGlobal), "%s", pstSnap->pcGlobalContent);
    if (NULL != pstSnap->pcBotContent)
      (void)snprintf(pstW->acBot, sizeof(pstW->acBot), "%s", pstSnap->pcBotContent);
  }
  pstW->iPending = 0;
}

static uint32 g_u32W4PreInvalidated = 0u;
static void on_w4_pre_invalidate(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_io void *pvUser)
{
  (void)i64BotID;
  (void)i64ConvID;
  (void)pvUser;
  g_u32W4PreInvalidated++;
}

typedef struct w4_io_job
{
  int iRc;
  int iPending;
  int64 i64ConvID;
  int64 i64U1;
  int64 i64U2;
  bool_t bFoundTrace;
  char acTraceBlocks[256];
  int64 i64TraceThinkMs;
  bool_t bSyncSerOk;
  int64 i64MappedReplyTo;
  char acMappedCard[256];
} w4_io_job_st;

static int w4_io_roundtrip_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  w4_io_job_st *pstJ = (w4_io_job_st *)pvUser;
  char *pcExtra = NULL;
  char *pcRedacted = NULL;
  bf_chat_import_counts_st stCnt;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  (void)dm_db_exec(
      pstDb,
      "CREATE TABLE IF NOT EXISTS chat_proj (id INTEGER PRIMARY KEY, proj_uid TEXT, archived "
      "INTEGER DEFAULT 0);"
      "INSERT OR IGNORE INTO chat_proj(id, proj_uid, archived) VALUES(401, 'proj_w4_401', 0);");
  iRc = bf_chat_export_extra_db(pstDb, DM_TRUE, &pcExtra, &pcRedacted);

  if ((DM_OK == iRc) && (NULL != pcExtra))
  {
    if (NULL != strstr(pcExtra, "\"turn_trace\""))
      pstJ->bFoundTrace = DM_TRUE;
    memset(&stCnt, 0, sizeof(stCnt));
    iRc = bf_chat_import_extra_db(pstDb, "w4_roundtrip", pcExtra, strlen(pcExtra), NULL, &stCnt);
    if ((DM_OK == iRc) &&
        (DM_OK == dm_db_prep(pstDb,
                             "SELECT blocks_json, thinking_ms FROM chat_msg "
                             "WHERE msg_kind='turn_trace' ORDER BY id DESC LIMIT 1;",
                             &pstS)))
    {
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        (void)snprintf(pstJ->acTraceBlocks, sizeof(pstJ->acTraceBlocks), "%s",
                       dm_db_col_text(pstS, 0));
        pstJ->i64TraceThinkMs = dm_db_col_int64(pstS, 1);
      }
      dm_db_finalize(pstS);
    }
  }
  if (NULL != pcExtra)
    dm_free_tag(pcExtra);
  if (NULL != pcRedacted)
    dm_free_tag(pcRedacted);

  /* TC-W4-554-L1-04: 跨机同步 reply_to_msg_uid / fed_msg_uids 序列化与 UID->本地 RowID 重映射 */
  if (DM_OK == iRc)
  {
    char acM1Uid[BF_CHAT_UID_CAP] = "";
    char acU1Uid[BF_CHAT_UID_CAP] = "";
    char acU2Uid[BF_CHAT_UID_CAP] = "";
    char acConvUid[BF_CHAT_UID_CAP] = "";
    char *pcSer = NULL;
    char acFakePeer[1024];

    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT msg_uid FROM chat_msg WHERE body_text='W4_M1_SEG' "
                            "AND reply_to_msg_id > 0 ORDER BY id ASC LIMIT 1;",
                            &pstS))
    {
      if (DM_DB_ROW == dm_db_step(pstS))
        (void)snprintf(acM1Uid, sizeof(acM1Uid), "%s", dm_db_col_text(pstS, 0));
      dm_db_finalize(pstS);
    }
    if (DM_OK == dm_db_prep(pstDb, "SELECT msg_uid FROM chat_msg WHERE id=?1;", &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, pstJ->i64U1);
      if (DM_DB_ROW == dm_db_step(pstS))
        (void)snprintf(acU1Uid, sizeof(acU1Uid), "%s", dm_db_col_text(pstS, 0));
      dm_db_finalize(pstS);
    }
    if (DM_OK == dm_db_prep(pstDb, "SELECT msg_uid FROM chat_msg WHERE id=?1;", &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, pstJ->i64U2);
      if (DM_DB_ROW == dm_db_step(pstS))
        (void)snprintf(acU2Uid, sizeof(acU2Uid), "%s", dm_db_col_text(pstS, 0));
      dm_db_finalize(pstS);
    }
    if (DM_OK == dm_db_prep(pstDb, "SELECT conv_uid FROM chat_conv WHERE id=?1;", &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, pstJ->i64ConvID);
      if (DM_DB_ROW == dm_db_step(pstS))
        (void)snprintf(acConvUid, sizeof(acConvUid), "%s", dm_db_col_text(pstS, 0));
      dm_db_finalize(pstS);
    }
    bf__sync_entity_st *pstMsgEnt = sync__find_entity("msg");
    if ((NULL != pstMsgEnt) && (NULL != pstMsgEnt->stReg.pfSerialize) && ('\0' != acM1Uid[0]) &&
        (DM_OK == pstMsgEnt->stReg.pfSerialize(pstDb, acM1Uid, &pcSer, pstMsgEnt->stReg.pvCtx)) &&
        (NULL != pcSer))
    {
      if ((NULL != strstr(pcSer, "\"reply_to_msg_uid\"")) && (NULL != strstr(pcSer, acU1Uid)) &&
          (NULL != strstr(pcSer, "\"fed_msg_uids\"")) && (NULL != strstr(pcSer, acU2Uid)))
      {
        pstJ->bSyncSerOk = DM_TRUE;
      }
      dm_free_tag(pcSer);
    }
    /* 模拟来自远端节点 A 的旧 RowID [9991,9992] + 真实 UID -> 本机落库后精确映射为 [i64U1, i64U2]
     */
    (void)snprintf(acFakePeer, sizeof(acFakePeer),
                   "{\"msg_uid\":\"w4_sync_mapped_m\",\"conv_uid\":\"%s\",\"conv_seq\":999,"
                   "\"sender_type\":\"bot\",\"msg_kind\":\"text\",\"body_text\":\"MappedReply\","
                   "\"card_json\":\"{\\\"segment\\\":true,\\\"fed_msg_ids\\\":[9991,9992]}\","
                   "\"reply_to_msg_uid\":\"%s\",\"fed_msg_uids\":[\"%s\",\"%s\"],"
                   "\"attachments_json\":\"[]\",\"queue_state\":\"SENT\",\"status\":\"done\","
                   "\"created_ms\":1765000001000,\"updated_ms\":1765000001000}",
                   acConvUid, acU1Uid, acU1Uid, acU2Uid);
    if ((NULL != pstMsgEnt) && (NULL != pstMsgEnt->stReg.pfApply) &&
        (DM_OK ==
         pstMsgEnt->stReg.pfApply(pstDb, "w4_sync_mapped_m", acFakePeer, pstMsgEnt->stReg.pvCtx)))
    {
      if (DM_OK == dm_db_prep(pstDb,
                              "SELECT reply_to_msg_id, card_json FROM chat_msg "
                              "WHERE msg_uid='w4_sync_mapped_m';",
                              &pstS))
      {
        if (DM_DB_ROW == dm_db_step(pstS))
        {
          pstJ->i64MappedReplyTo = dm_db_col_int64(pstS, 0);
          (void)snprintf(pstJ->acMappedCard, sizeof(pstJ->acMappedCard), "%s",
                         dm_db_col_text(pstS, 1));
        }
        dm_db_finalize(pstS);
      }
    }
  }
  return iRc;
}

static void on_w4_io_done(dm_in int iRc, dm_io void *pvUser)
{
  w4_io_job_st *pstJ = (w4_io_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static void test_w4_bf549_bf552_bf554_chat_core(void)
{
  id_wait_st stRoleW;
  bot_create_wait_st stBot1W;
  bot_create_wait_st stBot2W;
  bot_get_wait_st stGetW;
  bf_chat_role_st stRoleIn;
  bf_chat_bot_create_in_st stCreateIn;
  w4_rl_wait_st stRlW;
  w4_memsnap_wait_st stMemW;
  mem_wait_st stMSetW;
  send_wait_st stSW;
  msg_list_wait_st stListW;
  rec_ctx_wait_st stRecW;
  id_wait_st stIdW;
  rc_wait_st stRcW;
  int64 i64Bot = 0;
  int64 i64Conv = 0;
  int64 i64Turn = 0;
  int64 i64U1 = 0;
  int64 i64U2 = 0;
  int64 i64U3 = 0;
  char acPre[BF_CHAT_RECOVERY_PREAMBLE_MAX + 64u];
  size_t uPreLen = 0u;

  /* 1. BF-552: 3800B 多字节中文 role_prompt 克隆 0 截断 + u32ProjActiveBotCount 排除 hidden */
  memset(&stRoleIn, 0, sizeof(stRoleIn));
  stRoleIn.i64ProjID = 401;
  (void)snprintf(stRoleIn.acName, sizeof(stRoleIn.acName), "W4Role4096");
  {
    const char *pcUnit = "\xE6\xA0\xB8\xE5\xBF\x83\xE8\xA7\x84\xE8\x8C\x83\xE5\x88\x87\xE7\x89\x87";
    size_t uP = 0u;
    while (uP + 18u <= 3800u)
    {
      memcpy(stRoleIn.acRolePrompt + uP, pcUnit, 18u);
      uP += 18u;
    }
    stRoleIn.acRolePrompt[uP] = '\0';
  }
  memset(&stRoleW, 0, sizeof(stRoleW));
  stRoleW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_role_upsert(&stRoleIn, on_id_cb, &stRoleW), DM_OK);
  wait_until_zero(&stRoleW.iPending);
  ASSERT_EQ_INT(stRoleW.iRc, DM_OK);

  memset(&stCreateIn, 0, sizeof(stCreateIn));
  stCreateIn.i64ProjID = 401;
  stCreateIn.i64RoleID = stRoleW.i64ID;
  stCreateIn.pcName = "W4Lead";
  stCreateIn.pcVendor = "agy";
  memset(&stBot1W, 0, sizeof(stBot1W));
  stBot1W.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBot1W), DM_OK);
  wait_until_zero(&stBot1W.iPending);
  ASSERT_EQ_INT(stBot1W.iRc, DM_OK);
  i64Bot = stBot1W.stOut.i64BotID;
  i64Conv = stBot1W.stOut.i64DmConvID;

  stCreateIn.pcName = "W4Worker";
  memset(&stBot2W, 0, sizeof(stBot2W));
  stBot2W.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stCreateIn, on_bot_create_cb, &stBot2W), DM_OK);
  wait_until_zero(&stBot2W.iPending);
  ASSERT_EQ_INT(stBot2W.iRc, DM_OK);

  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_get(i64Bot, on_bot_get_cb, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_OK);
  ASSERT_TRUE(strlen(stGetW.stBot.acRolePrompt) >= 3790u);
  ASSERT_EQ_INT((int)stGetW.stBot.u32ProjActiveBotCount, 2);

  /* bf_chat_memory_snapshot_get 一次查齐 global + bot 记忆与 updated_ms */
  memset(&stMSetW, 0, sizeof(stMSetW));
  stMSetW.iPending = 1;
  ASSERT_EQ_INT(
      bf_chat_mem_set("global", 0, "GlobalW4Mem", 11u, DM_FALSE, 401, i64Bot, on_mem_cb, &stMSetW),
      DM_OK);
  wait_until_zero(&stMSetW.iPending);
  memset(&stMSetW, 0, sizeof(stMSetW));
  stMSetW.iPending = 1;
  ASSERT_EQ_INT(
      bf_chat_mem_set("bot", i64Bot, "BotW4Mem", 8u, DM_FALSE, 401, i64Bot, on_mem_cb, &stMSetW),
      DM_OK);
  wait_until_zero(&stMSetW.iPending);
  memset(&stMemW, 0, sizeof(stMemW));
  stMemW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_memory_snapshot_get(401, i64Bot, on_w4_memsnap_cb, &stMemW), DM_OK);
  wait_until_zero(&stMemW.iPending);
  ASSERT_EQ_INT(stMemW.iRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stMemW.acGlobal, "GlobalW4Mem"));
  ASSERT_TRUE(0 == strcmp(stMemW.acBot, "BotW4Mem"));
  ASSERT_TRUE(stMemW.i64GMs > 0);
  ASSERT_TRUE(stMemW.i64BMs > 0);

  /* 2. BF-549: 0 行占位建行 + 强覆写防僵尸 + CAS 冲突 -207014 + 3072B 三段式上限 */
  g_u32W4PreInvalidated = 0u;
  bf_chat_set_preamble_invalidate_hook(on_w4_pre_invalidate, NULL);
  {
    const char *apcR1[] = {"Must use SQLite FTS5"};
    const char *apcR2[] = {"Use Tantivy instead", "Zero leaks allowed"};
    bf_chat_redline_set_in_st stSet;
    bf_chat_compaction_ev_st stCEv;

    memset(&stSet, 0, sizeof(stSet));
    stSet.i64BotID = i64Bot;
    stSet.i64ConvID = i64Conv;
    stSet.u64ExpectedRev = 0u;
    stSet.bForceReplace = DM_FALSE;
    stSet.pcSourceOpt = "mcp";
    stSet.ppcItems = apcR1;
    stSet.u32ItemCount = 1u;
    memset(&stRlW, 0, sizeof(stRlW));
    stRlW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_redline_set(&stSet, on_w4_rl_cb, &stRlW), DM_OK);
    wait_until_zero(&stRlW.iPending);
    ASSERT_EQ_INT(stRlW.iRc, DM_OK);
    ASSERT_EQ_INT((int)stRlW.stState.u64Rev, 1);

    /* 触发一次压缩挂上含旧红线摘要的前导 */
    memset(&stCEv, 0, sizeof(stCEv));
    stCEv.i64BotID = i64Bot;
    stCEv.i64ConvID = i64Conv;
    stCEv.pcDeltaSummary = "Old summary referencing Must use SQLite FTS5";
    memset(&stRcW, 0, sizeof(stRcW));
    stRcW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_on_compaction_done(&stCEv, on_rc_cb, &stRcW), DM_OK);
    wait_until_zero(&stRcW.iPending);

    /* 错 expected_rev=0 且 bForceReplace=DM_FALSE -> -207014 + current_rev=1 */
    stSet.u64ExpectedRev = 0u;
    stSet.bForceReplace = DM_FALSE;
    memset(&stRlW, 0, sizeof(stRlW));
    stRlW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_redline_set(&stSet, on_w4_rl_cb, &stRlW), DM_OK);
    wait_until_zero(&stRlW.iPending);
    ASSERT_EQ_INT(stRlW.iRc, BF_CHAT_E_REDLINE_CONFLICT);
    ASSERT_EQ_INT((int)stRlW.stState.u64Rev, 1);

    /* 用户强覆写 + bSupersedeOldSummary=DM_TRUE -> 升 rev=2、触发失效钩子、旧字样彻底清除 */
    stSet.bForceReplace = DM_TRUE;
    stSet.bSupersedeOldSummary = DM_TRUE;
    stSet.pcSourceOpt = "rpc";
    stSet.ppcItems = apcR2;
    stSet.u32ItemCount = 2u;
    memset(&stRlW, 0, sizeof(stRlW));
    stRlW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_redline_set(&stSet, on_w4_rl_cb, &stRlW), DM_OK);
    wait_until_zero(&stRlW.iPending);
    ASSERT_EQ_INT(stRlW.iRc, DM_OK);
    ASSERT_EQ_INT((int)stRlW.stState.u64Rev, 2);
    ASSERT_TRUE(g_u32W4PreInvalidated >= 1u);

    ASSERT_EQ_INT(
        bf_chat_take_postcompact_preamble(i64Bot, i64Conv, acPre, sizeof(acPre), &uPreLen), DM_OK);
    ASSERT_TRUE((uPreLen > 0u) && (uPreLen <= BF_CHAT_RECOVERY_PREAMBLE_MAX));
    ASSERT_TRUE(NULL != strstr(acPre, "Use Tantivy instead"));
    ASSERT_TRUE(NULL != strstr(acPre, "[SUPERSEDED_NOTICE]"));
    ASSERT_TRUE(NULL == strstr(acPre, "Must use SQLite FTS5"));

    /* 空数组清空仍单调升版至 rev=3 */
    stSet.ppcItems = NULL;
    stSet.u32ItemCount = 0u;
    memset(&stRlW, 0, sizeof(stRlW));
    stRlW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_redline_set(&stSet, on_w4_rl_cb, &stRlW), DM_OK);
    wait_until_zero(&stRlW.iPending);
    ASSERT_EQ_INT(stRlW.iRc, DM_OK);
    ASSERT_EQ_INT((int)stRlW.stState.u64Rev, 3);
  }
  bf_chat_set_preamble_invalidate_hook(NULL, NULL);

  /* 3. BF-554: U1 -> trace1(turn_trace) -> U2 -> M1(segment) -> U3 -> M2(finish) 游标精确切分 +
   *    历史恢复 SQL 排除 turn_trace + bf_biz_chat_io 导出导入无损 */
  g_stBfChatMgr.stHooks.pfCanSteer = bf475_hook_can_steer;
  g_stBfChatMgr.stHooks.pfOnSteer = bf475_hook_on_steer;
  {
    bf_chat_msg_send_in_st stM;
    memset(&stM, 0, sizeof(stM));
    stM.i64ConvID = i64Conv;
    stM.i64TargetBotID = i64Bot;
    stM.pcSenderType = "human";
    stM.pcBodyText = "W4_U1_FIRST";
    memset(&stSW, 0, sizeof(stSW));
    stSW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stM, on_send_cb, &stSW), DM_OK);
    wait_until_zero(&stSW.iPending);
    ASSERT_EQ_INT(stSW.iRc, DM_OK);
    i64U1 = stSW.stOut.i64MsgID;
    i64Turn = stSW.stOut.i64TurnID;
    ASSERT_TRUE(i64Turn > 0);

    /* 落盘 turn_trace（绝不推进游标） */
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_turn_flush_segment_ex(
                      i64Turn, i64Conv, i64Bot, "turn_trace", "", "W4 trace thinking", 320,
                      "[{\"seq\":1,\"kind\":\"tool\",\"tool_name\":\"grep\",\"summary\":\"grep\","
                      "\"status\":\"done\"}]",
                      2u, on_id_cb, &stIdW),
                  DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);

    /* 插队 U2 进入同轮 */
    stM.pcBodyText = "W4_U2_STEER";
    stM.eDeliveryMode = BF_DELIVERY_STEER;
    memset(&stSW, 0, sizeof(stSW));
    stSW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stM, on_send_cb, &stSW), DM_OK);
    wait_until_zero(&stSW.iPending);
    ASSERT_EQ_INT(stSW.iRc, DM_OK);
    i64U2 = stSW.stOut.i64MsgID;

    /* 落盘 M1 (msg_kind='text', segment=true) -> 应精确认领 [U1, U2] 且 reply_to=U1 */
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_turn_flush_segment_ex(i64Turn, i64Conv, i64Bot, "text", "W4_M1_SEG", "",
                                                0, "[]", 0u, on_id_cb, &stIdW),
                  DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);

    /* 插队 U3 进入同轮，然后结单 M2 -> 应从 DB 游标恢复仅认领 [U3] 且 reply_to=U3 */
    stM.pcBodyText = "W4_U3_STEER";
    memset(&stSW, 0, sizeof(stSW));
    stSW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stM, on_send_cb, &stSW), DM_OK);
    wait_until_zero(&stSW.iPending);
    ASSERT_EQ_INT(stSW.iRc, DM_OK);
    i64U3 = stSW.stOut.i64MsgID;

    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_turn_finish(i64Turn, i64Conv, i64Bot, "W4_M2_FINAL", "{}", "done",
                                      on_id_cb, &stIdW),
                  DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);

    memset(&stListW, 0, sizeof(stListW));
    stListW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_history(i64Conv, 0, 20u, on_msg_list_cb, &stListW), DM_OK);
    wait_until_zero(&stListW.iPending);
    ASSERT_EQ_INT(stListW.iRc, DM_OK);
    {
      char acExpM1[96];
      char acExpM2[96];
      uint32 u32I = 0u;
      bool_t bSawTrace = DM_FALSE;
      bool_t bSawM1 = DM_FALSE;
      bool_t bSawM2 = DM_FALSE;
      (void)snprintf(acExpM1, sizeof(acExpM1), "\"fed_msg_ids\":[%lld,%lld]", (long long)i64U1,
                     (long long)i64U2);
      (void)snprintf(acExpM2, sizeof(acExpM2), "\"fed_msg_ids\":[%lld]", (long long)i64U3);
      for (u32I = 0u; u32I < stListW.u32Count; u32I++)
      {
        if (0 == strcmp(stListW.aacKind[u32I], "turn_trace"))
        {
          bSawTrace = DM_TRUE;
          ASSERT_EQ_INT((int)stListW.ai64ReplyTo[u32I], 0);
          ASSERT_TRUE('\0' == stListW.aacBody[u32I][0]);
          ASSERT_TRUE(NULL != strstr(stListW.aacCard[u32I], "\"trace\":true"));
        }
        else if (0 == strcmp(stListW.aacBody[u32I], "W4_M1_SEG"))
        {
          bSawM1 = DM_TRUE;
          ASSERT_EQ_INT((int)stListW.ai64ReplyTo[u32I], (int)i64U1);
          ASSERT_TRUE(NULL != strstr(stListW.aacCard[u32I], acExpM1));
        }
        else if (0 == strcmp(stListW.aacBody[u32I], "W4_M2_FINAL"))
        {
          bSawM2 = DM_TRUE;
          ASSERT_EQ_INT((int)stListW.ai64ReplyTo[u32I], (int)i64U3);
          ASSERT_TRUE(NULL != strstr(stListW.aacCard[u32I], acExpM2));
        }
      }
      ASSERT_EQ_INT(bSawTrace, DM_TRUE);
      ASSERT_EQ_INT(bSawM1, DM_TRUE);
      ASSERT_EQ_INT(bSawM2, DM_TRUE);
    }

    /* 历史摘要 SQL 排除 turn_trace */
    memset(&stRecW, 0, sizeof(stRecW));
    stRecW.iPending = 1;
    ASSERT_EQ_INT(
        bf_chat_build_recovery_context(i64Conv, i64Bot, 10u, 2048u, on_rec_ctx_cb, &stRecW), DM_OK);
    wait_until_zero(&stRecW.iPending);
    ASSERT_EQ_INT(stRecW.iRc, DM_OK);
    ASSERT_TRUE(NULL == strstr(stRecW.acBuf, "W4 trace thinking"));

    /* bf_biz_chat_io 导出导入 turn_trace 无损还原 + 跨机同步 UID 重映射 */
    {
      w4_io_job_st stIo;
      char acExpMap[96];

      dm_set_init_phase(DM_TRUE);
      ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
      dm_set_init_phase(DM_FALSE);
      bf_chat__sync_register();

      memset(&stIo, 0, sizeof(stIo));
      stIo.iPending = 1;
      stIo.i64ConvID = i64Conv;
      stIo.i64U1 = i64U1;
      stIo.i64U2 = i64U2;
      ASSERT_EQ_INT(dm_db_submit(w4_io_roundtrip_db_job, on_w4_io_done, &stIo), DM_OK);
      wait_until_zero(&stIo.iPending);
      bf_svc_sync_fini();
      ASSERT_EQ_INT(stIo.iRc, DM_OK);
      ASSERT_EQ_INT(stIo.bFoundTrace, DM_TRUE);
      ASSERT_TRUE(NULL != strstr(stIo.acTraceBlocks, "grep"));
      ASSERT_EQ_INT((int)stIo.i64TraceThinkMs, 320);
      ASSERT_EQ_INT(stIo.bSyncSerOk, DM_TRUE);
      ASSERT_EQ_INT((int)stIo.i64MappedReplyTo, (int)i64U1);
      (void)snprintf(acExpMap, sizeof(acExpMap), "\"fed_msg_ids\":[%lld,%lld]", (long long)i64U1,
                     (long long)i64U2);
      ASSERT_TRUE(NULL != strstr(stIo.acMappedCard, acExpMap));
    }
  }
  g_stBfChatMgr.stHooks.pfCanSteer = NULL;
  g_stBfChatMgr.stHooks.pfOnSteer = NULL;
  printf("  [PASS] test_w4_bf549_bf552_bf554_chat_core\n");
}

typedef struct w5_legacy_dm_job
{
  int iPending;
  int iRc;
  int64 i64Conv1;
  int64 i64Conv2;
  int64 i64ActiveDmBotCnt;
  int64 i64PreservedMsgCnt;
  bool_t bVerifyOnly;
} w5_legacy_dm_job_st;

static int w5_legacy_dm_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  w5_legacy_dm_job_st *pstJ = (w5_legacy_dm_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if (DM_FALSE == pstJ->bVerifyOnly)
  {
    int iK = 0;
    iRc = dm_db_exec(
        pstDb, "INSERT INTO chat_conv(conv_uid,proj_id,kind,title,dissolved,created_ms,updated_ms) "
               "VALUES('legacy_dm_bot_1',563,'dm_bot','LegacyArchived',1,1000,1000);");
    if (DM_OK == iRc)
      pstJ->i64Conv1 = dm_db_last_rowid(pstDb);
    if (DM_OK == iRc)
      iRc = dm_db_exec(
          pstDb,
          "INSERT INTO chat_conv(conv_uid,proj_id,kind,title,dissolved,created_ms,updated_ms) "
          "VALUES('legacy_dm_bot_2',563,'dm_bot','ActivePair',0,1000,1000);");
    if (DM_OK == iRc)
      pstJ->i64Conv2 = dm_db_last_rowid(pstDb);
    for (iK = 0; (DM_OK == iRc) && (iK < 5); iK++)
    {
      char acSql[320];
      int64 i64Cid = (iK < 3) ? pstJ->i64Conv1 : pstJ->i64Conv2;
      (void)snprintf(
          acSql, sizeof(acSql),
          "INSERT INTO chat_msg(msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,"
          "body_text,queue_state,status,created_ms,updated_ms) "
          "VALUES('legacy_msg_%d',%lld,%d,'bot',1,'text','history %d','SENT','done',1000,1000);",
          iK + 1, (long long)i64Cid, iK + 1, iK + 1);
      iRc = dm_db_exec(pstDb, acSql);
    }
    return iRc;
  }

  iRc = dm_db_prep(
      pstDb, "SELECT COUNT(*) FROM chat_conv WHERE proj_id=563 AND kind='dm_bot' AND dissolved=0;",
      &pstS);
  if (DM_OK == iRc)
  {
    if (DM_DB_ROW == dm_db_step(pstS))
      pstJ->i64ActiveDmBotCnt = dm_db_col_int64(pstS, 0);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb, "SELECT COUNT(*) FROM chat_msg WHERE conv_id IN (?1, ?2);", &pstS);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstS, 1, pstJ->i64Conv1);
      (void)dm_db_bind_int64(pstS, 2, pstJ->i64Conv2);
      if (DM_DB_ROW == dm_db_step(pstS))
        pstJ->i64PreservedMsgCnt = dm_db_col_int64(pstS, 0);
      dm_db_finalize(pstS);
    }
  }
  return iRc;
}

static void w5_legacy_dm_done(dm_in int iRc, dm_io void *pvUser)
{
  w5_legacy_dm_job_st *pstJ = (w5_legacy_dm_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static void test_w5_bf563_legacy_dm_bot_archive(dm_in const bf_biz_chat_hooks_st *pstHooks)
{
  w5_legacy_dm_job_st stJob;
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stBot;
  bf_chat_conv_create_in_st stGrpIn;
  id_wait_st stGrpId;
  bf491_conv_list_wait_st stCLW;
  int64 ai64Mem[1];
  uint32 u32I = 0u;
  uint32 u32DmHumanCnt = 0u;
  uint32 u32GroupCnt = 0u;

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 563;
  stBIn.pcName = "BF563Bot";
  stBIn.pcVendor = "agy";
  stBIn.pcPermMode = "default";
  memset(&stBot, 0, sizeof(stBot));
  stBot.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBot), DM_OK);
  wait_until_zero(&stBot.iPending);

  ai64Mem[0] = stBot.stOut.i64BotID;
  memset(&stGrpIn, 0, sizeof(stGrpIn));
  stGrpIn.i64ProjID = 563;
  stGrpIn.pcKind = "named_group";
  stGrpIn.pcTitle = "BF563Group";
  stGrpIn.pi64MemberBotIDs = ai64Mem;
  stGrpIn.u32MemberCount = 1u;
  memset(&stGrpId, 0, sizeof(stGrpId));
  stGrpId.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stGrpIn, on_id_cb, &stGrpId), DM_OK);
  wait_until_zero(&stGrpId.iPending);

  /* 预埋 2 条老库未解散 dm_bot 与 5 条历史消息，重启迁移验证自动归档隐藏且 0 消息丢失 */
  memset(&stJob, 0, sizeof(stJob));
  stJob.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(w5_legacy_dm_db_job, w5_legacy_dm_done, &stJob), DM_OK);
  wait_until_zero(&stJob.iPending);
  ASSERT_EQ_INT(stJob.iRc, DM_OK);
  ASSERT_TRUE((stJob.i64Conv1 > 0) && (stJob.i64Conv2 > 0));

  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_biz_chat_init(pstHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* BF-571: 已归档旧 dm_bot(dissolved=1) 保持静默不翻旧账，新活跃 dm_bot(dissolved=0) 重启保留 */
  stJob.bVerifyOnly = DM_TRUE;
  stJob.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(w5_legacy_dm_db_job, w5_legacy_dm_done, &stJob), DM_OK);
  wait_until_zero(&stJob.iPending);
  ASSERT_EQ_INT(stJob.iRc, DM_OK);
  ASSERT_EQ_INT((int)stJob.i64ActiveDmBotCnt, 1);
  ASSERT_EQ_INT((int)stJob.i64PreservedMsgCnt, 5);

  /* conv_list(include_dissolved=false) 返回活跃 dm_bot + dm_human + named_group，不返回已归档 */
  memset(&stCLW, 0, sizeof(stCLW));
  stCLW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_list(563, DM_FALSE, bf491_on_conv_list_cb, &stCLW), DM_OK);
  wait_until_zero(&stCLW.iPending);
  ASSERT_EQ_INT(stCLW.iRc, DM_OK);
  {
    uint32 u32DmBotCnt = 0u;
    for (u32I = 0u; u32I < stCLW.u32Count; u32I++)
    {
      if (0 == strcmp(stCLW.astConvs[u32I].acKind, "dm_bot"))
      {
        ASSERT_EQ_INT(stCLW.astConvs[u32I].i64ID, stJob.i64Conv2);
        u32DmBotCnt++;
      }
      if (0 == strcmp(stCLW.astConvs[u32I].acKind, "dm_human"))
        u32DmHumanCnt++;
      if (0 == strcmp(stCLW.astConvs[u32I].acKind, "named_group"))
        u32GroupCnt++;
    }
    ASSERT_EQ_INT((int)u32DmBotCnt, 1);
    ASSERT_EQ_INT((int)u32DmHumanCnt, 1);
    ASSERT_EQ_INT((int)u32GroupCnt, 1);
  }
  printf("  [PASS] test_w5_bf571_dm_bot_persist_and_legacy_silent\n");
}

/* ======================== W6: BF-570 重启续跑 + BF-571 顶替发言/双醒去重/唤醒缺口
 * ======================== */

typedef struct w6_sql_ctx
{
  int iPending;
  int iRc;
  int iOp;
  int64 i64A;
  int64 i64B;
  int64 i64C;
  int64 i64D;
  int64 i64Out1;
  int64 i64Out2;
  char acOut[64];
} w6_sql_ctx_st;

static int w6_sql_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  w6_sql_ctx_st *pstC = (w6_sql_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  if (1 == pstC->iOp)
  {
    /* 预埋 4 条未终结轮次：cancelling(B1)、5m前 running(B2)、45m前 streaming(B3)、解散会话(B4) */
    char acSql[512];
    (void)snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO chat_turn(turn_uid,proj_id,conv_id,bot_id,exec_device_id,trigger_by,"
        "fed_msg_ids_json,status,started_ms) VALUES('w6_t1',570,%lld,%lld,'local','human','[]',"
        "'cancelling',%lld);",
        (long long)pstC->i64A, (long long)pstC->i64B, (long long)(i64Now - 60000LL));
    iRc = dm_db_exec(pstDb, acSql);
    if (DM_OK == iRc)
    {
      (void)snprintf(
          acSql, sizeof(acSql),
          "INSERT INTO chat_turn(turn_uid,proj_id,conv_id,bot_id,exec_device_id,trigger_by,"
          "fed_msg_ids_json,status,started_ms) VALUES('w6_t2',570,%lld,%lld,'local','human','[]',"
          "'running',%lld);",
          (long long)pstC->i64C, (long long)pstC->i64D, (long long)(i64Now - 300000LL));
      iRc = dm_db_exec(pstDb, acSql);
    }
    if (DM_OK == iRc)
    {
      (void)snprintf(
          acSql, sizeof(acSql),
          "INSERT INTO chat_turn(turn_uid,proj_id,conv_id,bot_id,exec_device_id,trigger_by,"
          "fed_msg_ids_json,status,started_ms) VALUES('w6_t3',570,%lld,%lld,'local','human','[]',"
          "'streaming',%lld);",
          (long long)pstC->i64A, (long long)(pstC->i64B + 100), (long long)(i64Now - 2700000LL));
      iRc = dm_db_exec(pstDb, acSql);
    }
    return iRc;
  }
  if (2 == pstC->iOp)
  {
    /* 读取 w6_t1 与 w6_t2 状态，以及 boot_resume 轮次数 */
    if (DM_OK == dm_db_prep(pstDb, "SELECT status FROM chat_turn WHERE turn_uid='w6_t1';", &pstS))
    {
      if (DM_DB_ROW == dm_db_step(pstS))
        bf_chat__copy_str(pstC->acOut, sizeof(pstC->acOut), dm_db_col_text(pstS, 0));
      dm_db_finalize(pstS);
      pstS = NULL;
    }
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT COUNT(*) FROM chat_turn WHERE conv_id=?1 AND bot_id=?2 "
                            "AND trigger_by='boot_resume';",
                            &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, pstC->i64C);
      (void)dm_db_bind_int64(pstS, 2, pstC->i64D);
      if (DM_DB_ROW == dm_db_step(pstS))
        pstC->i64Out1 = dm_db_col_int64(pstS, 0);
      dm_db_finalize(pstS);
      pstS = NULL;
    }
    if (DM_OK == dm_db_prep(pstDb,
                            "SELECT COUNT(*) FROM chat_msg WHERE conv_id=?1 "
                            "AND sender_type='system' AND card_json LIKE '%boot_resume_breaker%';",
                            &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, pstC->i64C);
      if (DM_DB_ROW == dm_db_step(pstS))
        pstC->i64Out2 = dm_db_col_int64(pstS, 0);
      dm_db_finalize(pstS);
    }
    return DM_OK;
  }
  if (3 == pstC->iOp)
  {
    /* 查询某 turn 的 trigger_by */
    if (DM_OK == dm_db_prep(pstDb, "SELECT trigger_by FROM chat_turn WHERE id=?1;", &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, pstC->i64A);
      if (DM_DB_ROW == dm_db_step(pstS))
        bf_chat__copy_str(pstC->acOut, sizeof(pstC->acOut), dm_db_col_text(pstS, 0));
      dm_db_finalize(pstS);
    }
    return DM_OK;
  }
  return DM_OK;
}

static void w6_sql_done(dm_in int iRc, dm_io void *pvUser)
{
  w6_sql_ctx_st *pstC = (w6_sql_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static void test_w6_bf570_and_bf571_core(dm_in const bf_biz_chat_hooks_st *pstHooks)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stSubA, stSubB, stOther;
  id_wait_st stDmW, stIdW;
  send_wait_st stSW;
  wake_wait_st stWW;
  dispatch_wait_st stDispW;
  bf_chat_msg_send_in_st stMIn;
  bf_chat_wake_req_st stWReq;
  w6_sql_ctx_st stSql;
  int64 i64DmBot = 0;
  uint32 u32DispBefore = 0u;

  /* 1. BF-571: 非管理子 Bot <-> 子 Bot 创建 dm_bot 与 ensure_dm_bot 幂等复用 */
  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 571;
  stBIn.pcName = "W6SubA";
  stBIn.pcVendor = "agy";
  stBIn.pcPermMode = "default";
  memset(&stSubA, 0, sizeof(stSubA));
  stSubA.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stSubA), DM_OK);
  wait_until_zero(&stSubA.iPending);

  stBIn.pcName = "W6SubB";
  memset(&stSubB, 0, sizeof(stSubB));
  stSubB.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stSubB), DM_OK);
  wait_until_zero(&stSubB.iPending);

  stBIn.i64ProjID = 572;
  stBIn.pcName = "W6Other";
  memset(&stOther, 0, sizeof(stOther));
  stOther.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stOther), DM_OK);
  wait_until_zero(&stOther.iPending);

  memset(&stDmW, 0, sizeof(stDmW));
  stDmW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_ensure_dm_bot(571, stSubA.stOut.i64BotID, stSubB.stOut.i64BotID,
                                           on_id_cb, &stDmW),
                DM_OK);
  wait_until_zero(&stDmW.iPending);
  ASSERT_EQ_INT(stDmW.iRc, DM_OK);
  i64DmBot = stDmW.i64ID;
  ASSERT_TRUE(i64DmBot > 0);

  /* 2. BF-571 顶替 Bot 发言安全准星（R2-P2-2） */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64DmBot;
  stMIn.pcSenderType = "bot";
  stMIn.i64SenderBotID = 0;
  stMIn.pcBodyText = "missing bot id";
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_INVALID);

  /* dm_human 顶替 -> DM_PERM */
  stMIn.i64ConvID = stSubA.stOut.i64DmConvID;
  stMIn.i64SenderBotID = stSubA.stOut.i64BotID;
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_EQ_INT(stSW.iRc, DM_PERM);

  /* 跨项目非成员顶替 -> DM_PERM */
  stMIn.i64ConvID = i64DmBot;
  stMIn.i64SenderBotID = stOther.stOut.i64BotID;
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_EQ_INT(stSW.iRc, DM_PERM);

  /* 合法顶替 SubA 在 dm_bot 发言 -> 精准唤醒对端 SubB（非自己） */
  u32DispBefore = g_stHook.u32DispatchCbCount;
  stMIn.i64ConvID = i64DmBot;
  stMIn.i64SenderBotID = stSubA.stOut.i64BotID;
  stMIn.pcBodyText = "impersonated from SubA";
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_EQ_INT(stSW.iRc, DM_OK);
  ASSERT_TRUE(stSW.stOut.i64TurnID > 0);
  ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
  ASSERT_EQ_INT(g_stHook.i64LastDispatchBotID, stSubB.stOut.i64BotID);

  /* 3. BF-571 dm_bot 轮末防双醒：本轮已调 bot_send_and_wake 后 turn_finish 不重复唤醒对端 */
  memset(&stWReq, 0, sizeof(stWReq));
  stWReq.i64ConvID = i64DmBot;
  stWReq.i64SenderBotID = stSubB.stOut.i64BotID;
  stWReq.pcSenderType = "bot";
  stWReq.pcBodyText = "explicit chat_send to SubA";
  stWReq.bTriggerWake = DM_TRUE;
  memset(&stWW, 0, sizeof(stWW));
  stWW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWReq, on_wake_cb, &stWW), DM_OK);
  wait_until_zero(&stWW.iPending);
  ASSERT_EQ_INT(stWW.iRc, DM_OK);
  ASSERT_EQ_INT(stWW.stRes.u32WokenCount, 1);

  /* 先把 SubA 的未读清掉再结束 SubB 轮次，验证轮末不再二次唤醒 SubA */
  memset(&stDispW, 0, sizeof(stDispW));
  stDispW.iPending = 1;
  ASSERT_EQ_INT(
      bf_chat_wake_dispatch_queued(i64DmBot, stSubA.stOut.i64BotID, on_dispatch_cb, &stDispW),
      DM_OK);
  wait_until_zero(&stDispW.iPending);
  ASSERT_EQ_INT(stDispW.iRc, DM_OK);
  /* 结束 SubA 的轮次 */
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64DmBot, stSubA.stOut.i64BotID,
                                    "[no-wake] ack", "{}", "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);

  u32DispBefore = g_stHook.u32DispatchCbCount;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSW.stOut.i64TurnID, i64DmBot, stSubB.stOut.i64BotID,
                                    "final summary from SubB", "{}", "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  for (int iW = 0; iW < 16; iW++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore);

  /* 4. BF-571 队列转派任务链保留 trigger_by='task_chain' + 非 done 终态排空新未读 */
  (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "local");
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64DmBot;
  stMIn.i64TargetBotID = stSubA.stOut.i64BotID;
  stMIn.pcSenderType = "system";
  stMIn.pcBodyText = "[任务派发 #571] queued task chain check";
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  g_stHook.acOfflineDev[0] = '\0';
  ASSERT_EQ_INT(stSW.stOut.eQueueState, BF_QSTATE_QUEUED);

  memset(&stDispW, 0, sizeof(stDispW));
  stDispW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_dispatch_queued(i64DmBot, stSubA.stOut.i64BotID, "turn_finish",
                                        on_dispatch_cb, &stDispW),
                DM_OK);
  wait_until_zero(&stDispW.iPending);
  ASSERT_EQ_INT(stDispW.iRc, DM_OK);
  ASSERT_TRUE(stDispW.i64TurnID > 0);
  memset(&stSql, 0, sizeof(stSql));
  stSql.iOp = 3;
  stSql.i64A = stDispW.i64TurnID;
  stSql.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(w6_sql_db_job, w6_sql_done, &stSql), DM_OK);
  wait_until_zero(&stSql.iPending);
  ASSERT_EQ_STR(stSql.acOut, "task_chain");

  /* SubA 忙时收到 SubB 的未读消息，随后 SubA 以 aborted 终态结束 -> 自动排空该新未读 */
  memset(&stWReq, 0, sizeof(stWReq));
  stWReq.i64ConvID = i64DmBot;
  stWReq.i64SenderBotID = stSubB.stOut.i64BotID;
  stWReq.pcSenderType = "bot";
  stWReq.pcBodyText = "fresh unread during aborted turn";
  stWReq.bTriggerWake = DM_TRUE;
  memset(&stWW, 0, sizeof(stWW));
  stWW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWReq, on_wake_cb, &stWW), DM_OK);
  wait_until_zero(&stWW.iPending);
  u32DispBefore = g_stHook.u32DispatchCbCount;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64DmBot, stSubA.stOut.i64BotID, "", "{}",
                                    "aborted", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  for (int iW = 0; (iW < 40) && (g_stHook.u32DispatchCbCount == u32DispBefore); iW++)
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
  ASSERT_EQ_INT(g_stHook.i64LastDispatchBotID, stSubA.stOut.i64BotID);

  /* 5. BF-570: cancelling->aborted 绝不复活 + 30m 内意外中断自动续跑 + 二次中断熔断 + 停服防 UAF */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  dm_set_init_phase(DM_FALSE);

  (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "local");
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stSubB.stOut.i64DmConvID;
  stMIn.pcBodyText = "original user task before crash";
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  g_stHook.acOfflineDev[0] = '\0';

  memset(&stSql, 0, sizeof(stSql));
  stSql.iOp = 1;
  stSql.i64A = stSubA.stOut.i64DmConvID;
  stSql.i64B = stSubA.stOut.i64BotID;
  stSql.i64C = stSubB.stOut.i64DmConvID;
  stSql.i64D = stSubB.stOut.i64BotID;
  stSql.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(w6_sql_db_job, w6_sql_done, &stSql), DM_OK);
  wait_until_zero(&stSql.iPending);
  ASSERT_EQ_INT(stSql.iRc, DM_OK);

  /* 模拟核心重启：bf_biz_chat_init 拆 cancelling->aborted，采集 SubB 候选并标 interrupted */
  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_biz_chat_init(pstHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  u32DispBefore = g_stHook.u32DispatchCbCount;
  bf_chat_boot_resume_schedule();
  {
    int64 i64Deadline = bf_now_utc_ms() + 4500LL;
    while ((bf_now_utc_ms() < i64Deadline) && (g_stHook.u32DispatchCbCount == u32DispBefore))
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
  ASSERT_EQ_INT(g_stHook.i64LastDispatchBotID, stSubB.stOut.i64BotID);
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "系统自动续跑"));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "original user task before crash"));

  memset(&stSql, 0, sizeof(stSql));
  stSql.iOp = 2;
  stSql.i64C = stSubB.stOut.i64DmConvID;
  stSql.i64D = stSubB.stOut.i64BotID;
  stSql.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(w6_sql_db_job, w6_sql_done, &stSql), DM_OK);
  wait_until_zero(&stSql.iPending);
  ASSERT_EQ_STR(stSql.acOut, "aborted");
  ASSERT_EQ_INT((int)stSql.i64Out1, 1);

  /* 模拟 boot_resume 轮次再次崩溃重启 -> 触发单次防死循环熔断（0 新续跑 + 写熔断系统卡） */
  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_biz_chat_init(pstHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);
  u32DispBefore = g_stHook.u32DispatchCbCount;
  {
    uint32 u32PushBeforeBrk = g_stHook.u32PushCount;
    int64 i64Deadline = bf_now_utc_ms() + 4500LL;
    bf_chat_boot_resume_schedule();
    while ((bf_now_utc_ms() < i64Deadline) && (g_stHook.u32PushCount == u32PushBeforeBrk))
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    for (int iW = 0; iW < 16; iW++)
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore);
  memset(&stSql, 0, sizeof(stSql));
  stSql.iOp = 2;
  stSql.i64C = stSubB.stOut.i64DmConvID;
  stSql.i64D = stSubB.stOut.i64BotID;
  stSql.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(w6_sql_db_job, w6_sql_done, &stSql), DM_OK);
  wait_until_zero(&stSql.iPending);
  ASSERT_EQ_INT((int)stSql.i64Out1, 1);
  ASSERT_TRUE(stSql.i64Out2 >= 1);

  /* 双重幂等取消防 UAF */
  bf_chat_boot_resume_cancel();
  bf_chat_boot_resume_cancel();
  bf_svc_sched_fini();
  printf("  [PASS] test_w6_bf570_and_bf571_core\n");
}

static void test_w75_mode_b_watermark_and_qa_cold_blind(void)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stBW;
  bf_chat_handoff_eval_in_st stEv;
  bf_chat_handoff_eval_out_st stOut;
  bf_chat_handoff_trigger_in_st stTr;
  bf490_trig_wait_st stTrW;
  char acPre[1024];
  size_t uPreLen = 0u;
  int64 i64Bot = 0;
  int64 i64Conv = 0;

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 4;
  stBIn.pcName = "W75ColdBlindQA";
  stBIn.pcVendor = "agy";
  stBIn.pcModel = "gemini-4-neon-high";
  stBIn.pcPermMode = "default";
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW), DM_OK);
  wait_until_zero(&stBW.iPending);
  ASSERT_EQ_INT(stBW.iRc, DM_OK);
  i64Bot = stBW.stOut.i64BotID;
  i64Conv = stBW.stOut.i64DmConvID;

  /* 1. BF-665: 1M 窗口在 200K..600K 且 compact_count=0..2 绿区绝不触发 mode_b_watermark；
   *    未知 context_window==0 时 >=520K 连续 2 轮才触发 mode_b_watermark 兜底 */
  bf_chat__handoff_on_turn_finished(i64Bot, i64Conv, 100000ULL, 1000000ULL);
  bf_chat__handoff_on_turn_finished(i64Bot, i64Conv, 385000ULL, 1000000ULL);
  memset(&stEv, 0, sizeof(stEv));
  stEv.i64BotID = i64Bot;
  stEv.i64ConvID = i64Conv;
  stEv.u32ContextPct = 38u;
  stEv.u32CompactCount = 2u;
  stEv.u64UsedTokens = 385000ULL;
  stEv.u64ContextWindow = 1000000ULL;
  stEv.bIsIdleBoundary = DM_TRUE;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_NONE);
  ASSERT_EQ_STR(stOut.acReason, "green");

  stEv.u32ContextPct = 0u;
  stEv.u32CompactCount = 0u;
  stEv.u64UsedTokens = 530000ULL;
  stEv.u64ContextWindow = 0ULL;
  stEv.bIsIdleBoundary = DM_TRUE;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_PRE_COMPACT_SYNC_ADVISED);
  stEv.bIsIdleBoundary = DM_FALSE;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_BLOCKED_GUARD);
  ASSERT_EQ_STR(stOut.acGuardCode, "G1");

  stEv.bIsIdleBoundary = DM_TRUE;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_AUTO_HANDOFF);
  ASSERT_EQ_STR(stOut.acReason, "mode_b_watermark");

  /* 2. QA 纯冷盲交接 (bSkipSummary=TRUE / mode="cold_blind"): 摘要为空且 0 前导注入 */
  memset(&stTr, 0, sizeof(stTr));
  stTr.i64BotID = i64Bot;
  stTr.i64ConvID = i64Conv;
  stTr.pcReasonOpt = "mode_b_watermark";
  stTr.pcModeOpt = "cold_blind";
  stTr.bSkipSummary = DM_TRUE;
  stTr.u64BeforeTokens = 385000ULL;
  stTr.u64ContextWindow = 1000000ULL;
  memset(&stTrW, 0, sizeof(stTrW));
  stTrW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_trigger(&stTr, bf490_on_trig_cb, &stTrW), DM_OK);
  wait_until_zero(&stTrW.iPending);
  ASSERT_EQ_INT(stTrW.iRc, DM_OK);
  ASSERT_TRUE(stTrW.stOut.bOk);
  ASSERT_EQ_STR(stTrW.stOut.acMode, "cold_blind");
  ASSERT_EQ_STR(stTrW.stOut.acSummary, "");
  ASSERT_EQ_INT(bf_chat_take_postcompact_preamble(i64Bot, i64Conv, acPre, sizeof(acPre), &uPreLen),
                DM_OK);
  ASSERT_EQ_INT((int)uPreLen, 0);
  printf("  [PASS] W7.5 Mode B min(88%%,380K) & QA cold_blind skip-summary handoff\n");
}

typedef struct w81_reset_spy
{
  uint32 u32HandoffResetCnt;
  uint32 u32SessResetCnt;
  int64 i64LastBotID;
  int64 i64LastConvID;
} w81_reset_spy_st;

static w81_reset_spy_st g_stW81Spy;

static void w81_on_handoff_reset(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_io void *pvUser)
{
  (void)pvUser;
  g_stW81Spy.u32HandoffResetCnt++;
  g_stW81Spy.i64LastBotID = i64BotID;
  g_stW81Spy.i64LastConvID = i64ConvID;
}

static void w81_on_sess_reset(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                              dm_in uint64 u64AfterTokens, dm_io void *pvUser)
{
  (void)i64BotID;
  (void)i64ConvID;
  (void)u64AfterTokens;
  (void)pvUser;
  g_stW81Spy.u32SessResetCnt++;
}

typedef struct w81_turn_status_chk
{
  int iPending;
  int iRc;
  int64 i64TurnID;
  char acStatus[32];
} w81_turn_status_chk_st;

static int w81_turn_status_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  w81_turn_status_chk_st *pstC = (w81_turn_status_chk_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb, "SELECT status FROM chat_turn WHERE id=?1;", &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstStmt, 1, pstC->i64TurnID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    const char *pcSt = dm_db_col_text(pstStmt, 0);
    if (NULL != pcSt)
      (void)snprintf(pstC->acStatus, sizeof(pstC->acStatus), "%s", pcSt);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void w81_turn_status_db_done(dm_in int iRc, dm_io void *pvUser)
{
  w81_turn_status_chk_st *pstC = (w81_turn_status_chk_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static void test_w81_bf591_defer_guard_and_handoff_reset_hook(void)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stBW;
  bf_chat_msg_send_in_st stMIn;
  send_wait_st stSW;
  id_wait_st stIdW;
  bf_chat_handoff_trigger_in_st stTr;
  bf490_trig_wait_st stTrW;
  bf_chat_handoff_eval_in_st stEv;
  bf_chat_handoff_eval_out_st stOut;
  w81_turn_status_chk_st stChk;
  bf_chat_on_session_reset_fn pfOrigSess = g_stBfChatMgr.stHooks.pfOnSessionReset;
  bf_chat_on_handoff_reset_fn pfOrigHandoff = g_stBfChatMgr.stHooks.pfOnHandoffReset;
  int64 i64Bot = 0;
  int64 i64Conv = 0;
  int64 i64TurnID = 0;
  char acPre[512];
  size_t uPreLen = 0u;
  int iW = 0;

  memset(&g_stW81Spy, 0, sizeof(g_stW81Spy));
  g_stBfChatMgr.stHooks.pfOnSessionReset = w81_on_sess_reset;
  g_stBfChatMgr.stHooks.pfOnHandoffReset = w81_on_handoff_reset;

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 4;
  stBIn.pcName = "W81DeferHandoffBot";
  stBIn.pcVendor = "agy";
  stBIn.pcModel = "gemini-4-neon-high";
  stBIn.pcPermMode = "default";
  memset(&stBW, 0, sizeof(stBW));
  stBW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW), DM_OK);
  wait_until_zero(&stBW.iPending);
  ASSERT_EQ_INT(stBW.iRc, DM_OK);
  i64Bot = stBW.stOut.i64BotID;
  i64Conv = stBW.stOut.i64DmConvID;

  bf_chat__handoff_on_turn_finished(i64Bot, i64Conv, 100000ULL, 1000000ULL);
  bf_chat__handoff_on_turn_finished(i64Bot, i64Conv, 200000ULL, 1000000ULL);

  /* 开启活跃回合 */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64Conv;
  stMIn.pcBodyText = "w81 active turn";
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_EQ_INT(stSW.iRc, DM_OK);
  i64TurnID = stSW.stOut.i64TurnID;
  ASSERT_TRUE(i64TurnID > 0);

  /* 活跃回合内挂起 defer_after_turn=true */
  memset(&stTr, 0, sizeof(stTr));
  stTr.i64BotID = i64Bot;
  stTr.i64ConvID = i64Conv;
  stTr.pcReasonOpt = "ai_self_handoff";
  stTr.pcSelfSummaryOpt = "W81 deferred self summary";
  stTr.bDeferAfterTurn = DM_TRUE;
  memset(&stTrW, 0, sizeof(stTrW));
  stTrW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_handoff_trigger(&stTr, bf490_on_trig_cb, &stTrW), DM_OK);
  wait_until_zero(&stTrW.iPending);
  ASSERT_EQ_INT(stTrW.iRc, DM_OK);
  ASSERT_TRUE(stTrW.stOut.bDeferred);

  /* 1. 挂起 deferred 期间 evaluate 遇到红区换班请求必须命中 G5 互斥，避免与 Mode B 冲突 */
  memset(&stEv, 0, sizeof(stEv));
  stEv.i64BotID = i64Bot;
  stEv.i64ConvID = i64Conv;
  stEv.u32ContextPct = 38u;
  stEv.u32CompactCount = 5u;
  stEv.u64UsedTokens = 385000ULL;
  stEv.u64ContextWindow = 1000000ULL;
  stEv.bIsIdleBoundary = DM_TRUE;
  ASSERT_EQ_INT(bf_chat_handoff_evaluate(&stEv, &stOut), DM_OK);
  ASSERT_EQ_INT(stOut.eAction, BF_HANDOFF_ACT_BLOCKED_GUARD);
  ASSERT_EQ_STR(stOut.acGuardCode, "G5");

  /* 2. 活跃期内调用 on_turn_idle 绝不提前弹出 deferred */
  ASSERT_EQ_INT(bf_chat_handoff_on_turn_idle(i64Bot, i64Conv), DM_OK);
  for (iW = 0; iW < 10; iW++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  ASSERT_EQ_INT(g_stW81Spy.u32HandoffResetCnt, 0);
  ASSERT_EQ_INT(g_stW81Spy.u32SessResetCnt, 0);

  /* 3. 正常 done 结案后由空闲边界弹出，只调 pfOnHandoffReset 不调破坏性 pfOnSessionReset */
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(i64TurnID, i64Conv, i64Bot, "w81 clean reply",
                                    "{\"used_tokens\":385000}", "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  for (iW = 0; (iW < 80) && (g_stW81Spy.u32HandoffResetCnt < 1u); iW++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  ASSERT_EQ_INT(g_stW81Spy.u32HandoffResetCnt, 1);
  ASSERT_EQ_INT(g_stW81Spy.u32SessResetCnt, 0);
  ASSERT_EQ_INT(g_stW81Spy.i64LastBotID, i64Bot);
  ASSERT_EQ_INT(g_stW81Spy.i64LastConvID, i64Conv);

  memset(&stChk, 0, sizeof(stChk));
  stChk.iPending = 1;
  stChk.i64TurnID = i64TurnID;
  ASSERT_EQ_INT(dm_db_submit(w81_turn_status_db_job, w81_turn_status_db_done, &stChk), DM_OK);
  wait_until_zero(&stChk.iPending);
  ASSERT_EQ_INT(stChk.iRc, DM_OK);
  ASSERT_EQ_STR(stChk.acStatus, "done");

  ASSERT_EQ_INT(bf_chat_take_postcompact_preamble(i64Bot, i64Conv, acPre, sizeof(acPre), &uPreLen),
                DM_OK);
  ASSERT_TRUE((uPreLen > 0u) && (NULL != strstr(acPre, "W81 deferred self summary")));

  g_stBfChatMgr.stHooks.pfOnSessionReset = pfOrigSess;
  g_stBfChatMgr.stHooks.pfOnHandoffReset = pfOrigHandoff;
  printf("  [PASS] TC-W81-591-04: defer_after_turn G5 mutex, idle guard & pfOnHandoffReset\n");
}

static void test_w9_bf592_windows_and_reject(int64 i64Proj, int64 i64ConvA, int64 i64BotA)
{
  bf_chat_msg_send_in_st stMIn;
  send_wait_st stSendW;
  id_wait_st stIdW;
  uint32 u32D = 0u;
  uint32 u32C = 0u;
  uint32 u32I = 0u;
  int64 i64BaseMs = 1765000000000LL;

  /* 1. 多波有序任务流水线：5 波 x 4 任务 = 40 次系统任务唤醒（历时 40 分钟）全部 DM_OK */
  bf_chat__collab_on_human_activity(i64Proj);
  for (u32I = 0u; u32I < 20u; u32I++)
  {
    int64 i64TaskT = i64BaseMs + (int64)u32I * 120000LL;
    bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE); /* task_create 前向推进 */
    ASSERT_EQ_INT(bf_chat__collab_step_task_chain(i64Proj, i64TaskT, &u32D, &u32C), DM_OK);
    ASSERT_EQ_INT(u32D, 1);
    ASSERT_EQ_INT(u32C, 1);

    bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE); /* 首次无驳回 task_submit */
    ASSERT_EQ_INT(bf_chat__collab_step_task_chain(i64Proj, i64TaskT + 20000LL, &u32D, &u32C),
                  DM_OK);
    ASSERT_EQ_INT(u32D, 1);
    ASSERT_EQ_INT(u32C, 1);

    bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE); /* task_accept 验收推进 */
  }

  /* 2. 真实 bf_chat_msg_send DB 路径：连续 16 次任务唤醒（超原 12 跳上限）全部放行 */
  bf_chat__collab_on_human_activity(i64Proj);
  for (u32I = 0u; u32I < 16u; u32I++)
  {
    static const char *const apcTaskMsgs[4] = {
        "[任务派发 #592] 执行波次子任务", "[任务提审 #592] 提交核验",
        "[并行批次 #592 完成] 汇总验收", "[决策 #592] 确认继续"};
    bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE);
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = i64ConvA;
    stMIn.i64TargetBotID = i64BotA;
    stMIn.pcSenderType = "system";
    stMIn.pcBodyText = apcTaskMsgs[u32I % 4u];
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    ASSERT_EQ_INT(stSendW.iRc, DM_OK);
    if (stSendW.stOut.i64TurnID > 0)
    {
      memset(&stIdW, 0, sizeof(stIdW));
      stIdW.iPending = 1;
      ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, i64ConvA, i64BotA, "ok", "{}",
                                        "done", on_id_cb, &stIdW),
                    DM_OK);
      wait_until_zero(&stIdW.iPending);
      ASSERT_EQ_INT(stIdW.iRc, DM_OK);
    }
  }

  /* 3. 驳回死循环保护：task_reject / 返工 submit 传 DM_FALSE，第 13 跳精准熔断 */
  bf_chat__collab_on_human_activity(i64Proj);
  for (u32I = 0u; u32I < BF_CHAT_TASK_CHAIN_DEPTH_MAX; u32I++)
  {
    bf_chat_reset_proj_pingpong(i64Proj, DM_FALSE);
    ASSERT_EQ_INT(
        bf_chat__collab_step_task_chain(i64Proj, i64BaseMs + (int64)u32I * 1000LL, &u32D, &u32C),
        DM_OK);
    ASSERT_EQ_INT(u32D, u32I + 1u);
  }
  bf_chat_reset_proj_pingpong(i64Proj, DM_FALSE);
  ASSERT_EQ_INT(bf_chat__collab_step_task_chain(i64Proj, i64BaseMs + 13000LL, &u32D, &u32C),
                BF_CHAT_E_PINGPONG_LIMIT);

  /* 4. 60s 突发风暴护栏（24/60s）：即使每次都重置单链深度，第 25 次仍被拦截；人类发言清窗恢复 */
  bf_chat__collab_on_human_activity(i64Proj);
  for (u32I = 0u; u32I < 24u; u32I++)
  {
    bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE);
    ASSERT_EQ_INT(bf_chat__collab_step_task_chain(i64Proj, 0, &u32D, &u32C), DM_OK);
  }
  bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE);
  ASSERT_EQ_INT(bf_chat__collab_step_task_chain(i64Proj, 0, &u32D, &u32C),
                BF_CHAT_E_PINGPONG_LIMIT);

  /* 真实人类发言通过 bf_chat_msg_send 清窗恢复 */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64ConvA;
  stMIn.pcSenderType = "human";
  stMIn.pcBodyText = "人工确认继续下一波";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  if (stSendW.stOut.i64TurnID > 0)
  {
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, i64ConvA, i64BotA, "human ack", "{}",
                                      "done", on_id_cb, &stIdW),
                  DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  }
  ASSERT_EQ_INT(bf_chat__collab_step_task_chain(i64Proj, 0, &u32D, &u32C), DM_OK);

  /* 5. 10 分钟风暴护栏（64/10m）：错开 60s 突发窗（每 30s 4 次），第 65 次精准熔断，人类清窗恢复
   */
  bf_chat__collab_on_human_activity(i64Proj);
  for (u32I = 0u; u32I < 64u; u32I++)
  {
    int64 i64StepT = i64BaseMs + (int64)(u32I / 4u) * 30000LL + (int64)(u32I % 4u) * 1000LL;
    bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE);
    ASSERT_EQ_INT(bf_chat__collab_step_task_chain(i64Proj, i64StepT, &u32D, &u32C), DM_OK);
  }
  bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE);
  ASSERT_EQ_INT(bf_chat__collab_step_task_chain(i64Proj, i64BaseMs + 490000LL, &u32D, &u32C),
                BF_CHAT_E_PINGPONG_LIMIT);
  bf_chat__collab_on_human_activity(i64Proj);
  ASSERT_EQ_INT(bf_chat__collab_step_task_chain(i64Proj, i64BaseMs + 491000LL, &u32D, &u32C),
                DM_OK);
}

static void test_w9_bf592_task_chain_and_storm_guards(void)
{
  const int64 i64Proj = 59201;
  bf_chat_bot_create_in_st stBIn;
  bf_chat_conv_create_in_st stCIn;
  bf_chat_wake_req_st stWakeReq;
  bot_create_wait_st stBotW;
  id_wait_st stIdW;
  wake_wait_st stWakeW;
  int64 i64BotA = 0;
  int64 i64BotB = 0;
  int64 i64ConvA = 0;
  int64 i64GroupConv = 0;
  int64 ai64Members[2];
  uint32 u32R = 0u;

  /* 前缀补齐与伪造前缀零豁免直测 */
  ASSERT_TRUE(DM_TRUE == bf_chat__is_task_chain_msg("system", "[并行批次 #1 完成] 汇总"));
  ASSERT_TRUE(DM_TRUE == bf_chat__is_task_chain_msg("system", "[决策 #2] 请拍板"));
  ASSERT_TRUE(DM_FALSE == bf_chat__is_task_chain_msg("bot", "[任务派发 #999] @W9BotB"));
  ASSERT_TRUE(DM_FALSE == bf_chat__is_task_chain_msg("bot", "[任务提审 #999] @W9BotA"));
  ASSERT_TRUE(DM_FALSE == bf_chat__is_task_chain_msg("human", "[任务派发 #1] 人工转发"));

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = i64Proj;
  stBIn.pcName = "W9BotA";
  stBIn.pcRole = "coder";
  stBIn.pcVendor = "agy";
  stBIn.pcExecDeviceID = "dev_local";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  ASSERT_EQ_INT(stBotW.iRc, DM_OK);
  i64BotA = stBotW.stOut.i64BotID;
  i64ConvA = stBotW.stOut.i64DmConvID;

  stBIn.pcName = "W9BotB";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  ASSERT_EQ_INT(stBotW.iRc, DM_OK);
  i64BotB = stBotW.stOut.i64BotID;

  ai64Members[0] = i64BotA;
  ai64Members[1] = i64BotB;
  memset(&stCIn, 0, sizeof(stCIn));
  stCIn.i64ProjID = i64Proj;
  stCIn.pcKind = "named_group";
  stCIn.pcTitle = "W9Group";
  stCIn.pi64MemberBotIDs = ai64Members;
  stCIn.u32MemberCount = 2u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64GroupConv = stIdW.i64ID;

  /* 伪造 [任务派发 #] 前缀的普通 Bot 互吹第 4 轮必须精准熔断，绝不豁免 */
  /* BF-649: 每轮模拟对端消费并结束本轮且文案带轮次号，避免被 R1(<5s未消费) / R3(同净载) 提前合并 */
  bf_chat__collab_on_human_activity(i64Proj);
  memset(&stWakeReq, 0, sizeof(stWakeReq));
  stWakeReq.i64ConvID = i64GroupConv;
  stWakeReq.pcSenderType = "bot";
  stWakeReq.bTriggerWake = DM_TRUE;
  for (u32R = 0u; u32R < (BF_CHAT_PAIR_PINGPONG_MAX - 1u); u32R++)
  {
    char acBody[96];
    int64 i64TargetBot = (0u == (u32R % 2u)) ? i64BotB : i64BotA;
    dispatch_wait_st stDispW;
    (void)snprintf(acBody, sizeof(acBody),
                   (0u == (u32R % 2u)) ? "[任务派发 #999] @W9BotB 伪造 #%u"
                                       : "[任务提审 #999] @W9BotA 伪造 #%u",
                   (unsigned)u32R);
    stWakeReq.i64SenderBotID = (0u == (u32R % 2u)) ? i64BotA : i64BotB;
    stWakeReq.pcBodyText = acBody;
    memset(&stWakeW, 0, sizeof(stWakeW));
    stWakeW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
    wait_until_zero(&stWakeW.iPending);
    ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
    memset(&stDispW, 0, sizeof(stDispW));
    stDispW.iPending = 1;
    ASSERT_EQ_INT(
        bf_chat_wake_dispatch_queued(i64GroupConv, i64TargetBot, on_dispatch_cb, &stDispW), DM_OK);
    wait_until_zero(&stDispW.iPending);
    if ((DM_OK == stDispW.iRc) && (stDispW.i64TurnID > 0))
    {
      memset(&stIdW, 0, sizeof(stIdW));
      stIdW.iPending = 1;
      ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64GroupConv, i64TargetBot, "ok", "{}",
                                        "done", on_id_cb, &stIdW),
                    DM_OK);
      wait_until_zero(&stIdW.iPending);
    }
  }
  stWakeReq.i64SenderBotID = i64BotB;
  stWakeReq.pcBodyText = "[任务派发 #999] @W9BotA 第4轮伪造";
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, BF_CHAT_E_PINGPONG_LIMIT);

  /* 混合场景：3 轮自由聊后插入真实任务推进重置自由对计数，随后再次 4 轮自由聊仍熔断 */
  bf_chat__collab_on_human_activity(i64Proj);
  for (u32R = 0u; u32R < (BF_CHAT_PAIR_PINGPONG_MAX - 1u); u32R++)
  {
    char acBody[64];
    int64 i64TargetBot = (0u == (u32R % 2u)) ? i64BotB : i64BotA;
    dispatch_wait_st stDispW;
    (void)snprintf(acBody, sizeof(acBody),
                   (0u == (u32R % 2u)) ? "自由聊 @W9BotB #%u" : "自由聊 @W9BotA #%u",
                   (unsigned)u32R);
    stWakeReq.i64SenderBotID = (0u == (u32R % 2u)) ? i64BotA : i64BotB;
    stWakeReq.pcBodyText = acBody;
    memset(&stWakeW, 0, sizeof(stWakeW));
    stWakeW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
    wait_until_zero(&stWakeW.iPending);
    ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
    memset(&stDispW, 0, sizeof(stDispW));
    stDispW.iPending = 1;
    ASSERT_EQ_INT(
        bf_chat_wake_dispatch_queued(i64GroupConv, i64TargetBot, on_dispatch_cb, &stDispW), DM_OK);
    wait_until_zero(&stDispW.iPending);
    if ((DM_OK == stDispW.iRc) && (stDispW.i64TurnID > 0))
    {
      memset(&stIdW, 0, sizeof(stIdW));
      stIdW.iPending = 1;
      ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64GroupConv, i64TargetBot, "ok", "{}",
                                        "done", on_id_cb, &stIdW),
                    DM_OK);
      wait_until_zero(&stIdW.iPending);
    }
  }
  bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE); /* 模拟 task_create/accept 推进 */
  for (u32R = 0u; u32R < (BF_CHAT_PAIR_PINGPONG_MAX - 1u); u32R++)
  {
    char acBody[64];
    int64 i64TargetBot = (0u == (u32R % 2u)) ? i64BotB : i64BotA;
    dispatch_wait_st stDispW;
    (void)snprintf(acBody, sizeof(acBody),
                   (0u == (u32R % 2u)) ? "任务后聊 @W9BotB #%u" : "任务后聊 @W9BotA #%u",
                   (unsigned)u32R);
    stWakeReq.i64SenderBotID = (0u == (u32R % 2u)) ? i64BotA : i64BotB;
    stWakeReq.pcBodyText = acBody;
    memset(&stWakeW, 0, sizeof(stWakeW));
    stWakeW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
    wait_until_zero(&stWakeW.iPending);
    ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
    memset(&stDispW, 0, sizeof(stDispW));
    stDispW.iPending = 1;
    ASSERT_EQ_INT(
        bf_chat_wake_dispatch_queued(i64GroupConv, i64TargetBot, on_dispatch_cb, &stDispW), DM_OK);
    wait_until_zero(&stDispW.iPending);
    if ((DM_OK == stDispW.iRc) && (stDispW.i64TurnID > 0))
    {
      memset(&stIdW, 0, sizeof(stIdW));
      stIdW.iPending = 1;
      ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64GroupConv, i64TargetBot, "ok", "{}",
                                        "done", on_id_cb, &stIdW),
                    DM_OK);
      wait_until_zero(&stIdW.iPending);
    }
  }
  stWakeReq.i64SenderBotID = i64BotB;
  stWakeReq.pcBodyText = "再次超限 @W9BotA";
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, BF_CHAT_E_PINGPONG_LIMIT);

  test_w9_bf592_windows_and_reject(i64Proj, i64ConvA, i64BotA);
  printf(
      "  [PASS] TC-W9-592-01/02: multi-wave 40 wakes, reject 12-hop & storm/burst/spoof guards\n");
}

static void test_bf600_nowake_marker_matrix(void)
{
  const char *const apcPositive[] = {
      "[NO_REPLY]",
      "[no_reply]",
      "[no-reply]",
      "[No-Reply]",
      "[noreply]",
      "[NOREPLY]",
      "[NO-WAKE]",
      "[no-wake]",
      "[no_wake]",
      "[NO_WAKE]",
      "[nowake]",
      "[NoWake]",
      "[NO_REPLY] acknowledged",
      "[no-wake]\tsilent note",
      "NO_REPLY",
      "no_reply",
      "NO-REPLY",
      "no-reply",
      "NOREPLY",
      "NO_WAKE",
      "no-wake",
      "  NO_REPLY  \r",
      "\n  [NO_REPLY]  \n",
      "\r\n\t\nNO_REPLY\n  \n",
      "\n\n  [no-reply] done\nbody line",
      "body line\n  [NO_WAKE]  \n\n  \t",
      "first line\nNO_REPLY\r\n\r\n",
  };
  const char *const apcNegative[] = {
      "",
      "\n",
      "   \t\r\n  ",
      "收到 NO_REPLY 报错",
      "NO_REPLY 报错请排查",
      "please inspect [NO_REPLY] marker",
      "[NO_REPLY]attached",
      "[no-wake]extra",
      "first line\n[NO_REPLY]\nlast line",
      "first line\nNO_REPLY\nlast line",
      "normal reply",
  };
  size_t uI = 0u;

  ASSERT_TRUE(DM_FALSE == bf_chat_has_nowake_marker(NULL));
  for (uI = 0u; uI < (sizeof(apcPositive) / sizeof(apcPositive[0])); uI++)
  {
    ASSERT_TRUE(DM_TRUE == bf_chat_has_nowake_marker(apcPositive[uI]));
  }
  for (uI = 0u; uI < (sizeof(apcNegative) / sizeof(apcNegative[0])); uI++)
  {
    ASSERT_TRUE(DM_FALSE == bf_chat_has_nowake_marker(apcNegative[uI]));
  }
}

static void test_bf600_human_attach_empty_body_wake(int64 i64Proj, int64 i64BotA, int64 i64BotB,
                                                    int64 i64DmHumanA)
{
  bf_chat_conv_create_in_st stCIn;
  bf_chat_msg_send_in_st stMIn;
  id_wait_st stIdW;
  send_wait_st stSendW;
  dispatch_wait_st stDispW;
  int64 i64GroupConv = 0;
  int64 ai64Members[2];
  int64 i64OrigMgr = g_stHook.i64ManagerBotID;
  uint32 u32DispBefore = 0u;

  /* 人类带附件且 body_text="" 在 dm_human 与 named_group（含排队领队）仍正常唤醒 */
  g_stHook.i64ManagerBotID = i64BotA;
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64DmHumanA;
  stMIn.pcSenderType = "human";
  stMIn.pcBodyText = "";
  stMIn.pcAttachmentsJson =
      "[{\"name\":\"screen.png\",\"sha256\":\"bf600sha1\",\"mime_type\":\"image/png\"}]";
  u32DispBefore = g_stHook.u32DispatchCbCount;
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_TRUE(stSendW.stOut.i64TurnID > 0);
  ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, i64DmHumanA, i64BotA, "image received",
                                    "{}", "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);

  ai64Members[0] = i64BotA;
  ai64Members[1] = i64BotB;
  memset(&stCIn, 0, sizeof(stCIn));
  stCIn.i64ProjID = i64Proj;
  stCIn.pcKind = "named_group";
  stCIn.pcTitle = "BF600Group";
  stCIn.pi64MemberBotIDs = ai64Members;
  stCIn.u32MemberCount = 2u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64GroupConv = stIdW.i64ID;

  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64GroupConv;
  stMIn.pcSenderType = "human";
  stMIn.pcBodyText = "";
  stMIn.pcAttachmentsJson =
      "[{\"name\":\"doc.pdf\",\"sha256\":\"bf600sha2\",\"mime_type\":\"application/pdf\"}]";
  u32DispBefore = g_stHook.u32DispatchCbCount;
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_TRUE(stSendW.stOut.i64TurnID > 0);
  ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
  ASSERT_EQ_INT(g_stHook.i64LastDispatchBotID, i64BotA);
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, i64GroupConv, i64BotA,
                                    "[no-reply] noted", "{}", "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);

  /* 群聊带附件空正文排队后，bf_chat_dispatch_queued 仍正常唤醒群总管 BotA */
  (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "dev_local");
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  g_stHook.acOfflineDev[0] = '\0';
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_EQ_INT(stSendW.stOut.eQueueState, BF_QSTATE_QUEUED);

  memset(&stDispW, 0, sizeof(stDispW));
  stDispW.iPending = 1;
  ASSERT_EQ_INT(
      bf_chat_dispatch_queued(i64GroupConv, i64BotA, "turn_finish", on_dispatch_cb, &stDispW),
      DM_OK);
  wait_until_zero(&stDispW.iPending);
  ASSERT_EQ_INT(stDispW.iRc, DM_OK);
  ASSERT_TRUE(stDispW.i64TurnID > 0);
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64GroupConv, i64BotA, "pdf received", "{}",
                                    "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);

  g_stHook.i64ManagerBotID = i64OrigMgr;
}

static void test_bf600_dm_bot_and_attach_guards(void)
{
  const int64 i64Proj = 60001;
  bf_chat_bot_create_in_st stBIn;
  bf_chat_conv_create_in_st stCIn;
  bf_chat_wake_req_st stWakeReq;
  bf_chat_msg_send_in_st stMIn;
  bot_create_wait_st stBotW;
  id_wait_st stIdW;
  wake_wait_st stWakeW;
  send_wait_st stSendW;
  dispatch_wait_st stDispW;
  unread_wait_st stUnrW;
  int64 i64BotA = 0;
  int64 i64BotB = 0;
  int64 i64DmHumanA = 0;
  int64 i64DmBot = 0;
  int64 ai64Members[2];
  uint32 u32DispBefore = 0u;
  int iW = 0;

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = i64Proj;
  stBIn.pcName = "BF600BotA";
  stBIn.pcRole = "manager";
  stBIn.pcVendor = "agy";
  stBIn.pcExecDeviceID = "dev_local";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  ASSERT_EQ_INT(stBotW.iRc, DM_OK);
  i64BotA = stBotW.stOut.i64BotID;
  i64DmHumanA = stBotW.stOut.i64DmConvID;

  stBIn.pcName = "BF600BotB";
  stBIn.pcRole = "coder";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBotW), DM_OK);
  wait_until_zero(&stBotW.iPending);
  ASSERT_EQ_INT(stBotW.iRc, DM_OK);
  i64BotB = stBotW.stOut.i64BotID;

  ai64Members[0] = i64BotA;
  ai64Members[1] = i64BotB;
  memset(&stCIn, 0, sizeof(stCIn));
  stCIn.i64ProjID = i64Proj;
  stCIn.pcKind = "dm_bot";
  stCIn.pi64MemberBotIDs = ai64Members;
  stCIn.u32MemberCount = 2u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64DmBot = stIdW.i64ID;

  /* 1. dm_bot send_and_wake: [NO_REPLY]/NO_REPLY 免唤醒，正文含 NO_REPLY 不误杀 */
  memset(&stWakeReq, 0, sizeof(stWakeReq));
  stWakeReq.i64ConvID = i64DmBot;
  stWakeReq.i64SenderBotID = i64BotA;
  stWakeReq.pcSenderType = "bot";
  stWakeReq.bTriggerWake = DM_TRUE;
  stWakeReq.pcBodyText = "\n  [NO_REPLY]  \n";
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
  ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 0);
  ASSERT_TRUE(stWakeW.stRes.bSuppressedByMarker);

  stWakeReq.pcBodyText = "NO_REPLY";
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
  ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 0);
  ASSERT_TRUE(stWakeW.stRes.bSuppressedByMarker);

  stWakeReq.pcBodyText = "收到 NO_REPLY 报错，请排查";
  memset(&stWakeW, 0, sizeof(stWakeW));
  stWakeW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_send_and_wake(&stWakeReq, on_wake_cb, &stWakeW), DM_OK);
  wait_until_zero(&stWakeW.iPending);
  ASSERT_EQ_INT(stWakeW.iRc, DM_OK);
  ASSERT_EQ_INT(stWakeW.stRes.u32WokenCount, 1);
  ASSERT_TRUE(DM_FALSE == stWakeW.stRes.bSuppressedByMarker);

  /* 清空 BotB 未读，使后续 turn_finish 测试基线洁净 */
  memset(&stDispW, 0, sizeof(stDispW));
  stDispW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_wake_dispatch_queued(i64DmBot, i64BotB, on_dispatch_cb, &stDispW), DM_OK);
  wait_until_zero(&stDispW.iPending);
  ASSERT_EQ_INT(stDispW.iRc, DM_OK);
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stDispW.i64TurnID, i64DmBot, i64BotB, "\n  [NO_REPLY]  \n",
                                    "{}", "done", on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);

  /* 2. dm_bot turn_finish: 无附件纯空白 "\n" 回复严禁触发对端互唤 */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64DmBot;
  stMIn.i64TargetBotID = i64BotA;
  stMIn.pcSenderType = "bot";
  stMIn.i64SenderBotID = i64BotB;
  stMIn.pcBodyText = "trigger BotA blank reply check";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_TRUE(stSendW.stOut.i64TurnID > 0);

  u32DispBefore = g_stHook.u32DispatchCbCount;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, i64DmBot, i64BotA, "\n", "{}", "done",
                                    on_id_cb, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  for (iW = 0; iW < 16; iW++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore);
  memset(&stUnrW, 0, sizeof(stUnrW));
  stUnrW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_unread_list(i64BotB, DM_TRUE, on_unread_cb, &stUnrW), DM_OK);
  wait_until_zero(&stUnrW.iPending);
  ASSERT_EQ_INT(stUnrW.u32Count, 0);

  test_bf600_human_attach_empty_body_wake(i64Proj, i64BotA, i64BotB, i64DmHumanA);
}

static void test_bf600_nowake_noreply_and_blank_guard(void)
{
  test_bf600_nowake_marker_matrix();
  test_bf600_dm_bot_and_attach_guards();
  printf("  [PASS] TC-BF600: [NO_REPLY]/NO_REPLY, blank bot reply guard & human attach wake\n");
}

typedef struct bf610_chat_db_ctx
{
  int iPending;
  int iRc;
  int64 i64BotID;
  char acBotUid[64];
} bf610_chat_db_ctx_st;

static int bf610_chat_dirty_export_and_mem_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf610_chat_db_ctx_st *pstC = (bf610_chat_db_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  char *pcExtra = NULL;
  char *pcRedacted = NULL;
  dm_json_doc_t *pstDoc = NULL;
  int iJsonErr = DM_OK;
  int iRc = DM_OK;
  int64 i64ConvID = 0;
  char acMemJson[512];
  bf_chat_import_counts_st stCnt;

  /* 1. 向最新会话插入含孤立 0x80 与截断 3 字节序列的消息，验证 bf_chat_export_extra_db 严格清洗 */
  if (DM_OK == dm_db_prep(pstDb, "SELECT id FROM chat_conv ORDER BY id DESC LIMIT 1;", &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
      i64ConvID = dm_db_col_int64(pstS, 0);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (i64ConvID <= 0)
    return DM_NOT_FOUND;

  {
    const char acDirty[] = {'b', 'f', '6', '1', '0', '_', (char)0x80, (char)0xE4, (char)0xB8, '\0'};
    iRc = dm_db_prep(
        pstDb,
        "INSERT INTO chat_msg(msg_uid, conv_id, conv_seq, client_msg_id, sender_type, "
        "sender_bot_id, msg_kind, body_text, card_json, attachments_json, queue_state, "
        "reply_to_msg_id, fed_turn_id, turn_id, status, origin_device_id, created_ms, updated_ms) "
        "VALUES('msg_bf610_dirty_utf8', ?1, 999999, '', 'human', 0, 'text', ?2, '{}', '[]', "
        "'SENT', 0, 0, 0, 'done', 'dev_local', 1700000010000, 1700000010000);",
        &pstS);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    (void)dm_db_bind_text(pstS, 2, acDirty, 9);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    pstS = NULL;
    if (DM_OK != iRc)
      return iRc;
  }

  iRc = bf_chat_export_extra_db(pstDb, DM_TRUE, &pcExtra, &pcRedacted);
  if (DM_OK != iRc)
    return iRc;
  pstDoc = dm_json_read(pcExtra, strlen(pcExtra), BF_IMPORT_FILE_MAX_BYTES, &iJsonErr);
  if ((NULL == pstDoc) || (NULL == strstr(pcExtra, "bf610_\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD")))
  {
    if (NULL != pstDoc)
      dm_json_doc_free(pstDoc);
    dm_free_tag(pcExtra);
    if (NULL != pcRedacted)
      dm_free_tag(pcRedacted);
    return DM_JSON_SYNTAX;
  }
  dm_json_doc_free(pstDoc);
  dm_free_tag(pcExtra);
  if (NULL != pcRedacted)
    dm_free_tag(pcRedacted);

  /* 清理测试脏消息行 */
  if (DM_OK ==
      dm_db_prep(pstDb, "DELETE FROM chat_msg WHERE msg_uid='msg_bf610_dirty_utf8';", &pstS))
  {
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
    pstS = NULL;
  }

  /* 2. 验证独立 bot_memories 仅凭 bot_uid（新 source_tag）即可命中已有 Bot */
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT id, bot_uid FROM chat_bot ORDER BY id DESC LIMIT 1;", &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      pstC->i64BotID = dm_db_col_int64(pstS, 0);
      bf_str_copy(pstC->acBotUid, sizeof(pstC->acBotUid), dm_db_col_text(pstS, 1));
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if ((pstC->i64BotID <= 0) || ('\0' == pstC->acBotUid[0]))
    return DM_NOT_FOUND;

  (void)snprintf(acMemJson, sizeof(acMemJson),
                 "{\"version\":3,\"extra\":{\"bot_memories\":[{\"bot_uid\":\"%s\","
                 "\"content\":\"bf610-standalone-bot-mem\"}]}}",
                 pstC->acBotUid);
  memset(&stCnt, 0, sizeof(stCnt));
  iRc = bf_chat_import_extra_db(pstDb, "bf610_mem_only_tag", acMemJson, strlen(acMemJson), NULL,
                                &stCnt);
  if ((DM_OK != iRc) || (1u != stCnt.u32Mems))
    return DM_INVALID;

  if (DM_OK == dm_db_prep(pstDb, "SELECT content FROM chat_mem_bot WHERE bot_id=?1;", &pstS))
  {
    bool_t bOk = DM_FALSE;
    (void)dm_db_bind_int64(pstS, 1, pstC->i64BotID);
    if ((DM_DB_ROW == dm_db_step(pstS)) &&
        (0 == strcmp(dm_db_col_text(pstS, 0), "bf610-standalone-bot-mem")))
      bOk = DM_TRUE;
    dm_db_finalize(pstS);
    if (DM_FALSE == bOk)
      return DM_INVALID;
  }
  return DM_OK;
}

static void bf610_chat_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf610_chat_db_ctx_st *pstC = (bf610_chat_db_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static void test_bf610_utf8_and_chat_io(void)
{
  /* TC-BF610-L1-07: 有界 UTF-8 校验器、bf_jbuf 转义与末尾截断字节 ASan 边界 */
  const unsigned char auValid1[] = {'A'};
  const unsigned char auValid2[] = {0xC3u, 0xA9u};
  const unsigned char auValid3[] = {0xE4u, 0xB8u, 0xADu};
  const unsigned char auValid4[] = {0xF0u, 0x9Fu, 0x98u, 0x80u};
  const unsigned char auLone80[] = {0x80u};
  const unsigned char auOverlong2[] = {0xC0u, 0xAFu};
  const unsigned char auOverlong3[] = {0xE0u, 0x80u, 0xAFu};
  const unsigned char auSurrogate[] = {0xEDu, 0xA0u, 0x80u};
  const unsigned char auAboveMax[] = {0xF4u, 0x90u, 0x80u, 0x80u};
  unsigned char *puExact1 = NULL;
  unsigned char *puExact2 = NULL;
  unsigned char *puExact3 = NULL;
  bf_jbuf_st stJb;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;
  char *pcClean = NULL;
  size_t uCleanLen = 0u;
  bf610_chat_db_ctx_st stDbCtx;

  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(auValid1, sizeof(auValid1)), 1);
  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(auValid2, sizeof(auValid2)), 2);
  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(auValid3, sizeof(auValid3)), 3);
  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(auValid4, sizeof(auValid4)), 4);
  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(auLone80, sizeof(auLone80)), 0);
  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(auOverlong2, sizeof(auOverlong2)), 0);
  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(auOverlong3, sizeof(auOverlong3)), 0);
  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(auSurrogate, sizeof(auSurrogate)), 0);
  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(auAboveMax, sizeof(auAboveMax)), 0);
  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(auValid4, 0u), 0);

  /* 精确长度堆缓冲（无尾随 NUL），确保末尾截断 2/3/4 字节首字节 0 越界读 */
  puExact1 = (unsigned char *)dm_malloc_tag(1u, DM_MEM_TAG_SCENARIO);
  puExact2 = (unsigned char *)dm_malloc_tag(2u, DM_MEM_TAG_SCENARIO);
  puExact3 = (unsigned char *)dm_malloc_tag(3u, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE((NULL != puExact1) && (NULL != puExact2) && (NULL != puExact3));
  puExact1[0] = 0xC2u;
  puExact2[0] = 0xE4u;
  puExact2[1] = 0xB8u;
  puExact3[0] = 0xF0u;
  puExact3[1] = 0x9Fu;
  puExact3[2] = 0x98u;
  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(puExact1, 1u), 0);
  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(puExact2, 2u), 0);
  ASSERT_EQ_INT(bf_utf8_valid_seq_len_n(puExact3, 3u), 0);

  ASSERT_EQ_INT(bf_utf8_sanitize_copy_if_needed((const char *)puExact3, 3u, &pcClean, &uCleanLen),
                DM_OK);
  ASSERT_TRUE(NULL != pcClean);
  ASSERT_EQ_INT(uCleanLen, 9);
  ASSERT_EQ_STR(pcClean, "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");
  dm_free_tag(pcClean);
  pcClean = NULL;

  /* 全合法 UTF-8 走零分配快路径 */
  ASSERT_EQ_INT(bf_utf8_sanitize_copy_if_needed("{\"k\":\"\xE4\xB8\xAD\xF0\x9F\x98\x80\"}", 15u,
                                                &pcClean, &uCleanLen),
                DM_OK);
  ASSERT_TRUE(NULL == pcClean);
  ASSERT_EQ_INT(uCleanLen, 0);

  dm_free_tag(puExact1);
  dm_free_tag(puExact2);
  dm_free_tag(puExact3);

  /* bf_jbuf_append_json_str 严格转义并替换所有非法字节为 U+FFFD */
  ASSERT_EQ_INT(bf_jbuf_init(&stJb, 64u, DM_MEM_TAG_SCENARIO), DM_OK);
  {
    const char acMix[] = {'o',        'k',        (char)0x80, (char)0xC0, (char)0xAF,
                          (char)0xED, (char)0xA0, (char)0x80, (char)0xE4, (char)0xB8,
                          (char)0xAD, (char)0xF0, (char)0x9F, (char)0x98, '\0'};
    ASSERT_EQ_INT(bf_jbuf_append_s(&stJb, "{\"s\":"), DM_OK);
    ASSERT_EQ_INT(bf_jbuf_append_json_str(&stJb, acMix), DM_OK);
    ASSERT_EQ_INT(bf_jbuf_append_c(&stJb, '}'), DM_OK);
    pstDoc = dm_json_read(stJb.pcBuf, stJb.uLen, 4096u, &iErr);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_TRUE(NULL != strstr(dm_json_str(dm_json_doc_root(pstDoc), "/s", ""), "\xE4\xB8\xAD"));
    ASSERT_TRUE(NULL != strstr(dm_json_str(dm_json_doc_root(pstDoc), "/s", ""), "\xEF\xBF\xBD"));
    dm_json_doc_free(pstDoc);
  }
  bf_jbuf_fini(&stJb);

  /* DB 实测脏 UTF-8 导出清洗 + 独立 bot_memories 按 bot_uid 命中 */
  memset(&stDbCtx, 0, sizeof(stDbCtx));
  stDbCtx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf610_chat_dirty_export_and_mem_db_job, bf610_chat_db_done, &stDbCtx),
                DM_OK);
  wait_until_zero(&stDbCtx.iPending);
  ASSERT_EQ_INT(stDbCtx.iRc, DM_OK);
  printf("  [PASS] TC-BF610-L1-07 & L1-02(mem_uid): bounded UTF-8 sanitizer, dirty export & "
         "bot_memories bot_uid\n");
}

typedef struct bf643_sync_ctx
{
  int iPending;
  int iRc;
  int iFailStep;
} bf643_sync_ctx_st;

static int bf643_sync_human_reset_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf643_sync_ctx_st *pstC = (bf643_sync_ctx_st *)pvUser;
  const bf__sync_entity_st *pstMsg = sync__find_entity("msg");
  dm_stmt_st *pstS = NULL;
  int64 i64ProjID = 0;
  char acConvUid[BF_CHAT_UID_CAP] = "";
  char acJson[512];
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  if ((NULL == pstMsg) || (NULL == pstMsg->stReg.pfApply))
  {
    pstC->iFailStep = 1;
    return DM_NOT_FOUND;
  }
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT proj_id, conv_uid FROM chat_conv WHERE proj_id>0 LIMIT 1;", &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64ProjID = dm_db_col_int64(pstS, 0);
      bf_str_copy(acConvUid, sizeof(acConvUid), dm_db_col_text(pstS, 1));
    }
    dm_db_finalize(pstS);
  }
  if ((i64ProjID <= 0) || ('\0' == acConvUid[0]))
  {
    pstC->iFailStep = 2;
    return DM_NOT_FOUND;
  }

  bf_chat_reset_proj_pingpong(i64ProjID, DM_TRUE);
  bf_chat__collab_pair_bump(i64ProjID, 901, 902, i64Now);
  bf_chat__collab_pair_bump(i64ProjID, 901, 902, i64Now);
  bf_chat__collab_pair_bump(i64ProjID, 901, 902, i64Now);
  if (DM_TRUE != bf_chat__collab_pair_exceeded(i64ProjID, 901, 902))
  {
    pstC->iFailStep = 3;
    return DM_FAILD;
  }

  /* 1. Synced bot message must keep pair locked */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"conv_uid\":\"%s\",\"conv_seq\":900001,\"sender_type\":\"bot\","
                 "\"body_text\":\"bot reply\",\"created_ms\":%lld,\"updated_ms\":%lld}",
                 acConvUid, (long long)i64Now, (long long)i64Now);
  iRc = pstMsg->stReg.pfApply(pstDb, "msg_bf643_sync_bot", acJson, pstMsg->stReg.pvCtx);
  if ((DM_OK != iRc) || (DM_TRUE != bf_chat__collab_pair_exceeded(i64ProjID, 901, 902)))
  {
    pstC->iFailStep = 4;
    return DM_FAILD;
  }

  /* 2. Synced stale human message (now - 600s) must keep pair locked */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"conv_uid\":\"%s\",\"conv_seq\":900002,\"sender_type\":\"human\","
                 "\"body_text\":\"stale human\",\"created_ms\":%lld,\"updated_ms\":%lld}",
                 acConvUid, (long long)(i64Now - 600000LL), (long long)(i64Now - 600000LL));
  iRc = pstMsg->stReg.pfApply(pstDb, "msg_bf643_sync_stale", acJson, pstMsg->stReg.pvCtx);
  if ((DM_OK != iRc) || (DM_TRUE != bf_chat__collab_pair_exceeded(i64ProjID, 901, 902)))
  {
    pstC->iFailStep = 5;
    return DM_FAILD;
  }

  /* 3. Synced fresh human message (now) must unlock pair */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"conv_uid\":\"%s\",\"conv_seq\":900003,\"sender_type\":\"human\","
                 "\"body_text\":\"fresh human\",\"created_ms\":%lld,\"updated_ms\":%lld}",
                 acConvUid, (long long)i64Now, (long long)i64Now);
  iRc = pstMsg->stReg.pfApply(pstDb, "msg_bf643_sync_fresh", acJson, pstMsg->stReg.pvCtx);
  if ((DM_OK != iRc) || (DM_FALSE != bf_chat__collab_pair_exceeded(i64ProjID, 901, 902)))
  {
    pstC->iFailStep = 6;
    return DM_FAILD;
  }

  /* 4. Duplicate replay (dm_db_changes == 0) must NOT falsely unlock a re-locked pair */
  bf_chat__collab_pair_bump(i64ProjID, 901, 902, i64Now);
  bf_chat__collab_pair_bump(i64ProjID, 901, 902, i64Now);
  bf_chat__collab_pair_bump(i64ProjID, 901, 902, i64Now);
  if (DM_TRUE != bf_chat__collab_pair_exceeded(i64ProjID, 901, 902))
  {
    pstC->iFailStep = 7;
    return DM_FAILD;
  }
  iRc = pstMsg->stReg.pfApply(pstDb, "msg_bf643_sync_fresh", acJson, pstMsg->stReg.pvCtx);
  if ((DM_OK != iRc) || (DM_TRUE != bf_chat__collab_pair_exceeded(i64ProjID, 901, 902)))
  {
    pstC->iFailStep = 8;
    return DM_FAILD;
  }

  (void)dm_db_exec(pstDb, "DELETE FROM chat_msg WHERE msg_uid LIKE 'msg_bf643_sync_%';");
  bf_chat_reset_proj_pingpong(i64ProjID, DM_TRUE);
  return DM_OK;
}

static void bf643_sync_human_reset_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf643_sync_ctx_st *pstC = (bf643_sync_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static void test_bf643_pingpong_ttl_and_sync_human_reset(void)
{
  const int64 i64Proj = 9643;
  const int64 i64T0 = 1797000000000LL;
  const int64 i64T1 = i64T0 + 500000LL;
  const int64 i64TBack = (i64T1 + 180002LL) - 3600000LL;
  bf_svc_sync_opt_st stSyncOpt;
  bf643_sync_ctx_st stCtx;

  /* TC-BF643-01: TTL boundary 179999 vs 180000, bump reset, small & large backward skew */
  bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE);
  bf_chat__collab_pair_bump(i64Proj, 101, 202, i64T0);
  bf_chat__collab_pair_bump(i64Proj, 101, 202, i64T0);
  bf_chat__collab_pair_bump(i64Proj, 101, 202, i64T0);
  ASSERT_TRUE(DM_TRUE == bf_chat__collab_pair_exceeded_at(i64Proj, 101, 202, i64T0 + 179999LL));
  ASSERT_TRUE(DM_FALSE == bf_chat__collab_pair_exceeded_at(i64Proj, 101, 202, i64T0 + 180000LL));

  bf_chat__collab_pair_bump(i64Proj, 101, 202, i64T1);
  bf_chat__collab_pair_bump(i64Proj, 101, 202, i64T1);
  bf_chat__collab_pair_bump(i64Proj, 101, 202, i64T1);
  bf_chat__collab_pair_bump(i64Proj, 101, 202, i64T1 + 180000LL);
  ASSERT_TRUE(DM_FALSE == bf_chat__collab_pair_exceeded_at(i64Proj, 101, 202, i64T1 + 180001LL));

  bf_chat__collab_pair_bump(i64Proj, 101, 202, i64T1 + 180002LL);
  bf_chat__collab_pair_bump(i64Proj, 101, 202, i64T1 + 180002LL);
  ASSERT_TRUE(DM_TRUE ==
              bf_chat__collab_pair_exceeded_at(i64Proj, 101, 202, (i64T1 + 180002LL) - 5000LL));
  ASSERT_TRUE(DM_TRUE == bf_chat__collab_pair_exceeded_at(i64Proj, 101, 202, i64TBack));
  ASSERT_TRUE(DM_TRUE == bf_chat__collab_pair_exceeded_at(i64Proj, 101, 202, i64TBack + 179999LL));
  ASSERT_TRUE(DM_FALSE == bf_chat__collab_pair_exceeded_at(i64Proj, 101, 202, i64TBack + 180000LL));
  bf_chat_reset_proj_pingpong(i64Proj, DM_TRUE);
  printf("  [PASS] TC-BF643-01 pingpong 3m TTL boundary, bump reset & clock skew guards\n");

  /* TC-BF643-02: cross-node sync human reset + bot/stale/duplicate non-reset */
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_bf643_sec";
  stSyncOpt.u32DebounceMs = 50u;
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_svc_sync_init(&stSyncOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);
  bf_chat__sync_register();

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf643_sync_human_reset_db_job, bf643_sync_human_reset_db_done, &stCtx),
                DM_OK);
  wait_until_zero(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iFailStep, 0);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  bf_svc_sync_fini();
  printf("  [PASS] TC-BF643-02 cross-node sync human reset (bot/stale/fresh/dup)\n");
}

static void test_bf883_bf907_sys_queue_coalesce_and_channel_hdr(void)
{
  bf_chat_bot_create_in_st stBIn;
  bot_create_wait_st stDirW;
  bot_create_wait_st stQaW;
  id_wait_st stDmBotW;
  bf_chat_msg_send_in_st stMIn;
  send_wait_st stSW;
  rc_wait_st stCancelW;
  char acBody[128];
  char acExpectChan[192];
  char acExpectRoute[192];
  int64 i64FirstTurn = 0;
  uint32 u32I = 0u;
  uint32 u32DispBefore = 0u;

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 4;
  stBIn.pcName = "BF883DirBot";
  stBIn.pcVendor = "agy";
  stBIn.pcModel = "gemini-4-neon-high";
  memset(&stDirW, 0, sizeof(stDirW));
  stDirW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stDirW), DM_OK);
  wait_until_zero(&stDirW.iPending);
  ASSERT_EQ_INT(stDirW.iRc, DM_OK);

  stBIn.pcName = "BF883QaBot";
  memset(&stQaW, 0, sizeof(stQaW));
  stQaW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stQaW), DM_OK);
  wait_until_zero(&stQaW.iPending);
  ASSERT_EQ_INT(stQaW.iRc, DM_OK);

  memset(&stDmBotW, 0, sizeof(stDmBotW));
  stDmBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_ensure_dm_bot(4, stDirW.stOut.i64BotID, stQaW.stOut.i64BotID, on_id_cb,
                                           &stDmBotW),
                DM_OK);
  wait_until_zero(&stDmBotW.iPending);
  ASSERT_EQ_INT(stDmBotW.iRc, DM_OK);

  /* BF-907a: system [任务提审] into dm_bot MUST prepend [CHANNEL ...] + [ROUTE_HINT ... dm_human]
   */
  bf_chat__collab_on_human_activity(4);
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stDmBotW.i64ID;
  stMIn.i64TargetBotID = stDirW.stOut.i64BotID;
  stMIn.pcSenderType = "system";
  stMIn.pcBodyText =
      "[\xE4\xBB\xBB\xE5\x8A\xA1\xE6\x8F\x90\xE5\xAE\xA1 #907 uid=tsk_bf907] qa pass";
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_EQ_INT(stSW.iRc, DM_OK);
  i64FirstTurn = stSW.stOut.i64TurnID;
  ASSERT_TRUE(i64FirstTurn > 0);
  (void)snprintf(acExpectChan, sizeof(acExpectChan),
                 "[CHANNEL conv_id=%lld kind=dm_bot peer_bot_id=%lld reply_mode=bot_telegraphic]",
                 (long long)stDmBotW.i64ID, (long long)stQaW.stOut.i64BotID);
  (void)snprintf(acExpectRoute, sizeof(acExpectRoute), "botflow_chat_send(conv_id=%lld)",
                 (long long)stDirW.stOut.i64DmConvID);
  ASSERT_TRUE(0 == strncmp(g_stHook.acLastDispatchPrompt, acExpectChan, strlen(acExpectChan)));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "[ROUTE_HINT:"));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, acExpectRoute));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "tsk_bf907"));

  /* Cancel active turn to test human send (no [CHANNEL prefix) and dm_human system wakes */
  memset(&stCancelW, 0, sizeof(stCancelW));
  stCancelW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_cancel(i64FirstTurn, stDirW.stOut.i64BotID, on_rc_cb, &stCancelW),
                DM_OK);
  wait_until_zero(&stCancelW.iPending);
  ASSERT_EQ_INT(stCancelW.iRc, DM_OK);

  /* Plain human send in dm_human must NOT get system [CHANNEL header */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stDirW.stOut.i64DmConvID;
  stMIn.pcBodyText = "plain human hello";
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_EQ_INT(stSW.iRc, DM_OK);
  ASSERT_TRUE(0 != strncmp(g_stHook.acLastDispatchPrompt, "[CHANNEL ", 9u));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "plain human hello"));

  memset(&stCancelW, 0, sizeof(stCancelW));
  stCancelW.iPending = 1;
  ASSERT_EQ_INT(
      bf_chat_turn_cancel(stSW.stOut.i64TurnID, stDirW.stOut.i64BotID, on_rc_cb, &stCancelW),
      DM_OK);
  wait_until_zero(&stCancelW.iPending);
  ASSERT_EQ_INT(stCancelW.iRc, DM_OK);

  /* BF-907b: system [STALL_GUARD] into dm_human prepends dm_human [CHANNEL ...] */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stDirW.stOut.i64DmConvID;
  stMIn.i64TargetBotID = stDirW.stOut.i64BotID;
  stMIn.pcSenderType = "system";
  stMIn.pcBodyText = "[STALL_GUARD] watchdog check";
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_EQ_INT(stSW.iRc, DM_OK);
  (void)snprintf(acExpectChan, sizeof(acExpectChan),
                 "[CHANNEL conv_id=%lld kind=dm_human reply_mode=human_facing]",
                 (long long)stDirW.stOut.i64DmConvID);
  ASSERT_TRUE(0 == strncmp(g_stHook.acLastDispatchPrompt, acExpectChan, strlen(acExpectChan)));
  ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "[STALL_GUARD]"));

  /* BF-883: fill 32 QUEUED msgs on online dm_human conv while turn is active */
  for (u32I = 0u; u32I < BF_CHAT_DEFAULT_QUEUE_MAX; u32I++)
  {
    (void)snprintf(acBody, sizeof(acBody), "bf883 queued #%u", (unsigned)(u32I + 1u));
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = stDirW.stOut.i64DmConvID;
    stMIn.pcBodyText = acBody;
    stMIn.eDeliveryMode = BF_DELIVERY_QUEUE;
    memset(&stSW, 0, sizeof(stSW));
    stSW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
    wait_until_zero(&stSW.iPending);
    ASSERT_EQ_INT(stSW.iRc, DM_OK);
    ASSERT_EQ_INT(stSW.stOut.eQueueState, BF_QSTATE_QUEUED);
  }
  /* Cancel active turn so bot is online+idle while 32 QUEUED messages sit in backlog */
  memset(&stCancelW, 0, sizeof(stCancelW));
  stCancelW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_cancel(g_stHook.i64LastDispatchTurnID, stDirW.stOut.i64BotID, on_rc_cb,
                                    &stCancelW),
                DM_OK);
  wait_until_zero(&stCancelW.iPending);
  ASSERT_EQ_INT(stCancelW.iRc, DM_OK);

  /* 33rd human queue send STILL returns BF_CHAT_E_QUEUE_FULL (-207012) */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stDirW.stOut.i64DmConvID;
  stMIn.pcBodyText = "human 33rd overflow";
  stMIn.eDeliveryMode = BF_DELIVERY_QUEUE;
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_EQ_INT(stSW.iRc, BF_CHAT_E_QUEUE_FULL);

  /* Online system wake at 32/32 MUST NOT return -207012: coalesces into unread & wakes drain */
  u32DispBefore = g_stHook.u32DispatchCbCount;
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stDirW.stOut.i64DmConvID;
  stMIn.i64TargetBotID = stDirW.stOut.i64BotID;
  stMIn.pcSenderType = "system";
  stMIn.pcBodyText = "[\xE5\xAE\x9A\xE6\x97\xB6\xE6\x97\xA5\xE7\xA8\x8B] bf883 online wake";
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
  wait_until_zero(&stSW.iPending);
  ASSERT_EQ_INT(stSW.iRc, DM_OK);
  ASSERT_EQ_INT(stSW.stOut.eQueueState, BF_QSTATE_SENT);
  ASSERT_TRUE(0 == strcmp(stSW.stOut.acActualDeliveryMode, "coalesced_unread"));
  db_fence_rounds(2u);
  ASSERT_TRUE(g_stHook.u32DispatchCbCount > u32DispBefore);

  /* Cancel drained turn cleanly */
  memset(&stCancelW, 0, sizeof(stCancelW));
  stCancelW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_cancel(g_stHook.i64LastDispatchTurnID, stDirW.stOut.i64BotID, on_rc_cb,
                                    &stCancelW),
                DM_OK);
  wait_until_zero(&stCancelW.iPending);
  ASSERT_EQ_INT(stCancelW.iRc, DM_OK);
  printf("  [PASS] test_bf883_bf907_sys_queue_coalesce_and_channel_hdr\n");
}

int main(void)
{
  char acDir[320];
  char acDbPath[384];
  bf_biz_chat_hooks_st stHooks;
  size_t uLeaked = 0u;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  make_temp_dir("chat", acDir, sizeof(acDir));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow_chat.db", acDir);

  memset(&g_stHook, 0, sizeof(g_stHook));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "local";
  stHooks.u32QueueMaxPerConv = BF_CHAT_DEFAULT_QUEUE_MAX;
  stHooks.pfIsDeviceOnline = hook_is_dev_online;
  stHooks.pfIsBotPaused = hook_is_bot_paused;
  stHooks.pfIsManagerBot = hook_is_mgr_bot;
  stHooks.pfPushEmit = hook_push_emit;
  stHooks.pfSyncChange = hook_sync_change;
  stHooks.pfListSkills = hook_list_skills;
  stHooks.pfOnDispatch = hook_on_dispatch;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_biz_chat_init(&stHooks), DM_OK);
  /* 幂等二次初始化迁移验证 */
  bf_biz_chat_fini();
  ASSERT_EQ_INT(bf_biz_chat_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  printf("[test_biz_chat] starting suite...\n");
  test_crud_and_turbo_mask();
  test_memory_4000_runes();
  test_dissolve_dedup_and_seq();
  test_100x_withdraw_vs_dispatch_race();
  test_merge_dedup_and_offline_no_autoswitch();
  test_adv_and_multibot_pingpong();
  test_redteam_regressions();
  test_precompact_postcompact_loop(acDir);
  test_p3_real_usability_rescue_pushes();
  test_bf277_session_find_recovery_and_handoff();
  test_bf265_bf266_ordered_pipe_and_merge();
  test_bf265_sync_dispatch_clears_follower_queue();

  /* P3-W1: 群聊 @mention 自动唤醒测试 */
  {
    bf_chat_bot_create_in_st stBIn;
    bot_create_wait_st stBW1, stBW2;
    bf_chat_conv_create_in_st stCIn;
    bf_chat_msg_send_in_st stMIn;
    int64 ai64Mem[2];
    id_wait_st stIdW;
    send_wait_st stSendW;
    uint32 u32DispBefore = g_stHook.u32DispatchCbCount;

    memset(&stBIn, 0, sizeof(stBIn));
    stBIn.i64ProjID = 1;
    stBIn.pcName = "MentionBotA";
    stBIn.pcVendor = "claude";
    memset(&stBW1, 0, sizeof(stBW1));
    stBW1.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW1), DM_OK);
    wait_until_zero(&stBW1.iPending);
    ASSERT_EQ_INT(stBW1.iRc, DM_OK);

    stBIn.pcName = "MentionBotB";
    memset(&stBW2, 0, sizeof(stBW2));
    stBW2.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW2), DM_OK);
    wait_until_zero(&stBW2.iPending);
    ASSERT_EQ_INT(stBW2.iRc, DM_OK);

    ai64Mem[0] = stBW1.stOut.i64BotID;
    ai64Mem[1] = stBW2.stOut.i64BotID;
    memset(&stCIn, 0, sizeof(stCIn));
    stCIn.i64ProjID = 1;
    stCIn.pcKind = "named_group";
    stCIn.pcTitle = "MentionWakeTest";
    stCIn.pi64MemberBotIDs = ai64Mem;
    stCIn.u32MemberCount = 2u;
    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stIdW), DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);

    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = stIdW.i64ID;
    stMIn.pcBodyText = "@MentionBotA please reply OK";
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSendW), DM_OK);
    wait_until_zero(&stSendW.iPending);
    ASSERT_EQ_INT(stSendW.iRc, DM_OK);
    ASSERT_TRUE(stSendW.stOut.i64TurnID > 0);
    ASSERT_TRUE(g_stHook.u32DispatchCbCount > u32DispBefore);
    printf("  [PASS] test_p3_wave1_group_mention_wakeup\n");
  }

  /* BF-372: 同 Bot 在 DM 忙碌时群聊入队 QUEUED -> DM
   * 回合结束/取消自动跨会话合并排空，且绝不误领他人群消息 */
  {
    bf_chat_bot_create_in_st stBIn;
    bot_create_wait_st stBotQA, stBotDev;
    bf_chat_conv_create_in_st stCIn;
    int64 ai64Mem[2];
    id_wait_st stGrpW, stOtherGrpW, stFinW;
    bf_chat_msg_send_in_st stMIn;
    send_wait_st stDmSend, stGrpQ1, stGrpQ2, stOtherQ, stDmAfterCancel;
    dispatch_wait_st stDispW;
    rc_wait_st stCancelW;
    msg_list_wait_st stHistW;
    uint32 u32SyncBefore = 0u;
    uint32 u32DispBefore = 0u;

    memset(&stBIn, 0, sizeof(stBIn));
    stBIn.i64ProjID = 1;
    stBIn.pcName = "BF372_QA";
    stBIn.pcVendor = "claude";
    memset(&stBotQA, 0, sizeof(stBotQA));
    stBotQA.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBotQA), DM_OK);
    wait_until_zero(&stBotQA.iPending);
    ASSERT_EQ_INT(stBotQA.iRc, DM_OK);

    stBIn.pcName = "BF372_Dev";
    memset(&stBotDev, 0, sizeof(stBotDev));
    stBotDev.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBotDev), DM_OK);
    wait_until_zero(&stBotDev.iPending);
    ASSERT_EQ_INT(stBotDev.iRc, DM_OK);

    ai64Mem[0] = stBotQA.stOut.i64BotID;
    ai64Mem[1] = stBotDev.stOut.i64BotID;
    memset(&stCIn, 0, sizeof(stCIn));
    stCIn.i64ProjID = 1;
    stCIn.pcKind = "named_group";
    stCIn.pcTitle = "BF372_OtherGroup_DevOnly";
    stCIn.pi64MemberBotIDs = ai64Mem;
    stCIn.u32MemberCount = 2u;
    memset(&stOtherGrpW, 0, sizeof(stOtherGrpW));
    stOtherGrpW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stOtherGrpW), DM_OK);
    wait_until_zero(&stOtherGrpW.iPending);
    ASSERT_EQ_INT(stOtherGrpW.iRc, DM_OK);

    stCIn.pcTitle = "BF372_Group_TargetQA";
    memset(&stGrpW, 0, sizeof(stGrpW));
    stGrpW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id_cb, &stGrpW), DM_OK);
    wait_until_zero(&stGrpW.iPending);
    ASSERT_EQ_INT(stGrpW.iRc, DM_OK);

    /* 1. 先在另一群聊放一条显式 @BF372_Dev 的 QUEUED 消息（ID 更早），验证 BF372_QA
     * 绝不抢领他人消息 */
    (void)snprintf(g_stHook.acOfflineDev, sizeof(g_stHook.acOfflineDev), "local");
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = stOtherGrpW.i64ID;
    stMIn.pcBodyText = "@BF372_Dev only for dev";
    memset(&stOtherQ, 0, sizeof(stOtherQ));
    stOtherQ.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stOtherQ), DM_OK);
    wait_until_zero(&stOtherQ.iPending);
    g_stHook.acOfflineDev[0] = '\0';
    ASSERT_EQ_INT(stOtherQ.iRc, DM_OK);
    ASSERT_EQ_INT(stOtherQ.stOut.eQueueState, BF_QSTATE_QUEUED);

    /* 2. BF372_QA 在 DM 单聊进入活跃执行态（BUSY） */
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = stBotQA.stOut.i64DmConvID;
    stMIn.pcBodyText = "DM active work";
    memset(&stDmSend, 0, sizeof(stDmSend));
    stDmSend.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stDmSend), DM_OK);
    wait_until_zero(&stDmSend.iPending);
    ASSERT_EQ_INT(stDmSend.iRc, DM_OK);
    ASSERT_EQ_INT(stDmSend.stOut.eQueueState, BF_QSTATE_DISPATCHED);
    ASSERT_TRUE(stDmSend.stOut.i64TurnID > 0);

    /* 3. DM 忙碌期间，群聊连发 2 条指向 BF372_QA 的消息 -> 全部进入 QUEUED */
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = stGrpW.i64ID;
    stMIn.pcBodyText = "@BF372_QA group queued 1";
    memset(&stGrpQ1, 0, sizeof(stGrpQ1));
    stGrpQ1.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stGrpQ1), DM_OK);
    wait_until_zero(&stGrpQ1.iPending);
    ASSERT_EQ_INT(stGrpQ1.iRc, DM_OK);
    ASSERT_EQ_INT(stGrpQ1.stOut.eQueueState, BF_QSTATE_QUEUED);

    stMIn.pcBodyText = "@BF372_QA group queued 2";
    memset(&stGrpQ2, 0, sizeof(stGrpQ2));
    stGrpQ2.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stGrpQ2), DM_OK);
    wait_until_zero(&stGrpQ2.iPending);
    ASSERT_EQ_INT(stGrpQ2.iRc, DM_OK);
    ASSERT_EQ_INT(stGrpQ2.stOut.eQueueState, BF_QSTATE_QUEUED);

    /* 4. BF-475: DM 回合正常 done -> bf_chat__turn_finish_done 自动跨会话合并排空群聊 2 条 QUEUED
     */
    u32SyncBefore = g_stHook.u32SyncMsgCount;
    u32DispBefore = g_stHook.u32DispatchCbCount;
    memset(&stFinW, 0, sizeof(stFinW));
    stFinW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_turn_finish(stDmSend.stOut.i64TurnID, stBotQA.stOut.i64DmConvID,
                                      stBotQA.stOut.i64BotID, "DM finished", "{}", "done", on_id_cb,
                                      &stFinW),
                  DM_OK);
    wait_until_zero(&stFinW.iPending);
    ASSERT_EQ_INT(stFinW.iRc, DM_OK);

    for (int iW = 0; (iW < 50) && (g_stHook.u32DispatchCbCount == u32DispBefore); iW++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
    ASSERT_EQ_INT(g_stHook.i64LastDispatchConvID, stGrpW.i64ID);
    ASSERT_EQ_INT(g_stHook.i64LastDispatchBotID, stBotQA.stOut.i64BotID);
    ASSERT_EQ_INT(g_stHook.u32LastDispatchFedCount, 2);
    ASSERT_TRUE(g_stHook.i64LastDispatchTurnID > 0);
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "group queued 1"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "group queued 2"));
    ASSERT_TRUE(g_stHook.u32SyncMsgCount >= u32SyncBefore + 2u);
    stDispW.i64TurnID = g_stHook.i64LastDispatchTurnID;

    /* 校验 stOtherGrpW 的 @BF372_Dev 消息仍保持 QUEUED 未被 BF372_QA 抢领 */
    memset(&stHistW, 0, sizeof(stHistW));
    stHistW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_history(stOtherGrpW.i64ID, 0, 10u, on_msg_list_cb, &stHistW), DM_OK);
    wait_until_zero(&stHistW.iPending);
    ASSERT_EQ_INT(stHistW.iRc, DM_OK);
    ASSERT_EQ_INT(stHistW.u32Count, 1);
    ASSERT_EQ_INT(stHistW.aeQState[0], BF_QSTATE_QUEUED);

    /* 5. BF-648 (TC-BF648-08): turn_cancel 自动排空跨会话队列，保留同会话 BF_DELIVERY_QUEUE
     *    暂不自动发，人工调 bf_chat_dispatch_single_msg 后精确发出（全链路 DB fence 确定性等待）
     */
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = stBotQA.stOut.i64DmConvID;
    stMIn.pcBodyText = "DM queued during group turn";
    memset(&stDmAfterCancel, 0, sizeof(stDmAfterCancel));
    stDmAfterCancel.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stDmAfterCancel), DM_OK);
    wait_until_zero(&stDmAfterCancel.iPending);
    ASSERT_EQ_INT(stDmAfterCancel.iRc, DM_OK);
    ASSERT_EQ_INT(stDmAfterCancel.stOut.eQueueState, BF_QSTATE_QUEUED);

    /* 5a. 取消群聊回合 -> 跨会话 DM 队列按 BF-648 规范自动排空 */
    u32DispBefore = g_stHook.u32DispatchCbCount;
    memset(&stCancelW, 0, sizeof(stCancelW));
    stCancelW.iPending = 1;
    ASSERT_EQ_INT(
        bf_chat_turn_cancel(stDispW.i64TurnID, stBotQA.stOut.i64BotID, on_rc_cb, &stCancelW),
        DM_OK);
    wait_until_zero(&stCancelW.iPending);
    ASSERT_EQ_INT(stCancelW.iRc, DM_OK);
    db_fence_rounds(2u);
    ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
    ASSERT_EQ_INT(g_stHook.i64LastDispatchConvID, stBotQA.stOut.i64DmConvID);
    ASSERT_EQ_INT(g_stHook.i64LastDispatchBotID, stBotQA.stOut.i64BotID);
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastDispatchPrompt, "DM queued during group turn"));

    /* 5b. 同会话 BF_DELIVERY_QUEUE 入队后取消当前 DM 回合 -> 保持 QUEUED 不自动发，
     *     人工调公开 API bf_chat_dispatch_single_msg 后精确发出 (+1) */
    {
      int64 i64DmTurnID = g_stHook.i64LastDispatchTurnID;
      send_wait_st stSameConvQ;

      ASSERT_TRUE(i64DmTurnID > 0);
      memset(&stMIn, 0, sizeof(stMIn));
      stMIn.i64ConvID = stBotQA.stOut.i64DmConvID;
      stMIn.pcBodyText = "DM same-conv queued before cancel";
      stMIn.eDeliveryMode = BF_DELIVERY_QUEUE;
      memset(&stSameConvQ, 0, sizeof(stSameConvQ));
      stSameConvQ.iPending = 1;
      ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSameConvQ), DM_OK);
      wait_until_zero(&stSameConvQ.iPending);
      ASSERT_EQ_INT(stSameConvQ.iRc, DM_OK);
      ASSERT_EQ_INT(stSameConvQ.stOut.eQueueState, BF_QSTATE_QUEUED);

      u32DispBefore = g_stHook.u32DispatchCbCount;
      memset(&stCancelW, 0, sizeof(stCancelW));
      stCancelW.iPending = 1;
      ASSERT_EQ_INT(bf_chat_turn_cancel(i64DmTurnID, stBotQA.stOut.i64BotID, on_rc_cb, &stCancelW),
                    DM_OK);
      wait_until_zero(&stCancelW.iPending);
      ASSERT_EQ_INT(stCancelW.iRc, DM_OK);
      db_fence_rounds(2u);
      ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore);

      ASSERT_EQ_INT(bf_chat_dispatch_single_msg(stBotQA.stOut.i64DmConvID, stBotQA.stOut.i64BotID,
                                                stSameConvQ.stOut.i64MsgID, NULL, NULL),
                    DM_OK);
      db_fence_rounds(2u);
      ASSERT_EQ_INT(g_stHook.u32DispatchCbCount, u32DispBefore + 1u);
      ASSERT_EQ_INT(g_stHook.i64LastDispatchConvID, stBotQA.stOut.i64DmConvID);
      ASSERT_EQ_INT(g_stHook.i64LastDispatchBotID, stBotQA.stOut.i64BotID);
      ASSERT_TRUE(NULL !=
                  strstr(g_stHook.acLastDispatchPrompt, "DM same-conv queued before cancel"));
    }
    printf("  [PASS] test_bf372_cross_conv_same_bot_queue_drain\n");
  }

  /* BF-364: 全部 7 类 chat 同步实体 digest JSON 合法性 + conv.member_bot_uids_json 合法性 */
  {
    bf364_chat_sync_ctx_st stSChk;

    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
    dm_set_init_phase(DM_FALSE);
    bf_chat__sync_register();

    memset(&stSChk, 0, sizeof(stSChk));
    stSChk.iPending = 1;
    ASSERT_EQ_INT(dm_db_submit(bf364_chat_sync_db_job, bf364_chat_sync_db_done, &stSChk), DM_OK);
    wait_until_zero(&stSChk.iPending);
    ASSERT_EQ_INT(stSChk.iRc, DM_OK);
    ASSERT_EQ_INT(stSChk.u32DigestsValidated, 7);
    ASSERT_TRUE(stSChk.u32ConvMembersParsed >= 2u);
    bf_svc_sync_fini();
    printf("  [PASS] test_bf364_chat_sync_digests_and_conv_members_json (members=%u)\n",
           (unsigned)stSChk.u32ConvMembersParsed);
  }

  test_bf385_thinking_persist_and_sync();
  test_mac_p0p1_closeout_chat_regressions();
  {
    /* BF-474: R2 history telemetry hydration (new/legacy/compacted) + R4 compact/clear + R8 cache
     */
    bf_chat_bot_create_in_st stBIn;
    bot_create_wait_st stBW;
    bf_chat_msg_send_in_st stMIn;
    send_wait_st stSW;
    id_wait_st stIdW;
    slash_wait_st stSlashW;
    bf_chat_usage_ev_st stUEv;
    bf_chat_metric_out_st stMOut;
    int64 i64Bot = 0;
    int64 i64Conv = 0;

    memset(&stBIn, 0, sizeof(stBIn));
    stBIn.i64ProjID = 4;
    stBIn.pcName = "BF474TelBot";
    stBIn.pcVendor = "agy";
    stBIn.pcModel = "gemini-4-neon-high";
    stBIn.pcPermMode = "default";
    memset(&stBW, 0, sizeof(stBW));
    stBW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create_cb, &stBW), DM_OK);
    wait_until_zero(&stBW.iPending);
    ASSERT_EQ_INT(stBW.iRc, DM_OK);
    i64Bot = stBW.stOut.i64BotID;
    i64Conv = stBW.stOut.i64DmConvID;

    /* R8: agy 分列式兜底缓存命中率绝不顶穿 1.0 */
    memset(&stUEv, 0, sizeof(stUEv));
    stUEv.i64ProjID = 4;
    stUEv.i64ConvID = i64Conv;
    stUEv.i64BotID = i64Bot;
    stUEv.pcVendor = "agy";
    stUEv.pcModel = "gemini-4-neon-high";
    stUEv.u64InTokens = 2175ULL;
    stUEv.u64CachedInputTokens = 16839ULL;
    ASSERT_EQ_INT(bf_chat_on_usage(&stUEv, &stMOut), DM_OK);
    ASSERT_EQ_INT(stMOut.u64ContextWindow, 1048576ULL);
    ASSERT_TRUE(fabs(stMOut.dCacheHitRate - (16839.0 / (2175.0 + 16839.0))) < 1e-4);

    /* R2: 落盘含 used_tokens 的轮次并经 bf_chat_msg_history_ex 恢复 */
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = i64Conv;
    stMIn.pcBodyText = "hello bf474";
    memset(&stSW, 0, sizeof(stSW));
    stSW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send_cb, &stSW), DM_OK);
    wait_until_zero(&stSW.iPending);
    ASSERT_EQ_INT(stSW.iRc, DM_OK);

    memset(&stIdW, 0, sizeof(stIdW));
    stIdW.iPending = 1;
    ASSERT_EQ_INT(
        bf_chat_turn_finish(stSW.stOut.i64TurnID, i64Conv, i64Bot, "reply 1",
                            "{\"used_tokens\":19014,\"context_window\":1048576,"
                            "\"context_source\":\"estimated\",\"ttft_ms\":320,\"output_tps\":88.50,"
                            "\"cache_hit_rate\":0.8856,\"elapsed_ms\":1200,\"input_tokens\":2175,"
                            "\"output_tokens\":39,\"cached_input_tokens\":16839}",
                            "done", on_id_cb, &stIdW),
        DM_OK);
    wait_until_zero(&stIdW.iPending);
    ASSERT_EQ_INT(stIdW.iRc, DM_OK);
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"used_tokens\":19014"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"context_window\":1048576"));

    /* R4: /compact handoff_fallback 推送归零 TOPIC_TURN_METRIC 并更新 history_ex 锚点 */
    memset(&stSlashW, 0, sizeof(stSlashW));
    stSlashW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_slash_exec(4, i64Conv, i64Bot, "compact", "", on_slash_cb, &stSlashW),
                  DM_OK);
    wait_until_zero(&stSlashW.iPending);
    ASSERT_EQ_INT(stSlashW.iRc, DM_OK);
    ASSERT_TRUE(stSlashW.stOut.bSessionReset);
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"used_tokens\":0"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"context_known\":true"));
    ASSERT_TRUE(NULL != strstr(g_stHook.acLastPushJson, "\"context_source\":\"compacted\""));
    printf("  [PASS] test_bf474_chat_telemetry_and_compact_reset\n");
  }

  test_bf475_steer_and_queue_safety();
  test_bf490_handoff_dual_table_and_guards(acDir);
  test_bf491_bf563_dm_human_and_collab_push();
  test_bf497_and_bf479_blocks_and_reply_ref();
  test_w1b_bf529_bf532_bf533_chat_core(acDir);
  test_w1_qa_rework_error_frame_and_handoff_circuit();
  test_w2b_chat_features();
  test_w3_bf543_bf544_steer_and_lifecycle_push();
  test_w4_bf549_bf552_bf554_chat_core();
  test_w5_bf563_legacy_dm_bot_archive(&stHooks);
  test_w6_bf570_and_bf571_core(&stHooks);
  test_w75_mode_b_watermark_and_qa_cold_blind();
  test_w81_bf591_defer_guard_and_handoff_reset_hook();
  test_w9_bf592_task_chain_and_storm_guards();
  test_bf600_nowake_noreply_and_blank_guard();
  test_bf610_utf8_and_chat_io();
  test_bf643_pingpong_ttl_and_sync_human_reset();
  test_bf883_bf907_sys_queue_coalesce_and_channel_hdr();

  bf_biz_chat_fini();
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
  printf("[test_biz_chat] ALL PASSED (dm_mem_leaked_bytes == 0)\n");
  return 0;
}
