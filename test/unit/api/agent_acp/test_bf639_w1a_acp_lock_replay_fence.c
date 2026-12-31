/**
 ******************************************************************************
 * @file    test_bf639_w1a_acp_lock_replay_fence.c
 * @brief   BF-639 / BF-638 W1-A ACP & Resume 专项 L1 单元测试：
 *          - TC-639-W1A-01: Exec 硬单轮锁 + M2 presence 拒跃迁（忙 bot 拒派发 BOT_BUSY，
 *                           0 重复 runner，0 篡改 M2 presence，runner 携带完整 UID）
 *          - TC-639-W1A-02: 单会话槽硬锁（bf_acp_acquire_slot 对活跃 bot/同 sessionId/
 *                           加载中 sessionId 硬返 DM_BUSY，保留 BF-644 soft_cap=7/max_live=10）
 *          - TC-639-W1A-03: 4 层 session/load 回放栅栏（真实子进程回放 50 帧 Turn-1 文本，
 *                           mux 加载槽优先 + 进程级 loading 守卫 + proto 严格 READY/active 门控，
 *                           pcReplyBuf 0 字节污染；usage_update 静默恢复水位）
 *          - TC-639-W1A-04: 对称远端 steer（按 turn_uid/bot_uid 忽略 origin_device_id）、
 *                           stream_heartbeat 携带 turn_uid、5380 ack-gated pfRemoteCancelAsync、
 *                           abort_reason（user_stop / preempt_human）落盘与终态推送
 ******************************************************************************
 */

#include <dm.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_common_util.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf639_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf639_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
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

static char g_acSelfExe[1024];

/* ========================================================================== */
/* 自举 Mock ACP 服务端（--mock-bf639）                                        */
/* ========================================================================== */

static int run_mock_bf639_server(void)
{
  char acLine[8192];
  uint32 u32SessSeq = 1u;

  setvbuf(stdout, NULL, _IONBF, 0);
  while (NULL != fgets(acLine, sizeof(acLine), stdin))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(acLine, strlen(acLine), 0u, &iErr);
    const dm_json_val_t *pstRoot = NULL;
    const char *pcMethod = NULL;
    uint64 u64ID = 0u;
    if (NULL == pstDoc)
    {
      continue;
    }
    pstRoot = dm_json_doc_root(pstDoc);
    pcMethod = dm_json_str(pstRoot, "/method", "");
    u64ID = dm_json_u64(pstRoot, "/id", 0u);
    if (0 == strcmp(pcMethod, "initialize"))
    {
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"protocolVersion\":1,"
             "\"agentCapabilities\":{\"loadSession\":true,\"promptCapabilities\":{\"image\":true},"
             "\"_meta\":{\"steering\":{\"supported\":true}}}}}\n",
             (unsigned long long)u64ID);
    }
    else if (0 == strcmp(pcMethod, "session/new"))
    {
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"sess_bf639_%u\"}}\n",
             (unsigned long long)u64ID, (unsigned)u32SessSeq++);
    }
    else if (0 == strcmp(pcMethod, "session/load"))
    {
      const char *pcSid = dm_json_str(pstRoot, "/params/sessionId", "sess_bf639_loaded");
      uint32 u32K = 0u;
      /* 真实重放 50 帧 Turn-1 历史文本 + 1 帧 usage_update 水位 */
      for (u32K = 0u; u32K < 50u; u32K++)
      {
        printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
               "\"sessionId\":\"%s\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
               "\"content\":{\"type\":\"text\",\"text\":\"TURN1_REPLAY_CHUNK_%u \"}}}}\n",
               pcSid, (unsigned)u32K);
      }
      printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
             "\"sessionId\":\"%s\",\"update\":{\"sessionUpdate\":\"usage_update\","
             "\"used\":12345,\"size\":200000}}}\n",
             pcSid);
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"%s\"}}\n",
             (unsigned long long)u64ID, pcSid);
    }
    else if (0 == strcmp(pcMethod, "session/prompt"))
    {
      const char *pcSid = dm_json_str(pstRoot, "/params/sessionId", "");
      const char *pcTxt = dm_json_str(pstRoot, "/params/prompt/0/text", "");
      if (NULL != strstr(pcTxt, "HOLD_OPEN"))
      {
        printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
               "\"sessionId\":\"%s\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
               "\"content\":{\"type\":\"text\",\"text\":\"ALIVE_CHUNK\"}}}}\n",
               pcSid);
        /* 故意不回 prompt result，保持活跃轮次供并发锁与 steer 校验 */
      }
      else
      {
        printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
               "\"sessionId\":\"%s\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
               "\"content\":{\"type\":\"text\",\"text\":\"REAL_POST_LOAD_REPLY\"}}}}\n",
               pcSid);
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"stopReason\":\"end_turn\"}}\n",
               (unsigned long long)u64ID);
      }
    }
    else if (0 == strcmp(pcMethod, "session/steer"))
    {
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"ok\":true}}\n",
             (unsigned long long)u64ID);
    }
    else if (0 == strcmp(pcMethod, "session/close"))
    {
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"ok\":true}}\n",
             (unsigned long long)u64ID);
    }
    dm_json_doc_free(pstDoc);
  }
  return 0;
}

/* ========================================================================== */
/* 测试录制夹具                                                                */
/* ========================================================================== */

typedef struct bf639_rec
{
  uint32 u32ReadyCnt;
  uint32 u32TextChunkCnt;
  uint32 u32RemoteFinishCnt;
  char acLastRemoteErrCode[64];
  char acLastRemoteStatus[32];
  uint32 u32PushHeartbeatCnt;
  char acLastHeartbeatJson[768];
  uint32 u32PushTerminalCnt;
  char acLastTerminalJson[768];
  uint32 u32TurnFinishCnt;
  char acLastFinishUsage[512];
  char acLastFinishStatus[32];
  bool_t bDeferTurnFinish;
  bf_chat_id_cb pfPendingTurnFinishDone;
  void *pvPendingTurnFinishUser;
  uint32 u32RemoteCancelAsyncCnt;
  char acCancelTurnUid[64];
  char acCancelBotUid[64];
  bf_cluster_rturn_cancel_cb pfPendingCancelDone;
  void *pvPendingCancelUser;
  uint32 u32RpcDoneCnt;
  int iLastRpcRc;
  char acLastRpcResp[256];
} bf639_rec_st;

static bf639_rec_st g_stRec;

static void run_loop_ms(uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf639_sleep_ms(3u);
  }
}

static int wait_ready(uint32 u32Want)
{
  int iW = 0;
  for (iW = 0; (iW < 150) && (g_stRec.u32ReadyCnt < u32Want); iW++)
  {
    run_loop_ms(30u);
  }
  return (g_stRec.u32ReadyCnt >= u32Want) ? 0 : -1;
}

static void on_acp_ready(dm_in uint32 u32SlotID, dm_in int iRc, dm_in const bf_acp_caps_st *pstCaps,
                         dm_in const char *pcNativeSessID, dm_io void *pvUser)
{
  (void)u32SlotID;
  (void)pstCaps;
  (void)pcNativeSessID;
  (void)pvUser;
  if (DM_OK == iRc)
  {
    g_stRec.u32ReadyCnt++;
  }
}

static void on_acp_update(dm_in const bf_acp_update_ev_st *pstEv, dm_io void *pvUser)
{
  (void)pvUser;
  if ((NULL != pstEv) && (BF_ACP_U_TEXT_CHUNK == pstEv->eKind))
  {
    g_stRec.u32TextChunkCnt++;
  }
}

static void on_remote_finish(dm_in const bf_cluster_rturn_finish_in_st *pstIn, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL == pstIn)
  {
    return;
  }
  g_stRec.u32RemoteFinishCnt++;
  bf_str_copy(g_stRec.acLastRemoteErrCode, sizeof(g_stRec.acLastRemoteErrCode),
              (NULL != pstIn->pcErrCode) ? pstIn->pcErrCode : "");
  bf_str_copy(g_stRec.acLastRemoteStatus, sizeof(g_stRec.acLastRemoteStatus),
              (NULL != pstIn->pcStatus) ? pstIn->pcStatus : "");
}

static int on_turn_finish(dm_in const bf_acp_turn_finish_req_st *pstReq, dm_in bf_chat_id_cb pfDone,
                          dm_io void *pvDoneUser, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL != pstReq)
  {
    g_stRec.u32TurnFinishCnt++;
    bf_str_copy(g_stRec.acLastFinishUsage, sizeof(g_stRec.acLastFinishUsage),
                (NULL != pstReq->pcUsageJson) ? pstReq->pcUsageJson : "");
    bf_str_copy(g_stRec.acLastFinishStatus, sizeof(g_stRec.acLastFinishStatus),
                (NULL != pstReq->pcStatus) ? pstReq->pcStatus : "");
  }
  if (DM_TRUE == g_stRec.bDeferTurnFinish)
  {
    g_stRec.pfPendingTurnFinishDone = pfDone;
    g_stRec.pvPendingTurnFinishUser = pvDoneUser;
    return DM_OK;
  }
  if (NULL != pfDone)
  {
    pfDone(DM_OK, 0, "", pvDoneUser);
  }
  return DM_OK;
}

static int on_remote_cancel_async(dm_in const char *pcTurnUID, dm_in int64 i64TurnID,
                                  dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                  dm_in bf_cluster_rturn_cancel_cb pfDone, dm_io void *pvDoneUser,
                                  dm_io void *pvUser)
{
  (void)i64TurnID;
  (void)i64BotID;
  (void)pvUser;
  g_stRec.u32RemoteCancelAsyncCnt++;
  bf_str_copy(g_stRec.acCancelTurnUid, sizeof(g_stRec.acCancelTurnUid),
              (NULL != pcTurnUID) ? pcTurnUID : "");
  bf_str_copy(g_stRec.acCancelBotUid, sizeof(g_stRec.acCancelBotUid),
              (NULL != pcBotUID) ? pcBotUID : "");
  g_stRec.pfPendingCancelDone = pfDone;
  g_stRec.pvPendingCancelUser = pvDoneUser;
  return DM_OK;
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                        dm_io void *pvUser)
{
  (void)uRespLen;
  (void)pvUser;
  g_stRec.u32RpcDoneCnt++;
  g_stRec.iLastRpcRc = iRc;
  bf_str_copy(g_stRec.acLastRpcResp, sizeof(g_stRec.acLastRpcResp),
              (NULL != pcRespJson) ? pcRespJson : "");
}

static int on_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                        dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  char acBuf[1024];
  size_t uCopy = (u32Len < (sizeof(acBuf) - 1u)) ? (size_t)u32Len : (sizeof(acBuf) - 1u);

  (void)u64ConnID;
  (void)pvUser;
  if ((BF_TOPIC_TURN_STREAM != u16TopicID) || (NULL == pvJson) || (0u == u32Len))
  {
    return DM_OK;
  }
  memcpy(acBuf, pvJson, uCopy);
  acBuf[uCopy] = '\0';
  if ((NULL != strstr(acBuf, "\"event\":\"turn_snapshot\"")) &&
      (NULL != strstr(acBuf, "\"reason\":\"heartbeat\"")))
  {
    g_stRec.u32PushHeartbeatCnt++;
    bf_str_copy(g_stRec.acLastHeartbeatJson, sizeof(g_stRec.acLastHeartbeatJson), acBuf);
  }
  else if ((NULL != strstr(acBuf, "\"event\":\"turn_snapshot\"")) &&
           (NULL != strstr(acBuf, "\"reason\":\"terminal\"")) &&
           ((NULL != strstr(acBuf, "\"phase\":\"cancelled\"")) ||
            (NULL != strstr(acBuf, "\"phase\":\"error\""))))
  {
    g_stRec.u32PushTerminalCnt++;
    bf_str_copy(g_stRec.acLastTerminalJson, sizeof(g_stRec.acLastTerminalJson), acBuf);
  }
  return DM_OK;
}

static int create_mock_bin_dir(char *pcBinDir, size_t uCap, char *pcWorkDir, size_t uWorkCap)
{
  char acTmp[512];
  size_t uTmpLen = sizeof(acTmp);
  char acScript[1024];
  dm_fs_st stFs;
  FILE *pf = NULL;

  memset(acTmp, 0, sizeof(acTmp));
  if (0 != dm_os_tmpdir(acTmp, &uTmpLen))
  {
    bf_str_copy(acTmp, sizeof(acTmp), "/tmp");
  }
  (void)snprintf(pcWorkDir, uWorkCap, "%s/bf639_w1a_%llu", acTmp,
                 (unsigned long long)bf_now_utc_ms());
  (void)snprintf(pcBinDir, uCap, "%s/bin", pcWorkDir);
  if ((DM_OK != dm_fs_mkdir_p(pcWorkDir, 0755)) || (DM_OK != dm_fs_mkdir_p(pcBinDir, 0755)))
  {
    return -1;
  }
  (void)snprintf(acScript, sizeof(acScript), "%s/agy", pcBinDir);
  pf = fopen(acScript, "wb");
  if (NULL == pf)
  {
    return -1;
  }
  (void)fprintf(pf, "#!/bin/sh\nexec \"%s\" --mock-bf639 \"$@\"\n", g_acSelfExe);
  fclose(pf);
  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_chmod(NULL, &stFs, acScript, 0755, NULL);
  dm_fs_req_cleanup(&stFs);
  return 0;
}

static int tc_639_w1a_01_exec_hard_lock_and_presence_guard(void)
{
  bf_acp_remote_turn_req_st stReq1;
  bf_acp_remote_turn_req_st stReq2;
  bf_push_presence_st stPres;
  int64 ai64Turns[8];
  uint32 u32Cnt = 0u;

  memset(&g_stRec, 0, sizeof(g_stRec));

  /* 1. 手工挂入活跃 runner 101（模拟正在执行远程 turn=501），校验 runner UID 与 M2 presence */
  memset(&stReq1, 0, sizeof(stReq1));
  stReq1.stDisp.i64TurnID = 501;
  stReq1.stDisp.i64ConvID = 1001;
  stReq1.stDisp.i64BotID = 101;
  bf_str_copy(stReq1.stDisp.acTurnUID, sizeof(stReq1.stDisp.acTurnUID), "t_uid_501");
  bf_str_copy(stReq1.stDisp.acBotUID, sizeof(stReq1.stDisp.acBotUID), "bot_uid_101");
  bf_str_copy(stReq1.stDisp.acConvUID, sizeof(stReq1.stDisp.acConvUID), "conv_uid_1001");
  bf_str_copy(stReq1.stDisp.acExecDeviceID, sizeof(stReq1.stDisp.acExecDeviceID), "dev_exec_a");
  bf_str_copy(stReq1.acOriginDeviceID, sizeof(stReq1.acOriginDeviceID), "dev_origin_a");
  stReq1.i64OriginTurnID = 501;
  stReq1.i64OriginConvID = 1001;
  stReq1.i64OriginBotID = 101;

  /* 直接占位 runner[0] + M2 presence STARTING 态（避免触发无 DB 的异步 bot_get） */
  memset(&g_astAcpRunners[0], 0, sizeof(g_astAcpRunners[0]));
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].u64RunSeq = 1u;
  g_astAcpRunners[0].i64TurnID = 501;
  g_astAcpRunners[0].i64ConvID = 1001;
  g_astAcpRunners[0].i64BotID = 101;
  bf_str_copy(g_astAcpRunners[0].acTurnUID, sizeof(g_astAcpRunners[0].acTurnUID), "t_uid_501");
  bf_str_copy(g_astAcpRunners[0].acBotUID, sizeof(g_astAcpRunners[0].acBotUID), "bot_uid_101");
  bf_str_copy(g_astAcpRunners[0].acConvUID, sizeof(g_astAcpRunners[0].acConvUID), "conv_uid_1001");
  bf_str_copy(g_astAcpRunners[0].acDeviceID, sizeof(g_astAcpRunners[0].acDeviceID), "dev_exec_a");
  bf_acp__presence_set(101, 1001, 501, "dev_exec_a", BF_BOT_ST_STARTING);

  ASSERT_EQ(push_presence_get(101, &stPres), DM_OK);
  ASSERT_EQ(stPres.eState, BF_BOT_ST_STARTING);
  ASSERT_STR_EQ(stPres.acBotUID, "bot_uid_101");
  ASSERT_STR_EQ(stPres.acActiveTurnUID, "t_uid_501");
  ASSERT_STR_EQ(stPres.acActiveConvUID, "conv_uid_1001");

  /* 2. 同 bot 撞发第二轮 turn=502 -> 必硬拒 BOT_BUSY，0 新 runner，M2 presence 保持 501 */
  stReq2 = stReq1;
  stReq2.stDisp.i64TurnID = 502;
  stReq2.i64OriginTurnID = 502;
  bf_str_copy(stReq2.stDisp.acTurnUID, sizeof(stReq2.stDisp.acTurnUID), "t_uid_502");
  bf_acp_on_remote_turn_exec(&stReq2);

  ASSERT_EQ(g_stRec.u32RemoteFinishCnt, 1u);
  ASSERT_STR_EQ(g_stRec.acLastRemoteErrCode, "BOT_BUSY");
  u32Cnt = bf_acp_list_active_turns(ai64Turns, 8u, NULL);
  ASSERT_EQ(u32Cnt, 1u);
  ASSERT_EQ(ai64Turns[0], 501);
  ASSERT_EQ(push_presence_get(101, &stPres), DM_OK);
  ASSERT_STR_EQ(stPres.acActiveTurnUID, "t_uid_501");

  /* 2b. P0-2: 本地派发撞上活跃 runner(501) -> 同步恢复 mailbox 到 501 且零污染 M2 presence */
  {
    int64 i64MbTurn = 0;
    bf_chat_mailbox_mark_active(101, "bot_uid_101", 503, "t_uid_503", 1001, "dev_exec_a");
    stReq2.stDisp.i64TurnID = 503;
    bf_str_copy(stReq2.stDisp.acTurnUID, sizeof(stReq2.stDisp.acTurnUID), "t_uid_503");
    bf_acp_on_chat_dispatch(&stReq2.stDisp, NULL);
    ASSERT_EQ(g_stRec.u32RemoteFinishCnt, 1u);
    ASSERT_TRUE(DM_TRUE == bf_chat_mailbox_is_bot_busy(101, &i64MbTurn, NULL));
    ASSERT_EQ(i64MbTurn, 501);
    ASSERT_EQ(push_presence_get(101, &stPres), DM_OK);
    ASSERT_EQ(stPres.eState, BF_BOT_ST_STARTING);
    ASSERT_STR_EQ(stPres.acActiveTurnUID, "t_uid_501");
    bf_chat_mailbox_mark_idle(101, 0);
  }

  /* 3. M2 presence 处于 TOOL_CALLING（无本地 runner）时拒跃迁 STARTING -> 硬拒 BOT_BUSY */
  bf_acp__runner_clear(&g_astAcpRunners[0]);
  {
    bf_push_presence_set_st stBusy;
    memset(&stBusy, 0, sizeof(stBusy));
    stBusy.i64BotID = 102;
    stBusy.eState = BF_BOT_ST_STARTING;
    stBusy.i64ActiveTurnID = 601;
    stBusy.i64ActiveConvID = 1002;
    ASSERT_EQ(push_presence_set(&stBusy), DM_OK);
    stBusy.eState = BF_BOT_ST_TOOL_CALLING;
    ASSERT_EQ(push_presence_set(&stBusy), DM_OK);
  }
  stReq2.stDisp.i64BotID = 102;
  stReq2.stDisp.i64TurnID = 602;
  stReq2.stDisp.i64ConvID = 1002;
  stReq2.i64OriginTurnID = 602;
  stReq2.i64OriginBotID = 102;
  bf_str_copy(stReq2.stDisp.acBotUID, sizeof(stReq2.stDisp.acBotUID), "bot_uid_102");
  bf_str_copy(stReq2.stDisp.acTurnUID, sizeof(stReq2.stDisp.acTurnUID), "t_uid_602");
  bf_acp_on_remote_turn_exec(&stReq2);

  ASSERT_EQ(g_stRec.u32RemoteFinishCnt, 2u);
  ASSERT_STR_EQ(g_stRec.acLastRemoteErrCode, "BOT_BUSY");
  ASSERT_EQ(bf_acp_list_active_turns(ai64Turns, 8u, NULL), 0u);
  bf_acp__presence_set(101, 0, 0, "", BF_BOT_ST_IDLE);
  bf_acp__presence_set(102, 0, 0, "", BF_BOT_ST_IDLE);
  printf("  [PASS] TC-639-W1A-01: exec hard single-turn lock + M2 presence guard + runner UIDs\n");
  return 0;
}

static int tc_639_w1a_02_03_slot_lock_and_4layer_replay_fence(const char *pcWorkDir)
{
  bf_acp_spawn_req_st stReq;
  bf_acp_prompt_req_st stPrompt;
  bf_acp_slot_view_st stV1;
  bf_acp_pool_cfg_st stCfg;
  bf_acp_slot_st *pstS1 = NULL;
  bf_acp_slot_st *pstSLoad = NULL;
  bf_acp_update_ev_st stEv;
  uint32 u32S1 = 0u;
  uint32 u32Dup = 0u;
  uint32 u32LoadSlot = 0u;
  char acNativeSess[128];

  memset(&g_stRec, 0, sizeof(g_stRec));

  /* 校验 BF-644 默认池参数不被破坏 */
  ASSERT_EQ(bf_acp_pool_config_get(&stCfg), DM_OK);
  ASSERT_EQ(stCfg.u32SoftMuxCap, 7u);
  ASSERT_EQ(stCfg.u32MaxLiveProcs, 10u);

  /* 1. 申请 slot1（bot=201）并等待 READY */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcPermMode = "default";
  stReq.pcEnvFp = "fp_bf639";
  stReq.pcCwd = pcWorkDir;
  stReq.i64ProjID = 1;
  stReq.i64BotID = 201;
  stReq.i64ConvID = 2001;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32S1), DM_OK);
  ASSERT_EQ(wait_ready(1u), 0);
  ASSERT_EQ(bf_acp_slot_get(u32S1, &stV1), DM_OK);
  ASSERT_EQ(stV1.eState, BF_ACP_ST_READY);
  bf_str_copy(acNativeSess, sizeof(acNativeSess), stV1.acNativeSessID);
  ASSERT_TRUE('\0' != acNativeSess[0]);

  /* 2. 发 HOLD_OPEN prompt 使 slot1 进入 u32ActiveTurns==1 活跃态 */
  memset(&stPrompt, 0, sizeof(stPrompt));
  stPrompt.u32SlotID = u32S1;
  stPrompt.i64ProjID = 1;
  stPrompt.i64BotID = 201;
  stPrompt.i64ConvID = 2001;
  stPrompt.i64TurnID = 701;
  stPrompt.pcText = "HOLD_OPEN";
  ASSERT_EQ(bf_acp_send_prompt(&stPrompt, NULL), DM_OK);
  run_loop_ms(80u);
  ASSERT_EQ(bf_acp_slot_get(u32S1, &stV1), DM_OK);
  ASSERT_EQ(stV1.u32ActiveTurns, 1u);

  /* 3. 单会话槽硬锁：同 bot=201 申请（无论是否传 sessionId 或换 permMode）必硬返 DM_BUSY */
  stReq.pcResumeSessID = acNativeSess;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Dup), DM_BUSY);
  stReq.pcResumeSessID = NULL;
  stReq.pcPermMode = "turbo";
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Dup), DM_BUSY);

  /* 4. 不同 bot=202 复用同一个活跃 sessionId -> 必硬返 DM_BUSY */
  stReq.pcPermMode = "default";
  stReq.i64BotID = 202;
  stReq.pcResumeSessID = acNativeSess;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Dup), DM_BUSY);
  printf("  [PASS] TC-639-W1A-02: acquire_slot single-bot & single-session hard DM_BUSY lock\n");

  /* 5. 4 层 session/load 回放栅栏：
   *    (a) 在同进程制造加载槽 bSessionLoading=TRUE（验证 Layer 2+3 即使强行投递也不污染 slot1） */
  pstS1 = bf_acp__slot_by_id(u32S1);
  ASSERT_TRUE(NULL != pstS1);
  memset(&g_astAcpRunners[0], 0, sizeof(g_astAcpRunners[0]));
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].u64RunSeq = 99u;
  g_astAcpRunners[0].u32SlotID = u32S1;
  g_astAcpRunners[0].i64BotID = 201;
  g_astAcpRunners[0].i64ConvID = 2001;
  g_astAcpRunners[0].i64TurnID = 701;
  g_astAcpRunners[0].bPromptSent = DM_TRUE;

  pstSLoad = &g_stAcpMgr.astSlots[BF_ACP_SLOT_MAX - 1u];
  memset(pstSLoad, 0, sizeof(*pstSLoad));
  pstSLoad->bUsed = DM_TRUE;
  pstSLoad->u32SlotID = BF_ACP_SLOT_MAX;
  pstSLoad->u32ProcID = pstS1->u32ProcID;
  pstSLoad->u32ProcGen = pstS1->u32ProcGen;
  pstSLoad->eState = BF_ACP_ST_HANDSHAKING;
  pstSLoad->bSessionLoading = DM_TRUE;
  bf_str_copy(pstSLoad->acWantedResumeSessID, sizeof(pstSLoad->acWantedResumeSessID), acNativeSess);

  /* 连灌 50 帧回放文本 -> 100% 拦截，pcReplyBuf 保持 0 字节 */
  {
    uint32 u32K = 0u;
    char acFrame[512];
    uint32 u32ChunksBefore = g_stRec.u32TextChunkCnt;
    for (u32K = 0u; u32K < 50u; u32K++)
    {
      (void)snprintf(acFrame, sizeof(acFrame),
                     "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                     "\"sessionId\":\"%s\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
                     "\"content\":{\"type\":\"text\",\"text\":\"REPLAY_CORRUPT_%u\"}}}}",
                     acNativeSess, (unsigned)u32K);
      memset(&stEv, 0, sizeof(stEv));
      ASSERT_EQ(bf_acp_decode_update_line(u32S1, acFrame, strlen(acFrame), &stEv), DM_OK);
      ASSERT_EQ(stEv.eKind, BF_ACP_U_UNKNOWN);
    }
    ASSERT_EQ(g_stRec.u32TextChunkCnt, u32ChunksBefore);
    ASSERT_EQ(g_astAcpRunners[0].uReplyLen, 0u);
    ASSERT_TRUE(NULL == g_astAcpRunners[0].pcReplyBuf);
  }
  memset(pstSLoad, 0, sizeof(*pstSLoad));
  bf_acp__runner_clear(&g_astAcpRunners[0]);

  /*    (b) 真实子进程 session/load 完整链路：50 帧历史回放全丢弃 + usage_update 静默恢复 */
  ASSERT_EQ(bf_acp_stop_slot(u32S1), DM_OK);
  run_loop_ms(60u);
  g_stRec.u32TextChunkCnt = 0u;
  stReq.i64BotID = 203;
  stReq.i64ConvID = 2003;
  stReq.pcResumeSessID = "sess_real_load_50";
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32LoadSlot), DM_OK);
  ASSERT_EQ(wait_ready(2u), 0);
  run_loop_ms(60u);
  ASSERT_EQ(g_stRec.u32TextChunkCnt, 0u);
  pstSLoad = bf_acp__slot_by_id(u32LoadSlot);
  ASSERT_TRUE(NULL != pstSLoad);
  ASSERT_EQ(pstSLoad->bSessionLoading, DM_FALSE);
  ASSERT_EQ(pstSLoad->bSessionLoaded, DM_TRUE);
  ASSERT_EQ(pstSLoad->u64LastUsedTokens, 12345u);
  ASSERT_EQ(pstSLoad->u64LastContextWindow, 200000u);

  /*    (c) READY 但空闲(active=0, turn=0) 槽收到迟到文本块 -> 必须丢弃 */
  {
    const char *pcLate =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
        "\"sessionId\":\"sess_real_load_50\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
        "\"content\":{\"type\":\"text\",\"text\":\"LATE_IDLE_CHUNK\"}}}}";
    memset(&stEv, 0, sizeof(stEv));
    ASSERT_EQ(bf_acp_decode_update_line(u32LoadSlot, pcLate, strlen(pcLate), &stEv), DM_OK);
    ASSERT_EQ(stEv.eKind, BF_ACP_U_UNKNOWN);
  }
  ASSERT_EQ(bf_acp_stop_slot(u32LoadSlot), DM_OK);
  printf("  [PASS] TC-639-W1A-03: 4-layer session/load replay fence (50/50 dropped + usage ok)\n");
  return 0;
}

static int tc_639_w1a_04_sym_steer_heartbeat_uid_cancel_async_abort_reason(const char *pcWorkDir)
{
  bf_acp_spawn_req_st stReq;
  bf_acp_prompt_req_st stPrompt;
  bf_acp_slot_st *pstSlot = NULL;
  uint32 u32S = 0u;
  const char *pcCancelReq = "{\"turn_uid\":\"turn_rem_501\",\"bot_uid\":\"bot_rem_501\"}";

  memset(&g_stRec, 0, sizeof(g_stRec));

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcPermMode = "default";
  stReq.pcEnvFp = "fp_bf639";
  stReq.pcCwd = pcWorkDir;
  stReq.i64ProjID = 1;
  stReq.i64BotID = 301;
  stReq.i64ConvID = 3001;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32S), DM_OK);
  ASSERT_EQ(wait_ready(1u), 0);

  memset(&stPrompt, 0, sizeof(stPrompt));
  stPrompt.u32SlotID = u32S;
  stPrompt.i64ProjID = 1;
  stPrompt.i64BotID = 301;
  stPrompt.i64ConvID = 3001;
  stPrompt.i64TurnID = 801;
  stPrompt.pcText = "HOLD_OPEN";
  ASSERT_EQ(bf_acp_send_prompt(&stPrompt, NULL), DM_OK);
  run_loop_ms(60u);

  /* 挂入本地 Primary runner（acOriginDeviceID=""）并验证：
   * 1) 对称远端 steer 按 turn_uid 与 bot_uid 均成功，不受 origin_device_id 限制 */
  memset(&g_astAcpRunners[0], 0, sizeof(g_astAcpRunners[0]));
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].u64RunSeq = 301u;
  g_astAcpRunners[0].u32SlotID = u32S;
  g_astAcpRunners[0].i64ProjID = 1;
  g_astAcpRunners[0].i64BotID = 301;
  g_astAcpRunners[0].i64ConvID = 3001;
  g_astAcpRunners[0].i64TurnID = 801;
  g_astAcpRunners[0].i64StartedAtMs = bf_now_utc_ms();
  g_astAcpRunners[0].u64LastProgressMonoMs = (uint64)bf_now_mono_ms();
  g_astAcpRunners[0].bPromptSent = DM_TRUE;
  bf_str_copy(g_astAcpRunners[0].acCurPhase, sizeof(g_astAcpRunners[0].acCurPhase), "streaming");
  bf_str_copy(g_astAcpRunners[0].acTurnUID, sizeof(g_astAcpRunners[0].acTurnUID), "turn_sym_401");
  bf_str_copy(g_astAcpRunners[0].acBotUID, sizeof(g_astAcpRunners[0].acBotUID), "bot_sym_401");
  bf_str_copy(g_astAcpRunners[0].acConvUID, sizeof(g_astAcpRunners[0].acConvUID), "conv_sym_401");

  ASSERT_EQ(bf_acp_steer_remote_turn("dev_some_follower", "turn_sym_401", 0, "", "steer_by_tuid",
                                     "[]", NULL),
            DM_OK);
  ASSERT_EQ(bf_acp_steer_remote_turn("", "", 0, "bot_sym_401", "steer_by_buid", "[]", NULL), DM_OK);

  /* 2) stream_heartbeat 携带 turn_uid & bot_uid（BF-643-N2/N6） */
  bf_acp__presence_keepalive_tick();
  ASSERT_TRUE(g_stRec.u32PushHeartbeatCnt >= 1u);
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastHeartbeatJson, "\"turn_uid\":\"turn_sym_401\""));
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastHeartbeatJson, "\"bot_uid\":\"bot_sym_401\""));

  /* 3) 5380 turn.cancel 远端走 ack-gated pfRemoteCancelAsync，未 ACK 前不回调 RPC done */
  ASSERT_EQ(bf_acp_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_AGENT_TURN_CANCEL, pcCancelReq,
                                strlen(pcCancelReq), on_rpc_done, NULL, NULL),
            DM_OK);
  ASSERT_EQ(g_stRec.u32RemoteCancelAsyncCnt, 1u);
  ASSERT_STR_EQ(g_stRec.acCancelTurnUid, "turn_rem_501");
  ASSERT_STR_EQ(g_stRec.acCancelBotUid, "bot_rem_501");
  ASSERT_EQ(g_stRec.u32RpcDoneCnt, 0u);
  ASSERT_TRUE(NULL != g_stRec.pfPendingCancelDone);
  g_stRec.pfPendingCancelDone(DM_OK, g_stRec.pvPendingCancelUser);
  ASSERT_EQ(g_stRec.u32RpcDoneCnt, 1u);
  ASSERT_EQ(g_stRec.iLastRpcRc, DM_OK);

  /* 4) abort_reason 持久化（preempt_human / user_stop） */
  pstSlot = bf_acp__slot_by_id(u32S);
  ASSERT_TRUE(NULL != pstSlot);
  pstSlot->bLastCancelWasPreempt = DM_TRUE;
  bf_acp__runner_finish_ex(&g_astAcpRunners[0], DM_FALSE, DM_TRUE, NULL, "{}");
  ASSERT_EQ(g_stRec.u32TurnFinishCnt, 1u);
  ASSERT_STR_EQ(g_stRec.acLastFinishStatus, "aborted");
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastFinishUsage, "\"abort_reason\":\"preempt_human\""));

  bf_acp__emit_terminal_ev(3001, 301, 801, 0, 0, "cancelled", 10, "", "");
  ASSERT_TRUE(g_stRec.u32PushTerminalCnt >= 1u);
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastTerminalJson, "\"abort_reason\":\"user_stop\""));

  ASSERT_EQ(bf_acp_stop_slot(u32S), DM_OK);
  printf("  [PASS] TC-639-W1A-04: sym steer, heartbeat turn_uid, ack-gated 5380, abort_reason\n");
  return 0;
}

static int tc_639_w1a_05_r1_rework_cancel_err_and_terminal_uids(void)
{
  static const char pcCancelWithTurn[] =
      "{\"turn_id\":901,\"bot_id\":301,\"turn_uid\":\"turn_rem_err\",\"bot_uid\":\"bot_rem_err\"}";

  memset(&g_stRec, 0, sizeof(g_stRec));

  /* P1-1: 5380 remote cancel error/timeout MUST NOT fall through to DB cancel or return ok:true */
  ASSERT_EQ(bf_acp_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_AGENT_TURN_CANCEL, pcCancelWithTurn,
                                strlen(pcCancelWithTurn), on_rpc_done, NULL, NULL),
            DM_OK);
  ASSERT_EQ(g_stRec.u32RemoteCancelAsyncCnt, 1u);
  ASSERT_TRUE(NULL != g_stRec.pfPendingCancelDone);
  g_stRec.pfPendingCancelDone(DM_TIMEOUT, g_stRec.pvPendingCancelUser);
  ASSERT_EQ(g_stRec.u32RpcDoneCnt, 1u);
  ASSERT_EQ(g_stRec.iLastRpcRc, DM_TIMEOUT);
  ASSERT_TRUE(NULL == strstr(g_stRec.acLastRpcResp, "\"ok\":true"));

  /* P1-2a: async bf_acp__on_turn_finish_done after runner_clear + concurrent T2 on same bot */
  memset(&g_astAcpRunners[0], 0, sizeof(g_astAcpRunners[0]));
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].u64RunSeq = 501u;
  g_astAcpRunners[0].i64BotID = 301;
  g_astAcpRunners[0].i64ConvID = 3001;
  g_astAcpRunners[0].i64TurnID = 901;
  g_astAcpRunners[0].i64StartedAtMs = bf_now_utc_ms();
  bf_str_copy(g_astAcpRunners[0].acTurnUID, sizeof(g_astAcpRunners[0].acTurnUID), "turn_t1_uid");
  bf_str_copy(g_astAcpRunners[0].acBotUID, sizeof(g_astAcpRunners[0].acBotUID), "bot_t1_uid");
  bf_str_copy(g_astAcpRunners[0].acConvUID, sizeof(g_astAcpRunners[0].acConvUID), "conv_t1_uid");
  g_stRec.bDeferTurnFinish = DM_TRUE;
  bf_acp__runner_finish_ex(&g_astAcpRunners[0], DM_TRUE, DM_FALSE, "TURN_SILENCE_TIMEOUT: silent",
                           "{}");
  ASSERT_EQ(g_astAcpRunners[0].bUsed, DM_FALSE);
  ASSERT_TRUE(NULL != g_stRec.pfPendingTurnFinishDone);

  /* Start T2 for SAME bot_id=301 BEFORE T1 finish callback fires */
  memset(&g_astAcpRunners[1], 0, sizeof(g_astAcpRunners[1]));
  g_astAcpRunners[1].bUsed = DM_TRUE;
  g_astAcpRunners[1].u64RunSeq = 502u;
  g_astAcpRunners[1].i64BotID = 301;
  g_astAcpRunners[1].i64ConvID = 3001;
  g_astAcpRunners[1].i64TurnID = 902;
  bf_str_copy(g_astAcpRunners[1].acTurnUID, sizeof(g_astAcpRunners[1].acTurnUID), "turn_t2_uid");
  bf_str_copy(g_astAcpRunners[1].acBotUID, sizeof(g_astAcpRunners[1].acBotUID), "bot_t1_uid");
  bf_str_copy(g_astAcpRunners[1].acConvUID, sizeof(g_astAcpRunners[1].acConvUID), "conv_t1_uid");

  g_stRec.u32PushTerminalCnt = 0u;
  g_stRec.acLastTerminalJson[0] = '\0';
  g_stRec.pfPendingTurnFinishDone(DM_OK, 0, "", g_stRec.pvPendingTurnFinishUser);
  g_stRec.bDeferTurnFinish = DM_FALSE;
  ASSERT_TRUE(g_stRec.u32PushTerminalCnt >= 1u);
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastTerminalJson, "\"turn_uid\":\"turn_t1_uid\""));
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastTerminalJson, "\"bot_uid\":\"bot_t1_uid\""));
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastTerminalJson, "\"conv_uid\":\"conv_t1_uid\""));
  ASSERT_TRUE(NULL == strstr(g_stRec.acLastTerminalJson, "turn_t2_uid"));

  /* P1-2b: direct bf_acp__emit_terminal_ev for old turn 901 MUST NOT steal T2's turn_uid */
  g_stRec.acLastTerminalJson[0] = '\0';
  bf_acp__emit_terminal_ev(3001, 301, 901, 0, 0, "error", 5, "TURN_SILENCE_TIMEOUT", "stale");
  ASSERT_TRUE(NULL == strstr(g_stRec.acLastTerminalJson, "turn_t2_uid"));
  bf_acp__runner_clear(&g_astAcpRunners[1]);

  /* P1-2c: empty-partial cancel path emits snapshotted UIDs after runner_clear */
  memset(&g_astAcpRunners[2], 0, sizeof(g_astAcpRunners[2]));
  g_astAcpRunners[2].bUsed = DM_TRUE;
  g_astAcpRunners[2].u64RunSeq = 503u;
  g_astAcpRunners[2].i64BotID = 303;
  g_astAcpRunners[2].i64ConvID = 3003;
  g_astAcpRunners[2].i64TurnID = 903;
  g_astAcpRunners[2].i64StartedAtMs = bf_now_utc_ms();
  bf_str_copy(g_astAcpRunners[2].acTurnUID, sizeof(g_astAcpRunners[2].acTurnUID), "turn_t3_uid");
  bf_str_copy(g_astAcpRunners[2].acBotUID, sizeof(g_astAcpRunners[2].acBotUID), "bot_t3_uid");
  bf_str_copy(g_astAcpRunners[2].acConvUID, sizeof(g_astAcpRunners[2].acConvUID), "conv_t3_uid");
  g_stRec.acLastTerminalJson[0] = '\0';
  ASSERT_EQ(bf_acp__cancel_turn_by_id_ex(903, 303, DM_FALSE, DM_FALSE), DM_OK);
  ASSERT_EQ(g_astAcpRunners[2].bUsed, DM_FALSE);
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastTerminalJson, "\"turn_uid\":\"turn_t3_uid\""));
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastTerminalJson, "\"bot_uid\":\"bot_t3_uid\""));
  ASSERT_TRUE(NULL != strstr(g_stRec.acLastTerminalJson, "\"conv_uid\":\"conv_t3_uid\""));

  bf_acp__presence_set(301, 0, 0, "", BF_BOT_ST_IDLE);
  bf_acp__presence_set(303, 0, 0, "", BF_BOT_ST_IDLE);
  printf("  [PASS] TC-639-W1A-05: P1-1 remote cancel timeout gate + P1-2 terminal UID snapshot\n");
  return 0;
}

int main(int argc, char **argv)
{
  char acBinDir[576];
  char acWorkDir[512];
  char acNewPath[4096];
  const char *pcOldPath = getenv("PATH");
  bf_svc_push_hooks_st stPushHooks;
  bf_api_acp_hooks_st stAcpHooks;
  int iRc = 0;

  if ((argc >= 2) && (0 == strcmp(argv[1], "--mock-bf639")))
  {
    return run_mock_bf639_server();
  }
  if ((argc >= 1) && (NULL != argv[0]))
  {
    bf_str_copy(g_acSelfExe, sizeof(g_acSelfExe), argv[0]);
  }
  dm_set_loop_thread();
  dm_mem_tag_init();
  if (0 != create_mock_bin_dir(acBinDir, sizeof(acBinDir), acWorkDir, sizeof(acWorkDir)))
  {
    fprintf(stderr, "[FAIL] create_mock_bin_dir failed\n");
    return 1;
  }
  (void)snprintf(acNewPath, sizeof(acNewPath), "%s:%s", acBinDir,
                 (NULL != pcOldPath) ? pcOldPath : "");
  (void)dm_os_setenv("PATH", acNewPath);

  ASSERT_EQ(bf_svc_proc_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = on_push_send;
  ASSERT_EQ(bf_svc_push_init(&stPushHooks), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add_local_only(1u, 0xFFFFFFFFu), DM_OK);

  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.pfOnReady = on_acp_ready;
  stAcpHooks.pfOnUpdate = on_acp_update;
  stAcpHooks.pfRemoteFinish = on_remote_finish;
  stAcpHooks.pfTurnFinish = on_turn_finish;
  stAcpHooks.pfRemoteCancelAsync = on_remote_cancel_async;
  stAcpHooks.pcDataDir = acWorkDir;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);

  printf("[test_bf639_w1a_acp_lock_replay_fence] starting suite...\n");
  iRc = tc_639_w1a_01_exec_hard_lock_and_presence_guard();
  if (0 == iRc)
    iRc = tc_639_w1a_02_03_slot_lock_and_4layer_replay_fence(acWorkDir);
  if (0 == iRc)
    iRc = tc_639_w1a_04_sym_steer_heartbeat_uid_cancel_async_abort_reason(acWorkDir);
  if (0 == iRc)
    iRc = tc_639_w1a_05_r1_rework_cancel_err_and_terminal_uids();

  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  run_loop_ms(50u);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acWorkDir);

  if (0 == iRc)
  {
    size_t uLeak = dm_mem_leaked_bytes();
    if (0u != uLeak)
    {
      fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeak);
      dm_mem_dump();
      return 1;
    }
    printf("[test_bf639_w1a_acp_lock_replay_fence] ALL PASSED (0B leaked)\n");
  }
  return iRc;
}
