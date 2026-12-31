/**
 ******************************************************************************
 * @file    test_bf638_w1a_chat_uid_mailbox.c
 * @brief   BF-638/BF-639 W1-A 对话 UID、M3 同步、5910/5913 代理与 Primary Mailbox 单测：
 *          1. Migration #11 chat_msg.turn_uid / fed_turn_uid 持久化、回填与 5911 序列化；
 *          2. M3 chat_msg 同步导出与落库 turn_uid / fed_turn_uid（P1-4）；
 *          3. BF-639 P0-12 Primary Per-Bot Actor Mailbox：远端 M2 在席忙（0 本地 chat_turn 行）
 *             时，系统批次唤醒不打断活跃轮次、静默合并进 chat_unread_pending 并在 IDLE 后排空；
 *          4. bf_chat_msg_continue_ex 忙时与被新轮次取代时均拒发 DM_BUSY；
 *          5. 5910/5913 Follower->Primary Channel 2 代理与主控离线返 BF_CLUSTER_E_DEVICE_OFFLINE；
 *          6. turn_segment_reset 携带 turn_uid（BF-643-N2/N6）。
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void bf_svc_push_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern int sync_peer_register(dm_in const char *pcPeerID, dm_in const uint8 *pu8Ed25519PubOpt,
                              dm_in bool_t bAllowlisted, dm_in bf_sync_peer_tx_fn pfTx,
                              dm_io void *pvUser);
extern void sync_peer_set_authed(dm_in const char *pcPeerID, dm_in bool_t bAuthed);

#define T_CHECK(expr)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(expr))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct wait_send
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} wait_send_st;

typedef struct wait_disp
{
  int iPending;
  int iRc;
  int64 i64TurnID;
  char acTurnUID[128];
} wait_disp_st;

typedef struct wait_id
{
  int iPending;
  int iRc;
  int64 i64ID;
  char acUid[64];
} wait_id_st;

typedef struct wait_rpc
{
  int iPending;
  int iRc;
  char acJson[4096];
} wait_rpc_st;

typedef struct hook_rec
{
  uint32 u32DispatchCnt;
  int64 i64LastTurnID;
  int64 i64LastConvID;
  int64 i64LastBotID;
  char acLastTurnUID[128];
  char acLastSegmentReset[512];
  char acLastTurnFinish[512];
} hook_rec_st;

static hook_rec_st g_stHook;
static uint32 g_u32PeerTxCnt = 0u;
static uint32 g_u32LastPeerLinkID = 0u;
static uint32 g_u32LastPeerReqID = 0u;
static char g_acLastPeerJson[2048];

static void pump(dm_in const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void on_send(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut, dm_io void *pvU)
{
  wait_send_st *pstW = (wait_send_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending--;
}

static void on_disp(dm_in int iRc, dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvU)
{
  wait_disp_st *pstW = (wait_disp_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->i64TurnID = pstOut->i64TurnID;
    bf_str_copy(pstW->acTurnUID, sizeof(pstW->acTurnUID), pstOut->acTurnUID);
  }
  pstW->iPending--;
}

static void on_id(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvU)
{
  wait_id_st *pstW = (wait_id_st *)pvU;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  if (NULL != pcUid)
    bf_str_copy(pstW->acUid, sizeof(pstW->acUid), pcUid);
  pstW->iPending--;
}

static void on_rpc(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  wait_rpc_st *pstW = (wait_rpc_st *)pvU;
  size_t uC = (uLen < (sizeof(pstW->acJson) - 1u)) ? uLen : (sizeof(pstW->acJson) - 1u);
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uC > 0u))
    memcpy(pstW->acJson, pcJson, uC);
  pstW->acJson[uC] = '\0';
  pstW->iPending--;
}

static void hook_on_dispatch(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvU)
{
  (void)pvU;
  g_stHook.u32DispatchCnt++;
  if (NULL != pstOut)
  {
    g_stHook.i64LastTurnID = pstOut->i64TurnID;
    g_stHook.i64LastConvID = pstOut->i64ConvID;
    g_stHook.i64LastBotID = pstOut->i64BotID;
    bf_str_copy(g_stHook.acLastTurnUID, sizeof(g_stHook.acLastTurnUID), pstOut->acTurnUID);
  }
}

static int hook_on_push(dm_in uint16 u16TopicID, dm_in const char *pcKey, dm_in const char *pcJson,
                        dm_in uint32 u32Len, dm_io void *pvU)
{
  (void)u16TopicID;
  (void)u32Len;
  (void)pvU;
  if ((NULL != pcKey) && (0 == strcmp(pcKey, "turn_snapshot")) && (NULL != pcJson) &&
      (NULL != strstr(pcJson, "\"reason\":\"segment_reset\"")))
  {
    bf_str_copy(g_stHook.acLastSegmentReset, sizeof(g_stHook.acLastSegmentReset), pcJson);
  }
  else if ((NULL != pcKey) && (0 == strcmp(pcKey, "turn.finish")) &&
           (BF_CHAT_TOPIC_TURN_STREAM == u16TopicID) && (NULL != pcJson))
  {
    bf_str_copy(g_stHook.acLastTurnFinish, sizeof(g_stHook.acLastTurnFinish), pcJson);
  }
  return DM_OK;
}

static bool_t hook_dev_online(dm_in const char *pcDev, dm_io void *pvU)
{
  (void)pcDev;
  (void)pvU;
  return DM_TRUE;
}

static uint32 rd_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static int mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  uint32 u32Off = 0u;

  (void)pcPeerID;
  (void)pvUser;
  if ((BF_CHAN_ID_RPC != u8ChanID) || (u32Len < DM_FRAME_HEAD))
    return DM_OK;
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
    return DM_OK;
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  if ((u32PayLen < 10u) || (DM_FRAME_HEAD + u32PayLen > u32Len))
    return DM_OK;
  u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
  if (u32Off > u32PayLen)
    return DM_OK;
  g_u32PeerTxCnt++;
  g_u32LastPeerReqID = rd_u32_be(pu8Pay);
  g_u32LastPeerLinkID = rd_u32_be(pu8Pay + 4u);
  {
    uint32 u32JLen = u32PayLen - u32Off;
    if (u32JLen >= sizeof(g_acLastPeerJson))
      u32JLen = (uint32)(sizeof(g_acLastPeerJson) - 1u);
    memcpy(g_acLastPeerJson, pu8Pay + u32Off, u32JLen);
    g_acLastPeerJson[u32JLen] = '\0';
  }
  return DM_OK;
}

typedef struct card_probe
{
  int iPending;
  int iRc;
  int64 i64MsgID;
  char acCard[512];
} card_probe_st;

static int card_probe_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  card_probe_st *pstP = (card_probe_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "SELECT card_json FROM chat_msg WHERE id=?1;", &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, pstP->i64MsgID);
  if (DM_DB_ROW == dm_db_step(pstS))
    bf_str_copy(pstP->acCard, sizeof(pstP->acCard), dm_db_col_text(pstS, 0));
  dm_db_finalize(pstS);
  return DM_OK;
}

static void card_probe_done(dm_in int iRc, dm_io void *pvU)
{
  card_probe_st *pstP = (card_probe_st *)pvU;
  pstP->iRc = iRc;
  pstP->iPending--;
}

typedef struct sync_probe
{
  int iPending;
  int iRc;
  char acMsgUid[64];
  char *pcSerJson;
  char acAppliedTurnUid[128];
  char acAppliedFedTurnUid[128];
} sync_probe_st;

static void on_db_done(dm_in int iRc, dm_io void *pvU)
{
  sync_probe_st *pstP = (sync_probe_st *)pvU;
  pstP->iRc = iRc;
  pstP->iPending--;
}

static uint32 count_substr(dm_in const char *pcHay, dm_in const char *pcNeedle)
{
  const char *pcP = pcHay;
  size_t uNLen = strlen(pcNeedle);
  uint32 u32Cnt = 0u;
  while (NULL != (pcP = strstr(pcP, pcNeedle)))
  {
    u32Cnt++;
    pcP += uNLen;
  }
  return u32Cnt;
}

typedef struct turn_st_probe
{
  int iPending;
  int iRc;
  char acSt601[32];
  char acSt602[32];
  char acSt603[32];
} turn_st_probe_st;

static int seed_turn_500_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  (void)pvU;
  return dm_db_exec(
      pstDb,
      "INSERT OR REPLACE INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,"
      "bind_epoch,status,trigger_by,fed_msg_ids_json,started_ms) "
      "VALUES(500,'tu_abort_500',1,100,10,'dev_mac',1,'running','human','[]',1700000000500);");
}

static int seed_reject_turns_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  (void)pvU;
  return dm_db_exec(
      pstDb,
      "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,bind_epoch,status,"
      "trigger_by,fed_msg_ids_json,started_ms) "
      "VALUES(601,'tu_live_601',1,100,10,'dev_mac',1,'running','human','[]',1700000001000),"
      "(602,'tu_rej_602',1,100,10,'dev_mac',1,'starting','human','[]',1700000002000),"
      "(603,'tu_pres_603',1,100,10,'dev_mac',1,'starting','human','[]',1700000003000);");
}

static int probe_reject_turns_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  turn_st_probe_st *pstP = (turn_st_probe_st *)pvU;
  dm_stmt_st *pstS = NULL;
  if (DM_OK !=
      dm_db_prep(pstDb, "SELECT id, status FROM chat_turn WHERE id IN (601,602,603);", &pstS))
    return DM_FAILD;
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    int64 i64ID = dm_db_col_int64(pstS, 0);
    const char *pcSt = dm_db_col_text(pstS, 1);
    if (601 == i64ID)
      bf_str_copy(pstP->acSt601, sizeof(pstP->acSt601), pcSt);
    else if (602 == i64ID)
      bf_str_copy(pstP->acSt602, sizeof(pstP->acSt602), pcSt);
    else if (603 == i64ID)
      bf_str_copy(pstP->acSt603, sizeof(pstP->acSt603), pcSt);
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void probe_reject_turns_done(dm_in int iRc, dm_io void *pvU)
{
  turn_st_probe_st *pstP = (turn_st_probe_st *)pvU;
  pstP->iRc = iRc;
  pstP->iPending = 0;
}

static int seed_proj_bot_conv_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  (void)pvU;
  return dm_db_exec(
      pstDb,
      "INSERT INTO chat_proj(id,proj_uid,name,stage,description,stages_json,created_ms,updated_ms) "
      "VALUES(1,'proj_w1a','W1A','S4','','[]',1700000000000,1700000000000);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,bind_epoch,created_ms,"
      "updated_ms) VALUES(10,'bot_w1a_10',1,'CoreBot','dev_mac',1,1700000000000,1700000000000);"
      "INSERT INTO chat_bot_device_binding(bot_id,device_id,vendor,updated_ms) "
      "VALUES(10,'dev_mac','agy',1700000000000);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
      "VALUES(100,'conv_w1a_100',1,'dm_human','DM',1700000000000,1700000000000);"
      "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES(100,10,1700000000000);"
      /* P0-B 分歧 ID 目标（Primary 777/88，同时 100/10 充当诱饵） */
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,bind_epoch,created_ms,"
      "updated_ms) VALUES(88,'bot_w1a_88',1,'TargetBot','dev_mac',1,1700000000000,1700000000000);"
      "INSERT INTO chat_bot_device_binding(bot_id,device_id,vendor,updated_ms) "
      "VALUES(88,'dev_mac','agy',1700000000000);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
      "VALUES(777,'conv_w1a_777',1,'dm_human','TargetDM',1700000000000,1700000000000);"
      "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES(777,88,1700000000000);"
      "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,"
      "body_text,card_json,attachments_json,queue_state,status,created_ms,updated_ms) "
      "VALUES(7001,'msg_target_7001',777,1,'human',0,'text','seed reply target','{}','[]',"
      "'SENT','done',1700000000000,1700000000000);");
}

static int sync_ser_and_apply_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sync_probe_st *pstP = (sync_probe_st *)pvU;
  bf__sync_entity_st *pstEnt = sync__find_entity("msg");
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfSerialize) || (NULL == pstEnt->stReg.pfApply))
    return DM_NOT_FOUND;
  iRc = pstEnt->stReg.pfSerialize(pstDb, pstP->acMsgUid, &pstP->pcSerJson, pstEnt->stReg.pvCtx);
  if (DM_OK != iRc)
    return iRc;
  iRc = pstEnt->stReg.pfApply(
      pstDb, "msg_sync_applied_w1a",
      "{\"msg_uid\":\"msg_sync_applied_w1a\",\"conv_uid\":\"conv_w1a_100\",\"conv_seq\":99,"
      "\"sender_type\":\"bot\",\"sender_bot_uid\":\"bot_w1a_10\",\"msg_kind\":\"text\","
      "\"body_text\":\"synced\",\"card_json\":\"{}\",\"attachments_json\":\"[]\","
      "\"queue_state\":\"SENT\",\"turn_uid\":\"tu_sync_1\",\"fed_turn_uid\":\"ftu_sync_1\","
      "\"status\":\"done\",\"created_ms\":1700000000001,\"updated_ms\":1700000000001}",
      pstEnt->stReg.pvCtx);
  if (DM_OK != iRc)
    return iRc;
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT turn_uid, fed_turn_uid FROM chat_msg "
                          "WHERE msg_uid='msg_sync_applied_w1a';",
                          &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bf_str_copy(pstP->acAppliedTurnUid, sizeof(pstP->acAppliedTurnUid), dm_db_col_text(pstS, 0));
      bf_str_copy(pstP->acAppliedFedTurnUid, sizeof(pstP->acAppliedFedTurnUid),
                  dm_db_col_text(pstS, 1));
    }
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static void make_tmp_db(dm_out char *pcDir, dm_in size_t uDirCap, dm_out char *pcDb,
                        dm_in size_t uDbCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8R[4];

  memset(acTmp, 0, sizeof(acTmp));
  T_CHECK(0 == dm_os_tmpdir(acTmp, &uLen));
  memset(au8R, 0, sizeof(au8R));
  T_CHECK(DM_OK == dm_crypto_random(au8R, sizeof(au8R)));
  (void)snprintf(pcDir, uDirCap, "%s/bf638_w1a_chat_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8R[0], (unsigned)au8R[1], (unsigned)au8R[2],
                 (unsigned)au8R[3]);
  T_CHECK(DM_OK == dm_fs_mkdir_p(pcDir, 0700));
  (void)snprintf(pcDb, uDbCap, "%s/botflow.db", pcDir);
}

static void test_mailbox_mig11_sync_and_proxy(void)
{
  char acDir[320];
  char acDb[384];
  bf_svc_sync_opt_st stSyncOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_biz_chat_hooks_st stChatHooks;
  sync_probe_st stDbP;
  wait_send_st stSend;
  wait_id_st stId;
  wait_disp_st stDisp;
  wait_rpc_st stRpc;
  bf_push_presence_set_st stPresSet;
  char acFirstTurnUid[128] = "";
  int64 i64FirstTurnID = 0;

  make_tmp_db(acDir, sizeof(acDir), acDb, sizeof(acDb));
  memset(&g_stHook, 0, sizeof(g_stHook));

  dm_set_init_phase(DM_TRUE);
  T_CHECK(DM_OK == dm_db_open(acDb));
  bf_svc_push_set_mono_ms(800000u);
  T_CHECK(DM_OK == bf_svc_push_init(NULL));
  T_CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_mac";
  stSyncOpt.u32DebounceMs = 50u;
  T_CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  T_CHECK(DM_OK == bf_svc_sync_transport_start(0u, NULL));
  T_CHECK(DM_OK == bf_biz_workspace_init(NULL));
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_mac";
  stChatHooks.pfIsDeviceOnline = hook_dev_online;
  stChatHooks.pfOnDispatch = hook_on_dispatch;
  stChatHooks.pfPushEmit = hook_on_push;
  T_CHECK(DM_OK == bf_biz_chat_init(&stChatHooks));
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_mac";
  stRpcOpt.pcAuthToken = "tok_w1a";
  T_CHECK(DM_OK == bf_api_local_rpc_init(&stRpcOpt));
  dm_set_init_phase(DM_FALSE);

  memset(&stDbP, 0, sizeof(stDbP));
  stDbP.iPending = 1;
  T_CHECK(DM_OK == dm_db_submit(seed_proj_bot_conv_job, on_db_done, &stDbP));
  pump(&stDbP.iPending);
  T_CHECK(DM_OK == stDbP.iRc);
  bf_chat__cache_upsert(10, "bot_w1a_10", 1, "dev_mac", 1, "agy");
  bf_chat__conv_cache_upsert(100, "conv_w1a_100");
  bf_chat__cache_upsert(88, "bot_w1a_88", 1, "dev_mac", 1, "agy");
  bf_chat__conv_cache_upsert(777, "conv_w1a_777");

  /* 1. BF-639 P0-12: 远端 M2 presence 置 TOOL_CALLING（本地 chat_turn 表为空）时，
   *    系统批次唤醒必须静默合并进 chat_unread_pending，绝不并发启动新轮次！ */
  memset(&stPresSet, 0, sizeof(stPresSet));
  stPresSet.i64BotID = 10;
  stPresSet.eState = BF_BOT_ST_TOOL_CALLING;
  stPresSet.i64ActiveConvID = 100;
  stPresSet.pcBotUID = "bot_w1a_10";
  stPresSet.pcActiveTurnUID = "tu_remote_win_active";
  stPresSet.pcExecDeviceID = "dev_win";
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 9000u, 1u, &stPresSet));

  {
    bf_chat_msg_send_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ConvID = 100;
    stIn.i64TargetBotID = 10;
    stIn.pcSenderType = "system";
    stIn.pcBodyText = "[批次提审汇总 #5110] all ready";
    memset(&stSend, 0, sizeof(stSend));
    stSend.iPending = 1;
    T_CHECK(DM_OK == bf_chat_msg_send(&stIn, on_send, &stSend));
    pump(&stSend.iPending);
    T_CHECK(DM_OK == stSend.iRc);
    T_CHECK(0 == stSend.stOut.i64TurnID);
    T_CHECK(0u == g_stHook.u32DispatchCnt);
  }

  /* 忙时 5913 continue 必须被 Primary Mailbox 拒发 DM_BUSY */
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.iPending = 1;
  T_CHECK(DM_OK == bf_chat_msg_continue_ex(100, 10, NULL, on_disp, &stDisp));
  pump(&stDisp.iPending);
  T_CHECK(DM_BUSY == stDisp.iRc);

  /* 远端归位 IDLE 后，排空 unread_pending 自动启动第 1 轮 */
  stPresSet.eState = BF_BOT_ST_IDLE;
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 9000u, 2u, &stPresSet));

  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.iPending = 1;
  T_CHECK(DM_OK == bf_chat_dispatch_queued(100, 10, "turn_finish", on_disp, &stDisp));
  pump(&stDisp.iPending);
  T_CHECK(DM_OK == stDisp.iRc);
  T_CHECK(stDisp.i64TurnID > 0);
  T_CHECK('\0' != stDisp.acTurnUID[0]);
  i64FirstTurnID = stDisp.i64TurnID;
  bf_str_copy(acFirstTurnUid, sizeof(acFirstTurnUid), stDisp.acTurnUID);
  T_CHECK(1u == g_stHook.u32DispatchCnt);

  /* 2. BF-643-N2: turn_segment_reset 必须携带 turn_uid */
  memset(&stId, 0, sizeof(stId));
  stId.iPending = 1;
  T_CHECK(DM_OK == bf_chat_turn_flush_segment_ex(i64FirstTurnID, 100, 10, "text", "seg 1", "", 0,
                                                 "[]", 0u, on_id, &stId));
  pump(&stId.iPending);
  T_CHECK(DM_OK == stId.iRc);
  T_CHECK(NULL != strstr(g_stHook.acLastSegmentReset, acFirstTurnUid));

  /* 结束第 1 轮（写 chat_msg.turn_uid），随后开第 2 轮验证 target_turn_uid 过期拒绝 */
  memset(&stId, 0, sizeof(stId));
  stId.iPending = 1;
  T_CHECK(DM_OK ==
          bf_chat_turn_finish(i64FirstTurnID, 100, 10, "reply 1", "{}", "done", on_id, &stId));
  pump(&stId.iPending);
  T_CHECK(DM_OK == stId.iRc);

  /* 3. Migration #11 & M3 Sync (P1-4): 校验序列化与导入均带 turn_uid/fed_turn_uid */
  memset(&stDbP, 0, sizeof(stDbP));
  stDbP.iPending = 1;
  bf_str_copy(stDbP.acMsgUid, sizeof(stDbP.acMsgUid), stId.acUid);
  T_CHECK(DM_OK == dm_db_submit(sync_ser_and_apply_job, on_db_done, &stDbP));
  pump(&stDbP.iPending);
  T_CHECK(DM_OK == stDbP.iRc);
  T_CHECK(NULL != stDbP.pcSerJson);
  T_CHECK(NULL != strstr(stDbP.pcSerJson, acFirstTurnUid));
  T_CHECK(NULL != strstr(stDbP.pcSerJson, "\"turn_uid\":\""));
  T_CHECK(NULL != strstr(stDbP.pcSerJson, "\"fed_turn_uid\":\""));
  T_CHECK(0 == strcmp(stDbP.acAppliedTurnUid, "tu_sync_1"));
  T_CHECK(0 == strcmp(stDbP.acAppliedFedTurnUid, "ftu_sync_1"));
  dm_free_tag(stDbP.pcSerJson);

  /* 校验 5911 chat.msg.history 输出包含 turn_uid & fed_turn_uid */
  {
    static const char s_acHist[] = "{\"conv_id\":100,\"limit\":20}";
    memset(&stRpc, 0, sizeof(stRpc));
    stRpc.iPending = 1;
    T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY,
                                                     s_acHist, strlen(s_acHist), on_rpc, &stRpc));
    pump(&stRpc.iPending);
    T_CHECK(DM_OK == stRpc.iRc);
    T_CHECK(NULL != strstr(stRpc.acJson, acFirstTurnUid));
    T_CHECK(NULL != strstr(stRpc.acJson, "\"fed_turn_uid\":"));
  }

  /* 开第 2 轮并结束后，再对第 1 轮 turn_uid 调 continue_ex -> 必须返 DM_BUSY */
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.iPending = 1;
  T_CHECK(DM_OK == bf_chat_msg_continue_ex(100, 10, acFirstTurnUid, on_disp, &stDisp));
  pump(&stDisp.iPending);
  T_CHECK(DM_OK == stDisp.iRc);
  {
    int64 i64SecondTurnID = stDisp.i64TurnID;
    memset(&stId, 0, sizeof(stId));
    stId.iPending = 1;
    T_CHECK(DM_OK ==
            bf_chat_turn_finish(i64SecondTurnID, 100, 10, "reply 2", "{}", "done", on_id, &stId));
    pump(&stId.iPending);
    T_CHECK(DM_OK == stId.iRc);
  }
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.iPending = 1;
  T_CHECK(DM_OK == bf_chat_msg_continue_ex(100, 10, acFirstTurnUid, on_disp, &stDisp));
  pump(&stDisp.iPending);
  T_CHECK(DM_BUSY == stDisp.iRc);

  /* P1-A: 经 5913 BF_RPC_CHAT_MSG_CONTINUE 派发携带过期 /target_turn_uid -> 必须返 DM_BUSY */
  {
    char acContReq[256];
    (void)snprintf(acContReq, sizeof(acContReq),
                   "{\"conv_id\":100,\"bot_id\":10,\"target_turn_uid\":\"%s\"}", acFirstTurnUid);
    memset(&stRpc, 0, sizeof(stRpc));
    stRpc.iPending = 1;
    T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE,
                                                     acContReq, strlen(acContReq), on_rpc, &stRpc));
    pump(&stRpc.iPending);
    T_CHECK(DM_BUSY == stRpc.iRc);
  }

  /* 4. P0-B Primary RX 分歧 ID 端到端测试：诱饵 conv_id=100/bot_id=10 与真实 UID (777/88) 同库，
   *    DM_ROLE_PEER 入站按 UID 精确路由到 (777,88)，未知 UID 严格失败关闭 DM_NOT_FOUND */
  {
    static const char s_acPeerSendDiverged[] =
        "{\"conv_id\":100,\"bot_id\":10,\"conv_uid\":\"conv_w1a_777\",\"bot_uid\":\"bot_w1a_88\","
        "\"reply_to_msg_uid\":\"msg_target_7001\",\"origin_device_id\":\"dev_win\","
        "\"text\":\"diverged to 777\"}";
    static const char s_acPeerSendUnknown[] =
        "{\"conv_id\":100,\"bot_id\":10,\"conv_uid\":\"conv_missing_999\",\"text\":\"must fail\"}";
    static const char s_acPeerContDiverged[] =
        "{\"conv_id\":100,\"bot_id\":10,\"conv_uid\":\"conv_w1a_777\",\"bot_uid\":\"bot_w1a_88\"}";
    static const char s_acPeerContUnknown[] =
        "{\"conv_id\":100,\"bot_id\":10,\"conv_uid\":\"conv_missing_999\"}";
    int64 i64Turn777 = 0;

    g_stHook.u32DispatchCnt = 0u;
    memset(&stRpc, 0, sizeof(stRpc));
    stRpc.iPending = 1;
    T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_MSG_SEND,
                                                     s_acPeerSendDiverged,
                                                     strlen(s_acPeerSendDiverged), on_rpc, &stRpc));
    pump(&stRpc.iPending);
    T_CHECK(DM_OK == stRpc.iRc);
    T_CHECK(1u == g_stHook.u32DispatchCnt);
    i64Turn777 = g_stHook.i64LastTurnID;
    T_CHECK(i64Turn777 > 0);
    /* 验证消息落在 777 而非诱饵 100（且 5911 查 777 可见 diverged to 777，查 100 不可见） */
    {
      static const char s_acH777[] = "{\"conv_id\":777,\"limit\":20}";
      static const char s_acH100[] = "{\"conv_id\":100,\"limit\":20}";
      memset(&stRpc, 0, sizeof(stRpc));
      stRpc.iPending = 1;
      T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY,
                                                       s_acH777, strlen(s_acH777), on_rpc, &stRpc));
      pump(&stRpc.iPending);
      T_CHECK(DM_OK == stRpc.iRc);
      T_CHECK(NULL != strstr(stRpc.acJson, "diverged to 777"));
      T_CHECK(NULL != strstr(stRpc.acJson, "\"reply_to_msg_id\":7001"));

      memset(&stRpc, 0, sizeof(stRpc));
      stRpc.iPending = 1;
      T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY,
                                                       s_acH100, strlen(s_acH100), on_rpc, &stRpc));
      pump(&stRpc.iPending);
      T_CHECK(DM_OK == stRpc.iRc);
      T_CHECK(NULL == strstr(stRpc.acJson, "diverged to 777"));
    }

    /* 结束 777 的轮次，随后验 5913 DM_ROLE_PEER 同样精确路由到 (777, 88) */
    memset(&stId, 0, sizeof(stId));
    stId.iPending = 1;
    T_CHECK(DM_OK ==
            bf_chat_turn_finish(i64Turn777, 777, 88, "done 777", "{}", "done", on_id, &stId));
    pump(&stId.iPending);
    T_CHECK(DM_OK == stId.iRc);

    g_stHook.i64LastConvID = 0;
    g_stHook.i64LastBotID = 0;
    memset(&stRpc, 0, sizeof(stRpc));
    stRpc.iPending = 1;
    T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_MSG_CONTINUE,
                                                     s_acPeerContDiverged,
                                                     strlen(s_acPeerContDiverged), on_rpc, &stRpc));
    pump(&stRpc.iPending);
    T_CHECK(DM_OK == stRpc.iRc);
    T_CHECK(NULL != strstr(stRpc.acJson, "\"turn_uid\":\""));
    T_CHECK(777 == g_stHook.i64LastConvID);
    T_CHECK(88 == g_stHook.i64LastBotID);

    /* 未知 conv_uid（即使带诱饵 conv_id:100）必须失败关闭 DM_NOT_FOUND */
    memset(&stRpc, 0, sizeof(stRpc));
    stRpc.iPending = 1;
    T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_CHAT_MSG_SEND,
                                                     s_acPeerSendUnknown,
                                                     strlen(s_acPeerSendUnknown), on_rpc, &stRpc));
    pump(&stRpc.iPending);
    T_CHECK(DM_NOT_FOUND == stRpc.iRc);

    memset(&stRpc, 0, sizeof(stRpc));
    stRpc.iPending = 1;
    T_CHECK(DM_NOT_FOUND == bf_api_local_rpc_dispatch_async(
                                DM_ROLE_PEER, 0u, BF_RPC_CHAT_MSG_CONTINUE, s_acPeerContUnknown,
                                strlen(s_acPeerContUnknown), on_rpc, &stRpc));
    T_CHECK(0 == stRpc.iPending);
    T_CHECK(DM_NOT_FOUND == stRpc.iRc);
  }

  /* 5. P0-8 / P0-B: Follower 角色下 5910/5913 剥离本机数值 ID、补齐 reply_to_msg_uid、零重复
   * origin_device_id */
  memset(&g_stCluster, 0, sizeof(g_stCluster));
  g_stCluster.bInited = DM_TRUE;
  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  bf_str_copy(g_stCluster.stStatus.acLocalDeviceID, sizeof(g_stCluster.stStatus.acLocalDeviceID),
              "dev_win");
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev_mac_primary");
  bf_svc_sync_set_epoch(2u, DM_FALSE);
  bf_svc_sync_set_primary("dev_mac_primary");
  {
    uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
    static const char s_acSend[] = "{\"conv_id\":100,\"bot_id\":10,\"reply_to_msg_id\":7001,"
                                   "\"origin_device_id\":\"dev_win\",\"text\":\"from follower\"}";
    static const char s_acCont[] =
        "{\"conv_id\":100,\"bot_id\":10,\"origin_device_id\":\"dev_win\","
        "\"target_turn_uid\":\"tu_x\"}";

    /* Primary 未注册在线 -> 快速失败 BF_CLUSTER_E_DEVICE_OFFLINE */
    memset(&stRpc, 0, sizeof(stRpc));
    stRpc.iPending = 1;
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, s_acSend,
                                          strlen(s_acSend), on_rpc, &stRpc);
    pump(&stRpc.iPending);
    T_CHECK(BF_CLUSTER_E_DEVICE_OFFLINE == stRpc.iRc);

    /* Primary 在线 -> 5910 异步解析 reply_to_msg_uid 并剥离全部数值 ID，origin_device_id 仅 1 次 */
    memset(au8Pub, 0x77, sizeof(au8Pub));
    T_CHECK(DM_OK == sync_peer_register("dev_mac_primary", au8Pub, DM_TRUE, mock_peer_tx, NULL));
    sync_peer_set_authed("dev_mac_primary", DM_TRUE);

    g_u32PeerTxCnt = 0u;
    memset(&stRpc, 0, sizeof(stRpc));
    stRpc.iPending = 1;
    T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, s_acSend,
                                                     strlen(s_acSend), on_rpc, &stRpc));
    while ((0u == g_u32PeerTxCnt) && (stRpc.iPending > 0))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    T_CHECK(1u == g_u32PeerTxCnt);
    T_CHECK(BF_RPC_CHAT_MSG_SEND == g_u32LastPeerLinkID);
    T_CHECK(NULL == strstr(g_acLastPeerJson, "\"conv_id\""));
    T_CHECK(NULL == strstr(g_acLastPeerJson, "\"bot_id\""));
    T_CHECK(NULL == strstr(g_acLastPeerJson, "\"reply_to_msg_id\""));
    T_CHECK(NULL != strstr(g_acLastPeerJson, "\"conv_uid\":\"conv_w1a_100\""));
    T_CHECK(NULL != strstr(g_acLastPeerJson, "\"bot_uid\":\"bot_w1a_10\""));
    T_CHECK(NULL != strstr(g_acLastPeerJson, "\"reply_to_msg_uid\":\"msg_target_7001\""));
    T_CHECK(1u == count_substr(g_acLastPeerJson, "\"origin_device_id\""));

    g_u32PeerTxCnt = 0u;
    memset(&stRpc, 0, sizeof(stRpc));
    stRpc.iPending = 1;
    T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE,
                                                     s_acCont, strlen(s_acCont), on_rpc, &stRpc));
    T_CHECK(1u == g_u32PeerTxCnt);
    T_CHECK(BF_RPC_CHAT_MSG_CONTINUE == g_u32LastPeerLinkID);
    T_CHECK(NULL == strstr(g_acLastPeerJson, "\"conv_id\""));
    T_CHECK(NULL == strstr(g_acLastPeerJson, "\"bot_id\""));
    T_CHECK(NULL != strstr(g_acLastPeerJson, "\"conv_uid\":\"conv_w1a_100\""));
    T_CHECK(NULL != strstr(g_acLastPeerJson, "\"bot_uid\":\"bot_w1a_10\""));
    T_CHECK(NULL != strstr(g_acLastPeerJson, "\"target_turn_uid\":\"tu_x\""));
    T_CHECK(1u == count_substr(g_acLastPeerJson, "\"origin_device_id\""));

    /* 7) Follower 角色及启动竞态（eRole=PRIMARY 但 persisted primary != local）严禁调度
     *    boot_resume 与 orphan 恢复 */
    {
      uint32 u32BeforeDisp = g_stHook.u32DispatchCnt;
      bf_chat_boot_resume_schedule();
      T_CHECK(DM_NOT_FOUND == sched_cancel_key("chat.boot_orphan_tasks"));
      T_CHECK(DM_NOT_FOUND == sched_cancel_key("chat.boot_resume"));
      T_CHECK(u32BeforeDisp == g_stHook.u32DispatchCnt);

      /* P0-1: 模拟 main_hooks.c:250 启动竞态（eRole 暂为 PRIMARY，但 primary_dev != local_dev） */
      g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
      bf_chat_boot_resume_schedule();
      T_CHECK(DM_NOT_FOUND == sched_cancel_key("chat.boot_orphan_tasks"));
      T_CHECK(DM_NOT_FOUND == sched_cancel_key("chat.boot_resume"));

      /* 对照：真正 Primary（primary_dev == local_dev）可正常挂起 boot_orphan_tasks */
      bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
                  sizeof(g_stCluster.stStatus.acPrimaryDeviceID),
                  g_stCluster.stStatus.acLocalDeviceID);
      bf_svc_sync_set_epoch(1u, DM_TRUE);
      bf_svc_sync_set_primary(g_stCluster.stStatus.acLocalDeviceID);
      bf_chat_boot_resume_schedule();
      T_CHECK(DM_OK == sched_cancel_key("chat.boot_orphan_tasks"));
      bf_chat_boot_resume_cancel();
    }
  }

  /* 8) Layer 4 abort_reason 持久化进 chat_msg.card_json 与终态推送 */
  {
    bf_chat_turn_finish_in_st stFin;
    card_probe_st stCardQ;
    turn_st_probe_st stSeed500;
    memset(&stSeed500, 0, sizeof(stSeed500));
    stSeed500.iPending = 1;
    T_CHECK(DM_OK == dm_db_submit(seed_turn_500_db, probe_reject_turns_done, &stSeed500));
    pump(&stSeed500.iPending);
    T_CHECK(DM_OK == stSeed500.iRc);
    memset(&stFin, 0, sizeof(stFin));
    stFin.i64TurnID = 500;
    stFin.i64ConvID = 100;
    stFin.i64BotID = 10;
    stFin.pcReplyText = "partial aborted reply";
    stFin.pcBlocksJson = "[]";
    stFin.pcUsageJson = "{\"abort_reason\":\"preempt_human\"}";
    stFin.pcStatus = "aborted";
    g_stHook.acLastTurnFinish[0] = '\0';
    memset(&stId, 0, sizeof(stId));
    stId.iPending = 1;
    T_CHECK(DM_OK == bf_chat_turn_finish_v2(&stFin, on_id, &stId));
    pump(&stId.iPending);
    T_CHECK(DM_OK == stId.iRc);
    T_CHECK(stId.i64ID > 0);
    T_CHECK(NULL != strstr(g_stHook.acLastTurnFinish, "\"abort_reason\":\"preempt_human\""));
    memset(&stCardQ, 0, sizeof(stCardQ));
    stCardQ.i64MsgID = stId.i64ID;
    stCardQ.iPending = 1;
    T_CHECK(DM_OK == dm_db_submit(card_probe_db, card_probe_done, &stCardQ));
    pump(&stCardQ.iPending);
    T_CHECK(DM_OK == stCardQ.iRc);
    T_CHECK(NULL != strstr(stCardQ.acCard, "\"abort_reason\":\"preempt_human\""));
  }

  /* 9) P0-2: reject_busy 本地拒派发：关闭被拒 turn 为 error 且零污染活跃 turn 的 mailbox/M2 态 */
  {
    bf_push_presence_set_st stPSet;
    bf_push_presence_st stPGet;
    int64 i64MbTurn = 0;
    bf_chat_turn_finish_in_st stRej;
    turn_st_probe_st stTurnQ;

    memset(&stTurnQ, 0, sizeof(stTurnQ));
    stTurnQ.iPending = 1;
    T_CHECK(DM_OK == dm_db_submit(seed_reject_turns_db, probe_reject_turns_done, &stTurnQ));
    pump(&stTurnQ.iPending);
    T_CHECK(DM_OK == stTurnQ.iRc);

    memset(&stPSet, 0, sizeof(stPSet));
    stPSet.i64BotID = 10;
    stPSet.eState = BF_BOT_ST_IDLE;
    (void)push_presence_set(&stPSet);
    stPSet.eState = BF_BOT_ST_STARTING;
    stPSet.i64ActiveTurnID = 601;
    stPSet.i64ActiveConvID = 100;
    T_CHECK(DM_OK == push_presence_set(&stPSet));
    stPSet.eState = BF_BOT_ST_STREAMING;
    T_CHECK(DM_OK == push_presence_set(&stPSet));

    /* 模拟调用方已写入新 turn 602 到 cache/mailbox 后被 ACP pstBusy(601) 拒发 */
    bf_chat__cache_set_active_turn(10, 602, 100);
    bf_chat_mailbox_mark_active(10, "bot_w1a_10", 602, "tu_rej_602", 100, "dev_mac");
    memset(&stRej, 0, sizeof(stRej));
    stRej.i64TurnID = 602;
    stRej.i64ConvID = 100;
    stRej.i64BotID = 10;
    stRej.pcReplyText = "[ACP Error] bot busy with active turn";
    stRej.pcBlocksJson = "[]";
    stRej.pcUsageJson = "{\"reject_busy\":true,\"active_turn_id\":601,\"active_conv_id\":100,"
                        "\"active_turn_uid\":\"tu_live_601\",\"active_bot_uid\":\"bot_w1a_10\","
                        "\"active_exec_dev\":\"dev_mac\"}";
    stRej.pcStatus = "error";
    memset(&stId, 0, sizeof(stId));
    stId.iPending = 1;
    T_CHECK(DM_OK == bf_chat_turn_finish_v2(&stRej, on_id, &stId));
    /* 同步立刻恢复 mailbox 到 601 */
    T_CHECK(DM_TRUE == bf_chat_mailbox_is_bot_busy(10, &i64MbTurn, NULL));
    T_CHECK(601 == i64MbTurn);
    pump(&stId.iPending);
    T_CHECK(DM_OK == stId.iRc);
    /* 完成后 mailbox 仍锁定 601，M2 presence 仍为 STREAMING（零 clobber） */
    i64MbTurn = 0;
    T_CHECK(DM_TRUE == bf_chat_mailbox_is_bot_busy(10, &i64MbTurn, NULL));
    T_CHECK(601 == i64MbTurn);
    memset(&stPGet, 0, sizeof(stPGet));
    T_CHECK(DM_OK == push_presence_get(10, &stPGet));
    T_CHECK(BF_BOT_ST_STREAMING == stPGet.eState);

    /* 对照：无活跃 runner 时 M2 presence 拒跃迁（601 WAITING_USER）走常规 error 结单：
     * 关闭 603 为 error + 清除 603 mailbox 租约 + 不误杀 601 presence；601 回 IDLE 后零死锁 */
    stPSet.eState = BF_BOT_ST_WAITING_USER;
    T_CHECK(DM_OK == push_presence_set(&stPSet));
    bf_chat__cache_set_active_turn(10, 603, 100);
    bf_chat_mailbox_mark_active(10, "bot_w1a_10", 603, "tu_pres_603", 100, "dev_mac");
    memset(&stId, 0, sizeof(stId));
    stId.iPending = 1;
    T_CHECK(DM_OK == bf_chat_turn_finish(603, 100, 10, "[ACP Error] bot presence busy", "{}",
                                         "error", on_id, &stId));
    pump(&stId.iPending);
    T_CHECK(DM_OK == stId.iRc);
    i64MbTurn = 0;
    T_CHECK(DM_TRUE == bf_chat_mailbox_is_bot_busy(10, &i64MbTurn, NULL));
    T_CHECK(601 == i64MbTurn);
    memset(&stPGet, 0, sizeof(stPGet));
    T_CHECK(DM_OK == push_presence_get(10, &stPGet));
    T_CHECK(BF_BOT_ST_WAITING_USER == stPGet.eState);

    /* 601 释放 presence -> IDLE 后，mailbox 立即解锁（603 未留下永久死锁） */
    stPSet.eState = BF_BOT_ST_IDLE;
    stPSet.i64ActiveTurnID = 0;
    stPSet.i64ActiveConvID = 0;
    T_CHECK(DM_OK == push_presence_set(&stPSet));
    T_CHECK(DM_FALSE == bf_chat_mailbox_is_bot_busy(10, NULL, NULL));

    /* 验证 SQLite 真实落库：601 仍 running，602/603 均已闭合为 error（0 僵尸 starting） */
    memset(&stTurnQ, 0, sizeof(stTurnQ));
    stTurnQ.iPending = 1;
    T_CHECK(DM_OK == dm_db_submit(probe_reject_turns_db, probe_reject_turns_done, &stTurnQ));
    pump(&stTurnQ.iPending);
    T_CHECK(DM_OK == stTurnQ.iRc);
    T_CHECK(0 == strcmp(stTurnQ.acSt601, "running"));
    T_CHECK(0 == strcmp(stTurnQ.acSt602, "error"));
    T_CHECK(0 == strcmp(stTurnQ.acSt603, "error"));
  }

  bf_svc_sync_transport_stop();
  bf_api_local_rpc_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  memset(&g_stCluster, 0, sizeof(g_stCluster));
  (void)dm_fs_rm_rf(acDir);
  (void)printf(
      "[PASS] TC-W1A-CHAT-01 Mig#11, M3 sync, Mailbox P0-12, 5910/5913 proxy & segment_reset\n");
}

static int seed_rc5_long_uid_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  (void)pvU;
  return dm_db_exec(
      pstDb,
      "INSERT INTO chat_proj(id,proj_uid,name,stage,description,stages_json,created_ms,updated_ms) "
      "VALUES(43430,'proj_rc5_43430','RC5','S4','','[]',1700000000000,1700000000000);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,bind_epoch,created_ms,"
      "updated_ms) VALUES(88404,'bot_rc5_88404',43430,'Core2',"
      "'dev_primary-mac-01_8b3f11e1',1,1700000000000,1700000000000);"
      "INSERT INTO chat_bot_device_binding(bot_id,device_id,vendor,updated_ms) "
      "VALUES(88404,'dev_primary-mac-01_8b3f11e1','agy',1700000000000);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
      "VALUES(98361,'conv_rc5_98361',43430,'dm_human','RC5DM',1700000000000,1700000000000);"
      "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES(98361,88404,1700000000000);");
}

static void assert_rpc_turn_uid(dm_in const char *pcJson, dm_out char *pcUidOut,
                                dm_in size_t uUidCap, dm_out int64 *pi64TurnOut)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 0u, &iErr);
  const dm_json_val_t *pstR = NULL;
  const char *pcU = NULL;

  T_CHECK((DM_OK == iErr) && (NULL != pstDoc));
  pstR = dm_json_doc_root(pstDoc);
  T_CHECK(NULL != pstR);
  pcU = dm_json_str(pstR, "/turn_uid", "");
  T_CHECK(strlen(pcU) >= 67u);
  T_CHECK(0 == strncmp(pcU, "dev_primary-mac-01_8b3f11e1:43430:98361:", 39u));
  bf_str_copy(pcUidOut, uUidCap, pcU);
  if (NULL != pi64TurnOut)
    *pi64TurnOut = dm_json_int(pstR, "/turn_id", 0);
  dm_json_doc_free(pstDoc);
}

static void assert_history_long_uids(dm_in const char *pcHistJson, dm_in const char *pcExpectedUid)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcHistJson, strlen(pcHistJson), 0u, &iErr);
  const dm_json_val_t *pstR = NULL;
  bool_t bSawFed = DM_FALSE;
  bool_t bSawBotTurn = DM_FALSE;
  uint32 u32I = 0u;

  T_CHECK((DM_OK == iErr) && (NULL != pstDoc));
  pstR = dm_json_doc_root(pstDoc);
  T_CHECK(NULL != pstR);
  for (u32I = 0u; u32I < 8u; u32I++)
  {
    char acPtrTurn[64];
    char acPtrFed[64];
    const char *pcTurn = NULL;
    const char *pcFed = NULL;
    (void)snprintf(acPtrTurn, sizeof(acPtrTurn), "/items/%u/turn_uid", (unsigned)u32I);
    (void)snprintf(acPtrFed, sizeof(acPtrFed), "/items/%u/fed_turn_uid", (unsigned)u32I);
    pcTurn = dm_json_str(pstR, acPtrTurn, "");
    pcFed = dm_json_str(pstR, acPtrFed, "");
    if (0 == strcmp(pcFed, pcExpectedUid))
      bSawFed = DM_TRUE;
    if (0 == strcmp(pcTurn, pcExpectedUid))
      bSawBotTurn = DM_TRUE;
  }
  T_CHECK(DM_TRUE == bSawFed);
  T_CHECK(DM_TRUE == bSawBotTurn);
  dm_json_doc_free(pstDoc);
}

static void test_long_turn_uid_128_and_5913_fail_closed(void)
{
  static const char s_acDev[] = "dev_primary-mac-01_8b3f11e1";
  char acDir[320];
  char acDb[384];
  char acTurn1Uid[128] = "";
  char acTurn2Uid[128] = "";
  char acTurn3Uid[128] = "";
  char acClip63[64];
  char acReq[384];
  int64 i64Turn1 = 0;
  int64 i64Turn2 = 0;
  int64 i64Turn3 = 0;
  bf_svc_sync_opt_st stSyncOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_biz_chat_hooks_st stChatHooks;
  bf_push_presence_st stPres;
  sync_probe_st stDbP;
  wait_id_st stId;
  wait_rpc_st stRpc;

  make_tmp_db(acDir, sizeof(acDir), acDb, sizeof(acDb));
  memset(&g_stHook, 0, sizeof(g_stHook));

  dm_set_init_phase(DM_TRUE);
  T_CHECK(DM_OK == dm_db_open(acDb));
  bf_svc_push_set_mono_ms(900000u);
  T_CHECK(DM_OK == bf_svc_push_init(NULL));
  T_CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = s_acDev;
  stSyncOpt.u32DebounceMs = 50u;
  T_CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  T_CHECK(DM_OK == bf_svc_sync_transport_start(0u, NULL));
  T_CHECK(DM_OK == bf_biz_workspace_init(NULL));
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = s_acDev;
  stChatHooks.pfIsDeviceOnline = hook_dev_online;
  stChatHooks.pfOnDispatch = hook_on_dispatch;
  stChatHooks.pfPushEmit = hook_on_push;
  T_CHECK(DM_OK == bf_biz_chat_init(&stChatHooks));
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = s_acDev;
  stRpcOpt.pcAuthToken = "tok_rc5";
  T_CHECK(DM_OK == bf_api_local_rpc_init(&stRpcOpt));
  dm_set_init_phase(DM_FALSE);

  memset(&stDbP, 0, sizeof(stDbP));
  stDbP.iPending = 1;
  T_CHECK(DM_OK == dm_db_submit(seed_rc5_long_uid_job, on_db_done, &stDbP));
  pump(&stDbP.iPending);
  T_CHECK(DM_OK == stDbP.iRc);
  bf_chat__cache_upsert(88404, "bot_rc5_88404", 43430, s_acDev, 1, "agy");
  bf_chat__conv_cache_upsert(98361, "conv_rc5_98361");

  /* 1) 5910 ACK + presence carry full 67B+ turn_uid with 0 truncation */
  (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":98361,\"bot_id\":88404,\"text\":\"rc5 67b\"}");
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_OK == stRpc.iRc);
  assert_rpc_turn_uid(stRpc.acJson, acTurn1Uid, sizeof(acTurn1Uid), &i64Turn1);
  T_CHECK(i64Turn1 > 0);
  T_CHECK(0 == strcmp(acTurn1Uid, g_stHook.acLastTurnUID));

  /* 2) Finish turn 1 & verify 5911 history preserves full 67B+ turn_uid and fed_turn_uid */
  memset(&stId, 0, sizeof(stId));
  stId.iPending = 1;
  T_CHECK(DM_OK ==
          bf_chat_turn_finish(i64Turn1, 98361, 88404, "reply rc5 1", "{}", "done", on_id, &stId));
  pump(&stId.iPending);
  T_CHECK(DM_OK == stId.iRc);

  (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":98361,\"limit\":20}");
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_OK == stRpc.iRc);
  assert_history_long_uids(stRpc.acJson, acTurn1Uid);

  /* 3) 5913 with 63B clipped prefix OR bogus unknown target_turn_uid MUST fail closed (DM_BUSY) */
  memcpy(acClip63, acTurn1Uid, 63u);
  acClip63[63] = '\0';
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":98361,\"bot_id\":88404,\"target_turn_uid\":\"%s\"}", acClip63);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_BUSY == stRpc.iRc);

  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"conv_id\":98361,\"bot_id\":88404,\"target_turn_uid\":"
      "\"dev_primary-mac-01_8b3f11e1:43430:98361:00000000-0000-0000-0000-000000000000\"}");
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_BUSY == stRpc.iRc);

  /* 4) 5913 with exact latest 67B+ target_turn_uid succeeds (DM_OK) with full-length ACK */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":98361,\"bot_id\":88404,\"target_turn_uid\":\"%s\"}", acTurn1Uid);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_OK == stRpc.iRc);
  assert_rpc_turn_uid(stRpc.acJson, acTurn2Uid, sizeof(acTurn2Uid), &i64Turn2);
  T_CHECK(i64Turn2 > i64Turn1);
  T_CHECK(0 == strcmp(acTurn2Uid, g_stHook.acLastTurnUID));
  T_CHECK(0 != strcmp(acTurn2Uid, acTurn1Uid));
  memset(&stPres, 0, sizeof(stPres));
  T_CHECK(DM_OK == push_presence_get(88404, &stPres));
  T_CHECK(0 == strcmp(stPres.acActiveTurnUID, acTurn2Uid));

  memset(&stId, 0, sizeof(stId));
  stId.iPending = 1;
  T_CHECK(DM_OK ==
          bf_chat_turn_finish(i64Turn2, 98361, 88404, "reply rc5 2", "{}", "done", on_id, &stId));
  pump(&stId.iPending);
  T_CHECK(DM_OK == stId.iRc);

  /* 5) Once superseded, 5913 with old 67B+ target_turn_uid rejects (DM_BUSY) */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":98361,\"bot_id\":88404,\"target_turn_uid\":\"%s\"}", acTurn1Uid);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_BUSY == stRpc.iRc);

  /* 6) Unscoped 5913 with empty target_turn_uid still succeeds (DM_OK) */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":98361,\"bot_id\":88404,\"target_turn_uid\":\"\"}");
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  T_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_CONTINUE, acReq,
                                                   strlen(acReq), on_rpc, &stRpc));
  pump(&stRpc.iPending);
  T_CHECK(DM_OK == stRpc.iRc);
  assert_rpc_turn_uid(stRpc.acJson, acTurn3Uid, sizeof(acTurn3Uid), &i64Turn3);
  T_CHECK(i64Turn3 > i64Turn2);
  T_CHECK(0 == strcmp(acTurn3Uid, g_stHook.acLastTurnUID));

  memset(&stId, 0, sizeof(stId));
  stId.iPending = 1;
  T_CHECK(DM_OK ==
          bf_chat_turn_finish(i64Turn3, 98361, 88404, "reply rc5 3", "{}", "done", on_id, &stId));
  pump(&stId.iPending);
  T_CHECK(DM_OK == stId.iRc);

  bf_svc_sync_transport_stop();
  bf_api_local_rpc_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  memset(&g_stCluster, 0, sizeof(g_stCluster));
  (void)dm_fs_rm_rf(acDir);
  (void)printf("[PASS] TC-RC5-TURN-UID-128 67B+ round-trip (5910/5911/5913) & fail-closed\n");
}

int main(void)
{
  dm_set_loop_thread();
  dm_mem_tag_init();
  test_mailbox_mig11_sync_and_proxy();
  test_long_turn_uid_128_and_5913_fail_closed();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  T_CHECK(0 == dm_loop_close(dm_default_loop()));
  dm_mem_dump();
  T_CHECK(0u == dm_mem_leaked_bytes());
  (void)printf("[ALL PASS] test_bf638_w1a_chat_uid_mailbox (leaked_bytes=0)\n");
  return 0;
}
