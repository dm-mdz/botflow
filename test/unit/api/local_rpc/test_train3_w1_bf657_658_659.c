/**
 ******************************************************************************
 * @file    test_train3_w1_bf657_658_659.c
 * @brief   Train-3 W1-BE Slice B C11 unit tests:
 *          - TC-BF657-01..04: acLastChannelKind guard, dm_human unconditional
 *            origin refresh & stale arm clear, async_turn_open cross-proj
 *            dm_bot dual-reset (i64ConvID=0 & i64ProjID=0), non-member clamp.
 *          - TC-BF658-01..05: 7937/5377 Channel-2 device_id/exec_device_id
 *            catalog proxy, Primary hidden_model_keys overlay, offline fallback,
 *            anti-loop guard, TOPIC_ACCT catalog_models_updated peer push + DFX.
 *          - TC-BF659-01..02: Pre-main loopback ctor CRT+Win32 env sync and
 *            uniform 3-arg dm_os_getenv() in LAN + Sync transport.
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/catalog/bf_svc_catalog.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/adapter.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);
extern void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);
extern int sync_peer_register(dm_in const char *pcPeerID, dm_in const uint8 *pu8Ed25519PubOpt,
                              dm_in bool_t bAllowlisted, dm_in bf_sync_peer_tx_fn pfTx,
                              dm_io void *pvUser);
extern void sync_peer_set_authed(dm_in const char *pcPeerID, dm_in bool_t bAuthed);
extern uint32 bf__cluster_lan_ip_rank(dm_in const char *pcIp);
extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);
extern void bf_svc_push_sub_remove(dm_in dm_conn_id_t u64ConnID);

#define B_CHECK(expr)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(expr))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct dfx_cap
{
  bool_t bSawOriginGuard;
  bool_t bSawConvClamped;
  bool_t bSawProxyHit;
  bool_t bSawProxyFallback;
  bool_t bSawSyncLoopback;
} dfx_cap_st;

typedef struct async_open_cap
{
  bool_t bDone;
  int iRc;
  bf_chat_async_turn_open_out_st stOut;
} async_open_cap_st;

typedef struct rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[16384];
} rpc_cap_st;

typedef struct peer_mock_state
{
  uint32 u32RpcReqCount;
  uint32 u32StreamTxCount;
  uint16 u16LastStreamTopic;
  char acLastPeer[64];
  char acLastReqJson[512];
  char acLastStreamJson[1024];
  char acRemoteReply[8192];
  bool_t bAutoReply;
} peer_mock_state_st;

typedef struct ui_push_cap
{
  uint32 u32Count;
  uint16 u16LastTopic;
  char acLastJson[1024];
} ui_push_cap_st;

static dfx_cap_st g_stDfx;
static peer_mock_state_st g_stMock;
static ui_push_cap_st g_stUiPush;

static uint32 b__get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void b__put_u32_be(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static void b__dfx_sink(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvU)
{
  dfx_cap_st *pstC = (dfx_cap_st *)pvU;
  (void)eLevel;
  if ((NULL == pstC) || (NULL == pcLine))
  {
    return;
  }
  if (NULL != strstr(pcLine, "ASYNC_ORIGIN_GUARD"))
  {
    pstC->bSawOriginGuard = DM_TRUE;
  }
  if (NULL != strstr(pcLine, "ASYNC_WAKE_CONV_CLAMPED"))
  {
    pstC->bSawConvClamped = DM_TRUE;
  }
  if (NULL != strstr(pcLine, "CATALOG_PROXY_HIT"))
  {
    pstC->bSawProxyHit = DM_TRUE;
  }
  if (NULL != strstr(pcLine, "CATALOG_PROXY_FALLBACK"))
  {
    pstC->bSawProxyFallback = DM_TRUE;
  }
  if ((NULL != strstr(pcLine, "SYNC_TR_LISTEN")) && (NULL != strstr(pcLine, "bind=127.0.0.1")))
  {
    pstC->bSawSyncLoopback = DM_TRUE;
  }
}

static void b__drain_loop(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < 32u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void b__on_async_open(dm_in int iRc, dm_in const bf_chat_async_turn_open_out_st *pstOut,
                             dm_io void *pvU)
{
  async_open_cap_st *pstC = (async_open_cap_st *)pvU;
  pstC->iRc = iRc;
  if (NULL != pstOut)
  {
    pstC->stOut = *pstOut;
  }
  pstC->bDone = DM_TRUE;
}

static void b__wait_async_open(dm_in const async_open_cap_st *pstC)
{
  uint32 u32I = 0u;
  while ((DM_FALSE == pstC->bDone) && (u32I < 2000u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
    u32I++;
  }
  B_CHECK(DM_TRUE == pstC->bDone);
}

static void b__on_rpc(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  rpc_cap_st *pstC = (rpc_cap_st *)pvU;
  size_t uCopy = (uLen < sizeof(pstC->acJson)) ? uLen : (sizeof(pstC->acJson) - 1u);
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
  {
    memcpy(pstC->acJson, pcJson, uCopy);
  }
  pstC->acJson[uCopy] = '\0';
  pstC->bDone = DM_TRUE;
}

static void b__wait_rpc(dm_in const rpc_cap_st *pstC)
{
  uint32 u32I = 0u;
  while ((DM_FALSE == pstC->bDone) && (u32I < 2000u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
    u32I++;
  }
  B_CHECK(DM_TRUE == pstC->bDone);
}

static int b__mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                           dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvU)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  (void)pvU;

  if (u32Len < DM_FRAME_HEAD)
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
  {
    return DM_OK;
  }
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  if ((DM_FRAME_HEAD + u32PayLen) > u32Len)
  {
    return DM_OK;
  }

  if ((BF_CHAN_ID_RPC == u8ChanID) && (BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID) &&
      (u32PayLen >= 10u))
  {
    uint32 u32ReqID = b__get_u32_be(pu8Pay);
    uint32 u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
    size_t uReqJsonLen = (u32PayLen > u32Off) ? (size_t)(u32PayLen - u32Off) : 0u;
    size_t uCopy = (uReqJsonLen < sizeof(g_stMock.acLastReqJson))
                       ? uReqJsonLen
                       : (sizeof(g_stMock.acLastReqJson) - 1u);

    g_stMock.u32RpcReqCount++;
    bf_str_copy(g_stMock.acLastPeer, sizeof(g_stMock.acLastPeer), pcPeerID);
    if (uCopy > 0u)
    {
      memcpy(g_stMock.acLastReqJson, pu8Pay + u32Off, uCopy);
    }
    g_stMock.acLastReqJson[uCopy] = '\0';

    if (DM_TRUE == g_stMock.bAutoReply)
    {
      size_t uReplyLen = strlen(g_stMock.acRemoteReply);
      size_t uRespPayLen = 10u + uReplyLen;
      uint8 *pu8Resp = (uint8 *)dm_calloc_tag(1u, uRespPayLen, DM_MEM_TAG_SCENARIO);
      B_CHECK(NULL != pu8Resp);
      b__put_u32_be(pu8Resp, u32ReqID);
      b__put_u32_be(pu8Resp + 4u, (uint32)DM_OK);
      pu8Resp[8] = 0u;
      pu8Resp[9] = 0u;
      if (uReplyLen > 0u)
      {
        memcpy(pu8Resp + 10u, g_stMock.acRemoteReply, uReplyLen);
      }
      sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, pu8Resp, (uint32)uRespPayLen);
      dm_free_tag(pu8Resp);
    }
  }
  else if ((BF_CHAN_ID_RPC == u8ChanID) && (BF_SYNC_RPC_OP_STREAM_PUSH == stHead.u.stNotify.u16TopicID) &&
           (u32PayLen >= 10u))
  {
    uint16 u16Topic = (uint16)b__get_u32_be(pu8Pay + 4u);
    uint32 u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
    size_t uJsonLen = (u32PayLen > u32Off) ? (size_t)(u32PayLen - u32Off) : 0u;
    size_t uCopy = (uJsonLen < sizeof(g_stMock.acLastStreamJson))
                       ? uJsonLen
                       : (sizeof(g_stMock.acLastStreamJson) - 1u);
    g_stMock.u32StreamTxCount++;
    g_stMock.u16LastStreamTopic = u16Topic;
    if (uCopy > 0u)
    {
      memcpy(g_stMock.acLastStreamJson, pu8Pay + u32Off, uCopy);
    }
    g_stMock.acLastStreamJson[uCopy] = '\0';
  }
  return DM_OK;
}

static int b__mock_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                             dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvU)
{
  (void)pvU;
  if (BF_RPC_PEER_PUSH_SUB_CONN_ID == u64ConnID)
  {
    return bf__rpc_peer_push_on_local_emit(u16TopicID, (const char *)pvJson, u32Len);
  }
  if (1001ULL == u64ConnID)
  {
    size_t uCopy =
        (u32Len < sizeof(g_stUiPush.acLastJson)) ? u32Len : (sizeof(g_stUiPush.acLastJson) - 1u);
    g_stUiPush.u32Count++;
    g_stUiPush.u16LastTopic = u16TopicID;
    if ((NULL != pvJson) && (uCopy > 0u))
    {
      memcpy(g_stUiPush.acLastJson, pvJson, uCopy);
    }
    g_stUiPush.acLastJson[uCopy] = '\0';
  }
  return DM_OK;
}

static int b__mock_acp_dispatch(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                                dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                                dm_io void *pvUser)
{
  static const char s_acLocalVendors[] =
      "{\"vendors\":[{\"id\":\"agy\",\"models_live\":true}],\"models\":[{\"vendor\":\"agy\","
      "\"id\":\"local-model-1\",\"display_name\":\"Local 1\",\"context_window\":200000}]}";
  (void)u32Role;
  (void)u8Flags;
  (void)u32LinkID;
  (void)pcReqJson;
  (void)uReqLen;
  (void)pvUser;
  bf__rpc_emit_done(pfDone, pvDoneUser, DM_OK, s_acLocalVendors, sizeof(s_acLocalVendors) - 1u);
  return DM_OK;
}

typedef struct sql_job_ctx
{
  const char *pcSql;
  int64 i64Arg;
  bool_t bQuery;
  int64 i64Out;
  int iRc;
  bool_t bDone;
} sql_job_ctx_st;

static int b__sql_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_ctx_st *pstJ = (sql_job_ctx_st *)pvU;
  if (DM_FALSE == pstJ->bQuery)
  {
    return dm_db_exec(pstDb, pstJ->pcSql);
  }
  {
    dm_stmt_st *pstStmt = NULL;
    int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64Arg);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstJ->i64Out = dm_db_col_int64(pstStmt, 0);
      iRc = DM_OK;
    }
    else
    {
      iRc = DM_NOT_FOUND;
    }
    dm_db_finalize(pstStmt);
    return iRc;
  }
}

static void b__sql_done(dm_in int iRc, dm_io void *pvU)
{
  sql_job_ctx_st *pstJ = (sql_job_ctx_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->bDone = DM_TRUE;
}

static void b__exec_sql(dm_in const char *pcSql)
{
  sql_job_ctx_st stJ;
  uint32 u32I = 0u;
  memset(&stJ, 0, sizeof(stJ));
  stJ.pcSql = pcSql;
  B_CHECK(DM_OK == dm_db_submit(b__sql_job, b__sql_done, &stJ));
  while ((DM_FALSE == stJ.bDone) && (u32I < 2000u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
    u32I++;
  }
  B_CHECK((DM_TRUE == stJ.bDone) && (DM_OK == stJ.iRc));
}

static int64 b__query_i64(dm_in const char *pcSql, dm_in int64 i64Arg)
{
  sql_job_ctx_st stJ;
  uint32 u32I = 0u;
  memset(&stJ, 0, sizeof(stJ));
  stJ.pcSql = pcSql;
  stJ.i64Arg = i64Arg;
  stJ.bQuery = DM_TRUE;
  B_CHECK(DM_OK == dm_db_submit(b__sql_job, b__sql_done, &stJ));
  while ((DM_FALSE == stJ.bDone) && (u32I < 2000u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
    u32I++;
  }
  B_CHECK((DM_TRUE == stJ.bDone) && (DM_OK == stJ.iRc));
  return stJ.i64Out;
}

/* =========================== TC-BF659-01..02 =========================== */

static void test_bf659_loopback_ctor_and_dm_os_getenv(void)
{
  char acBuf[32];
  size_t uSz = sizeof(acBuf);
  const char *pcCrt = NULL;
  bf_svc_sync_opt_st stSyncOpt;
  bf_svc_sync_transport_hooks_st stHooks;
  uint16 u16Port = 0u;

  /* TC-BF659-01: Pre-main ctor synced BOTH dm_os_getenv AND CRT getenv to "1" */
  memset(acBuf, 0, sizeof(acBuf));
  B_CHECK(0 == dm_os_getenv("BOTFLOW_BIND_LOOPBACK", acBuf, &uSz));
  B_CHECK(0 == strcmp(acBuf, "1"));
  pcCrt = getenv("BOTFLOW_BIND_LOOPBACK");
  B_CHECK((NULL != pcCrt) && (0 == strcmp(pcCrt, "1")));

  /* TC-BF659-02: 3-arg dm_os_getenv drives LAN rank & Sync loopback bind */
  B_CHECK(2u == bf__cluster_lan_ip_rank("127.0.0.1"));
  memset(&g_stDfx, 0, sizeof(g_stDfx));
  bf_dfx_log_set_sink(b__dfx_sink, &g_stDfx);
  dm_set_init_phase(DM_TRUE);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_bf659_test";
  B_CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  dm_set_init_phase(DM_FALSE);
  memset(&stHooks, 0, sizeof(stHooks));
  B_CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
  u16Port = bf_svc_sync_transport_port();
  B_CHECK(u16Port > 0u);
  B_CHECK(DM_TRUE == g_stDfx.bSawSyncLoopback);
  bf_svc_sync_transport_stop();
  b__drain_loop();
  bf_svc_sync_fini();
  bf_dfx_log_set_sink(NULL, NULL);
  printf("  [PASS] TC-BF659-01..02: ctor CRT+Win32 sync & 3-arg dm_os_getenv loopback bind\n");
}

/* =========================== TC-BF657-01..04 =========================== */

static void test_bf657_origin_guard_and_clamp(dm_in const char *pcDbPath)
{
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_prompt_req_st stReq;
  bf_biz_chat_hooks_st stChatHooks;
  async_open_cap_st stCap;
  int64 i64TurnProj = 0;
  int64 i64TurnConv = 0;

  /* TC-BF657-01: dm_bot tool observe MUST NOT arm or pin dm_bot origin */
  memset(&g_stAcpMgr, 0, sizeof(g_stAcpMgr));
  g_stAcpMgr.bInited = DM_TRUE;
  g_stAcpMgr.u32NextSlotGen = 10u;
  g_stAcpMgr.u64NextRpcID = 100u;
  pstProc = &g_stAcpMgr.astProcs[0];
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->hProc = BF_PROC_H_INVALID;
  pstSlot = &g_stAcpMgr.astSlots[0];
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64BotID = 101;
  pstSlot->i64ConvID = 202;
  pstSlot->i64LastAsyncOriginConvID = 202;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "sess_bf657");
  bf_str_copy(pstSlot->acLastChannelKind, sizeof(pstSlot->acLastChannelKind), "dm_bot");

  memset(&g_stDfx, 0, sizeof(g_stDfx));
  bf_dfx_log_set_sink(b__dfx_sink, &g_stDfx);
  bf_acp__async_on_tool_observe(pstSlot, 202, "invoke_subagent");
  B_CHECK(DM_FALSE == pstSlot->bAsyncSubagentArmed);
  B_CHECK(0 == pstSlot->i64LastAsyncOriginConvID);
  B_CHECK(DM_TRUE == g_stDfx.bSawOriginGuard);

  /* TC-BF657-02: dm_human prompt start refreshes acLastChannelKind & clears stale cross-conv arm */
  pstSlot->bAsyncSubagentArmed = DM_TRUE;
  pstSlot->u64HeldAsyncPromptReqID = 777u;
  pstSlot->i64LastAsyncOriginConvID = 202;
  bf_str_copy(pstSlot->acLastChannelKind, sizeof(pstSlot->acLastChannelKind), "dm_bot");
  memset(&stReq, 0, sizeof(stReq));
  stReq.u32SlotID = 1u;
  stReq.i64ProjID = 1;
  stReq.i64ConvID = 101;
  stReq.i64BotID = 101;
  stReq.i64TurnID = 501;
  stReq.pcText = "hello human";
  stReq.pcConvKindOpt = "dm_human";
  (void)bf_acp_send_prompt(&stReq, NULL);
  B_CHECK(0 == strcmp(pstSlot->acLastChannelKind, "dm_human"));
  B_CHECK(101 == pstSlot->i64LastAsyncOriginConvID);
  B_CHECK(DM_FALSE == pstSlot->bAsyncSubagentArmed);
  B_CHECK(0u == pstSlot->u64HeldAsyncPromptReqID);
  bf_acp__async_reset_slot(pstSlot);
  memset(&g_stAcpMgr, 0, sizeof(g_stAcpMgr));

  /* TC-BF657-03 & TC-BF657-04: Real SQLite bf_chat_async_turn_open clamp + i64ProjID=0 reset */
  dm_set_init_phase(DM_TRUE);
  B_CHECK(DM_OK == dm_db_open(pcDbPath));
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  B_CHECK(DM_OK == bf_biz_chat_init(&stChatHooks));
  dm_set_init_phase(DM_FALSE);

  b__exec_sql(
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,created_ms,updated_ms) "
      "VALUES(10,'bot_u10',1,'DirectorMac',1000,1000);");
  b__exec_sql(
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,dissolved,created_ms,updated_ms) "
      "VALUES(100,'conv_u100',1,'dm_human','HumanP1',0,1000,2000),"
      "(200,'conv_u200',2,'dm_bot','BotCrossP2',0,1000,3000),"
      "(300,'conv_u300',1,'dm_human','NonMemberP1',0,1000,4000);");
  b__exec_sql("INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES(100,10,1000);");

  /* TC-BF657-03: cross-project dm_bot (conv 200, proj 2) -> clamped to conv 100 AND proj_id=1! */
  memset(&g_stDfx, 0, sizeof(g_stDfx));
  memset(&stCap, 0, sizeof(stCap));
  B_CHECK(DM_OK == bf_chat_async_turn_open(10, 200, "dev_bf657_local", b__on_async_open, &stCap));
  b__wait_async_open(&stCap);
  B_CHECK(DM_OK == stCap.iRc);
  B_CHECK(100 == stCap.stOut.i64ConvID);
  B_CHECK(stCap.stOut.i64TurnID > 0);
  B_CHECK(DM_TRUE == g_stDfx.bSawConvClamped);
  i64TurnProj = b__query_i64("SELECT proj_id FROM chat_turn WHERE id=?1;", stCap.stOut.i64TurnID);
  i64TurnConv = b__query_i64("SELECT conv_id FROM chat_turn WHERE id=?1;", stCap.stOut.i64TurnID);
  B_CHECK(1 == i64TurnProj);
  B_CHECK(100 == i64TurnConv);

  /* Close prior turn in DB + mailbox before TC-BF657-04 */
  b__exec_sql("UPDATE chat_turn SET status='done' WHERE bot_id=10;");
  bf_chat_mailbox_mark_idle(10, stCap.stOut.i64TurnID);

  /* TC-BF657-04a: non-member dm_human (conv 300) -> clamped to member dm_human (conv 100) */
  memset(&stCap, 0, sizeof(stCap));
  B_CHECK(DM_OK == bf_chat_async_turn_open(10, 300, "dev_bf657_local", b__on_async_open, &stCap));
  b__wait_async_open(&stCap);
  B_CHECK(DM_OK == stCap.iRc);
  B_CHECK(100 == stCap.stOut.i64ConvID);
  b__exec_sql("UPDATE chat_turn SET status='done' WHERE bot_id=10;");
  bf_chat_mailbox_mark_idle(10, stCap.stOut.i64TurnID);

  /* TC-BF657-04b: valid member same-project dm_human (conv 100) -> kept as-is */
  memset(&stCap, 0, sizeof(stCap));
  B_CHECK(DM_OK == bf_chat_async_turn_open(10, 100, "dev_bf657_local", b__on_async_open, &stCap));
  b__wait_async_open(&stCap);
  B_CHECK(DM_OK == stCap.iRc);
  B_CHECK(100 == stCap.stOut.i64ConvID);
  b__exec_sql("UPDATE chat_turn SET status='done' WHERE bot_id=10;");
  bf_chat_mailbox_mark_idle(10, stCap.stOut.i64TurnID);

  bf_biz_chat_fini();
  dm_db_close();
  b__drain_loop();
  bf_dfx_log_set_sink(NULL, NULL);
  printf("  [PASS] TC-BF657-01..04: dm_bot guard, dm_human refresh, cross-proj i64ProjID=0 reset\n");
}

/* =========================== TC-BF658-01..05 =========================== */

static void test_bf658_catalog_proxy_and_push(dm_in const char *pcDbPath)
{
  bf_svc_sync_opt_st stSyncOpt;
  bf_svc_sync_transport_hooks_st stHooks;
  bf_svc_push_hooks_st stPushHooks;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_cat_runtime_model_st stLocalM;
  const char *apcHidden[1] = {"agy:hidden-on-primary"};
  rpc_cap_st stCap;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int iErr = DM_OK;

  memset(&g_stDfx, 0, sizeof(g_stDfx));
  memset(&g_stMock, 0, sizeof(g_stMock));
  memset(&g_stUiPush, 0, sizeof(g_stUiPush));
  bf_dfx_log_set_sink(b__dfx_sink, &g_stDfx);

  dm_set_init_phase(DM_TRUE);
  B_CHECK(DM_OK == dm_db_open(pcDbPath));
  B_CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = b__mock_push_send;
  B_CHECK(DM_OK == bf_svc_push_init(&stPushHooks));
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_primary_local";
  B_CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_primary_local";
  stClOpt.pcLocalName = "PrimaryMac";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  B_CHECK(DM_OK == bf_biz_cluster_init(&stClOpt));
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_primary_local";
  stRpcOpt.pfAcpDispatch = b__mock_acp_dispatch;
  B_CHECK(DM_OK == bf_api_local_rpc_init(&stRpcOpt));
  B_CHECK(DM_OK == bf_svc_push_register_hooks(&stPushHooks));
  dm_set_init_phase(DM_FALSE);

  memset(&stHooks, 0, sizeof(stHooks));
  B_CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
  B_CHECK(DM_OK == sync_peer_register("dev_desktop-win-01_remote", NULL, DM_TRUE, b__mock_peer_tx, NULL));
  sync_peer_set_authed("dev_desktop-win-01_remote", DM_TRUE);

  memset(&stLocalM, 0, sizeof(stLocalM));
  bf_str_copy(stLocalM.acModelID, sizeof(stLocalM.acModelID), "primary-mac-model");
  bf_str_copy(stLocalM.acDisplayName, sizeof(stLocalM.acDisplayName), "Primary Mac Model");
  stLocalM.u32ContextWindow = 200000u;
  B_CHECK(DM_OK == catalog_runtime_models_set("agy", "primary-mac-model", &stLocalM, 1u));
  B_CHECK(DM_OK == catalog_hidden_models_set(apcHidden, 1u, NULL, NULL));

  /* TC-BF658-01: 7937 device_id -> Channel-2 peer_proxy + Primary hidden_model_keys overlay */
  g_stMock.bAutoReply = DM_TRUE;
  bf_str_copy(g_stMock.acRemoteReply, sizeof(g_stMock.acRemoteReply),
              "{\"vendors\":[{\"id\":\"agy\",\"models_live\":true}],"
              "\"models\":[{\"vendor\":\"agy\",\"id\":\"desktop-win-01-model-23\","
              "\"display_name\":\"desktop-win-01 23\",\"context_window\":1000000}],"
              "\"hidden_model_keys\":[\"agy:stale-follower-hidden\"],"
              "\"device_id\":\"dev_desktop-win-01_remote\",\"catalog_source\":\"local\"}");
  memset(&stCap, 0, sizeof(stCap));
  B_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(
                       DM_ROLE_UI, 0u, BF_RPC_CATALOG_LIST,
                       "{\"device_id\":\"dev_desktop-win-01_remote\"}",
                       strlen("{\"device_id\":\"dev_desktop-win-01_remote\"}"), b__on_rpc, &stCap));
  b__wait_rpc(&stCap);
  B_CHECK(DM_OK == stCap.iRc);
  B_CHECK(1u == g_stMock.u32RpcReqCount);
  B_CHECK(0 == strcmp(g_stMock.acLastReqJson, "{\"_no_proxy\":true}"));
  B_CHECK(DM_TRUE == g_stDfx.bSawProxyHit);
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 65536u, &iErr);
  B_CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/device_id", ""), "dev_desktop-win-01_remote"));
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/target_device_id", ""), "dev_desktop-win-01_remote"));
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/catalog_source", ""), "peer_proxy"));
  B_CHECK(DM_FALSE == dm_json_bool(pstR, "/target_offline", DM_TRUE));
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/models/0/id", ""), "desktop-win-01-model-23"));
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/hidden_model_keys/0", ""), "agy:hidden-on-primary"));
  B_CHECK(NULL == strstr(stCap.acJson, "stale-follower-hidden"));
  dm_json_doc_free(pstDoc);

  /* TC-BF658-02: 7937 exec_device_id offline -> primary_fallback + target_offline=true + DFX */
  memset(&stCap, 0, sizeof(stCap));
  B_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(
                       DM_ROLE_UI, 0u, BF_RPC_CATALOG_LIST,
                       "{\"exec_device_id\":\"dev_offline_node\"}",
                       strlen("{\"exec_device_id\":\"dev_offline_node\"}"), b__on_rpc, &stCap));
  b__wait_rpc(&stCap);
  B_CHECK(DM_OK == stCap.iRc);
  B_CHECK(DM_TRUE == g_stDfx.bSawProxyFallback);
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 65536u, &iErr);
  B_CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/device_id", ""), "dev_primary_local"));
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/target_device_id", ""), "dev_offline_node"));
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/catalog_source", ""), "primary_fallback"));
  B_CHECK(DM_TRUE == dm_json_bool(pstR, "/target_offline", DM_FALSE));
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/models/0/id", ""), "primary-mac-model"));
  dm_json_doc_free(pstDoc);

  /* TC-BF658-03: Anti-loop guard (_no_proxy=true & DM_ROLE_PEER) -> 0 outbound sync frames */
  g_stMock.u32RpcReqCount = 0u;
  memset(&stCap, 0, sizeof(stCap));
  B_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(
                       DM_ROLE_UI, 0u, BF_RPC_CATALOG_LIST,
                       "{\"device_id\":\"dev_desktop-win-01_remote\",\"_no_proxy\":true}",
                       strlen("{\"device_id\":\"dev_desktop-win-01_remote\",\"_no_proxy\":true}"),
                       b__on_rpc, &stCap));
  b__wait_rpc(&stCap);
  B_CHECK(DM_OK == stCap.iRc);
  B_CHECK(0u == g_stMock.u32RpcReqCount);
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 65536u, &iErr);
  B_CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/device_id", ""), "dev_primary_local"));
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/catalog_source", ""), "local"));
  dm_json_doc_free(pstDoc);

  /* TC-BF658-04: 5377 agent.vendor.list device_id -> Channel-2 peer_proxy */
  memset(&stCap, 0, sizeof(stCap));
  B_CHECK(DM_OK == bf_api_local_rpc_dispatch_async(
                       DM_ROLE_UI, 0u, BF_RPC_AGENT_VENDOR_LIST,
                       "{\"device_id\":\"dev_desktop-win-01_remote\"}",
                       strlen("{\"device_id\":\"dev_desktop-win-01_remote\"}"), b__on_rpc, &stCap));
  b__wait_rpc(&stCap);
  B_CHECK(DM_OK == stCap.iRc);
  B_CHECK(1u == g_stMock.u32RpcReqCount);
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 65536u, &iErr);
  B_CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/device_id", ""), "dev_desktop-win-01_remote"));
  B_CHECK(0 == strcmp(dm_json_str(pstR, "/catalog_source", ""), "peer_proxy"));
  B_CHECK(DM_FALSE == dm_json_bool(pstR, "/target_offline", DM_TRUE));
  dm_json_doc_free(pstDoc);

  /* TC-BF658-05: TOPIC_ACCT catalog_models_updated cross-node peer push TX + RX (0 loop) */
  B_CHECK(DM_OK == bf_svc_push_sub_add(1001ULL, (1u << BF_TOPIC_ACCT)));
  {
    static const char s_acOtherAcct[] = "{\"event\":\"quota_updated\",\"vendor\":\"agy\"}";
    static const char s_acLocalCat[] =
        "{\"event\":\"catalog_models_updated\",\"vendor\":\"agy\","
        "\"device_id\":\"dev_primary_local\",\"model_count\":8}";
    static const char s_acRemoteCat[] =
        "{\"event\":\"catalog_models_updated\",\"vendor\":\"agy\","
        "\"device_id\":\"dev_desktop-win-01_remote\",\"model_count\":23,"
        "\"_bf_exec_dev\":\"dev_desktop-win-01_remote\"}";

    /* Non-catalog ACCT event must NOT be peer-forwarded */
    B_CHECK(DM_OK == push_emit((uint16)BF_TOPIC_ACCT, "acct.quota", s_acOtherAcct,
                               (uint32)(sizeof(s_acOtherAcct) - 1u)));
    B_CHECK(0u == g_stMock.u32StreamTxCount);

    /* Local catalog_models_updated MUST forward to authed peer */
    B_CHECK(DM_OK == push_emit((uint16)BF_TOPIC_ACCT, "catalog.models_updated", s_acLocalCat,
                               (uint32)(sizeof(s_acLocalCat) - 1u)));
    B_CHECK(1u == g_stMock.u32StreamTxCount);
    B_CHECK((uint16)BF_TOPIC_ACCT == g_stMock.u16LastStreamTopic);
    B_CHECK(NULL != strstr(g_stMock.acLastStreamJson, "\"model_count\":8"));

    /* Remote RX injects into local UI push subscriber without re-broadcasting to peers */
    g_stUiPush.u32Count = 0u;
    bf__rpc_peer_push_on_remote_rx("dev_desktop-win-01_remote", (uint16)BF_TOPIC_ACCT, s_acRemoteCat,
                                   (uint32)(sizeof(s_acRemoteCat) - 1u));
    B_CHECK(1u == g_stMock.u32StreamTxCount); /* zero loop */
    B_CHECK(1u == g_stUiPush.u32Count);
    B_CHECK((uint16)BF_TOPIC_ACCT == g_stUiPush.u16LastTopic);
    B_CHECK(NULL != strstr(g_stUiPush.acLastJson, "\"device_id\":\"dev_desktop-win-01_remote\""));
    B_CHECK(NULL != strstr(g_stUiPush.acLastJson, "\"model_count\":23"));
    B_CHECK(NULL == strstr(g_stUiPush.acLastJson, "_bf_"));
  }
  bf_svc_push_sub_remove(1001ULL);

  catalog_runtime_models_clear_vendor(NULL);
  catalog_hidden_models_set(NULL, 0u, NULL, NULL);
  bf_svc_sync_transport_stop();
  b__drain_loop();
  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  b__drain_loop();
  bf_dfx_log_set_sink(NULL, NULL);
  printf("  [PASS] TC-BF658-01..05: per-device catalog proxy, hidden overlay, offline fallback, push\n");
}

int main(void)
{
  char acTmpDir[256];
  char acDb1[320];
  char acDb2[320];
  size_t uTmpLen = sizeof(acTmpDir);

  memset(acTmpDir, 0, sizeof(acTmpDir));
  if ((0 != dm_os_tmpdir(acTmpDir, &uTmpLen)) || ('\0' == acTmpDir[0]))
  {
    bf_str_copy(acTmpDir, sizeof(acTmpDir), ".");
  }
  (void)snprintf(acDb1, sizeof(acDb1), "%s/bf_t3w1_sB_657.db", acTmpDir);
  (void)snprintf(acDb2, sizeof(acDb2), "%s/bf_t3w1_sB_658.db", acTmpDir);
  (void)remove(acDb1);
  (void)remove(acDb2);

  dm_set_loop_thread();
  printf("[test_train3_w1_bf657_658_659] start\n");
  test_bf659_loopback_ctor_and_dm_os_getenv();
  test_bf657_origin_guard_and_clamp(acDb1);
  test_bf658_catalog_proxy_and_push(acDb2);
  (void)dm_loop_close(dm_default_loop());

  (void)remove(acDb1);
  (void)remove(acDb2);
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    B_CHECK(0u == dm_mem_leaked_bytes());
  }
  printf("[test_train3_w1_bf657_658_659] ALL PASS (0B leaked)\n");
  return 0;
}
