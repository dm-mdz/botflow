/**
 ******************************************************************************
 * @file    test_bf638_w1b_decision_pause_uid.c
 * @brief   BF-638 W1-B 决策卡、暂停态四域迁移与 P0-14 持久化回归单测：
 *          1. P0-6 / P1-4: TOPIC_TODO 禁止裸整数 id/decision_id；6155 按 decision_uid CAS、
 *             Follower->Primary 代理 + wake、离线快拒；decision_expired 带齐 UID 字段；
 *          2. P2-2 / R-3 / P1-6: task_pause Migration #2 完整回填 bot|task|stage|project 四域，
 *             bf_task_is_*_paused 全真，bot 暂停触发 pfCancelActiveTurn，M3 sync 异构 ID 重映射；
 *          3. P0-14: 4KB answer_note、16KB desc + 4KB accept_criteria 跨 partial task_update
 *             零截断持久化、1KB pause.reason 持久化与读回 + 0 字节泄漏。
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/task/bf_biz_task.h"
#include "biz/task/bf_biz_task_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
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

extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);

#define T_CHECK(cond)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define T_CHECK_EQ(a, b)                                                                           \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,      \
                    (long long)_va, #b, (long long)_vb);                                           \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct push_cap_frame
{
  char acJson[8192];
} push_cap_frame_st;

static push_cap_frame_st g_astPush[64];
static uint32 g_u32PushCnt = 0u;
static int64 g_i64CancelledBot = 0;

static int tk__on_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                            dm_in const void *pvPayload, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)u16TopicID;
  (void)pvUser;
  if ((NULL != pvPayload) && (g_u32PushCnt < 64u))
  {
    size_t uCopy = (u32Len < sizeof(g_astPush[0].acJson)) ? (size_t)u32Len
                                                          : (sizeof(g_astPush[0].acJson) - 1u);
    memcpy(g_astPush[g_u32PushCnt].acJson, pvPayload, uCopy);
    g_astPush[g_u32PushCnt].acJson[uCopy] = '\0';
    g_u32PushCnt++;
  }
  return DM_OK;
}

static int64 tk__on_cancel_turn(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  g_i64CancelledBot = i64BotID;
  return 9001;
}

typedef struct tk_wait
{
  int iPending;
  int iRc;
  bf_task_create_res_st stCreate;
  bf_task_item_st stItem;
  bf_task_decision_create_res_st stDecCreate;
  bf_task_pause_res_st stPause;
  char acRpcJson[2048];
} tk_wait_st;

static void tk__wait(dm_in const tk_wait_st *pstW)
{
  int iLim = 0;
  while ((pstW->iPending > 0) && (iLim < 2000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  T_CHECK_EQ(pstW->iPending, 0);
}

static void tk__drain(void)
{
  int iI = 0;
  for (iI = 0; iI < 12; iI++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void tk__on_op(dm_in int iRc, dm_io void *pvU)
{
  tk_wait_st *pstW = (tk_wait_st *)pvU;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static void tk__on_create(dm_in int iRc, dm_in const bf_task_create_res_st *pstRes, dm_io void *pvU)
{
  tk_wait_st *pstW = (tk_wait_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stCreate = *pstRes;
  }
  pstW->iPending--;
}

static void tk__on_item(dm_in int iRc, dm_in const bf_task_item_st *pstItem, dm_io void *pvU)
{
  tk_wait_st *pstW = (tk_wait_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstItem)
  {
    pstW->stItem = *pstItem;
  }
  pstW->iPending--;
}

static void tk__on_dec_create(dm_in int iRc, dm_in const bf_task_decision_create_res_st *pstRes,
                              dm_io void *pvU)
{
  tk_wait_st *pstW = (tk_wait_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stDecCreate = *pstRes;
  }
  pstW->iPending--;
}

static void tk__on_pause(dm_in int iRc, dm_in const bf_task_pause_res_st *pstRes, dm_io void *pvU)
{
  tk_wait_st *pstW = (tk_wait_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stPause = *pstRes;
  }
  pstW->iPending--;
}

static void tk__on_rpc(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  tk_wait_st *pstW = (tk_wait_st *)pvU;
  size_t uCopy = (uLen < sizeof(pstW->acRpcJson)) ? uLen : (sizeof(pstW->acRpcJson) - 1u);
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
  {
    memcpy(pstW->acRpcJson, pcJson, uCopy);
  }
  pstW->acRpcJson[uCopy] = '\0';
  pstW->iPending--;
}

/* Channel 2 capture for Follower 6155 proxy + Primary wake verification */
static uint32 g_u32PeerReqCnt = 0u;
static uint32 g_u32PeerLastLink = 0u;
static uint32 g_u32WakeCnt = 0u;
static bool_t g_bLoopbackToPrimary = DM_FALSE;
static char g_acSyncDeltaCap[65536];

static uint32 tk__get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static int tk__mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                            dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;

  (void)pcPeerID;
  (void)pvUser;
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

  if ((BF_CHAN_ID_SYNC == u8ChanID) && (BF_SYNC_OP_DELTA == stHead.u.stNotify.u16TopicID))
  {
    size_t uCopy =
        (u32PayLen < sizeof(g_acSyncDeltaCap)) ? u32PayLen : (sizeof(g_acSyncDeltaCap) - 1u);
    memcpy(g_acSyncDeltaCap, pu8Pay, uCopy);
    g_acSyncDeltaCap[uCopy] = '\0';
    return DM_OK;
  }

  if ((BF_CHAN_ID_RPC != u8ChanID) || (u32PayLen < 10u))
  {
    return DM_OK;
  }
  if (BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID)
  {
    uint32 u32ReqID = tk__get_u32_be(pu8Pay);
    uint32 u32LinkID = tk__get_u32_be(pu8Pay + 4u);
    uint8 u8SL = pu8Pay[8];
    uint8 u8DL = pu8Pay[9];
    uint32 u32Off = 10u + (uint32)u8SL + (uint32)u8DL;
    if (u32Off > u32PayLen)
    {
      return DM_OK;
    }
    if (BF_RPC_DEV_SEC_TODO_PROXY_ANSWER == u32LinkID)
    {
      g_u32WakeCnt++;
      return DM_OK;
    }
    g_u32PeerReqCnt++;
    g_u32PeerLastLink = u32LinkID;
    if (DM_TRUE == g_bLoopbackToPrimary)
    {
      bf_cluster_role_et eSaved = g_stCluster.stStatus.eRole;
      g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
      bf_str_copy(g_stCluster.stStatus.acLocalDeviceID,
                  sizeof(g_stCluster.stStatus.acLocalDeviceID), "dev-primary");
      bf_str_copy(g_stLocalRpc.acLocalDeviceID, sizeof(g_stLocalRpc.acLocalDeviceID),
                  "dev-primary");
      bf_api_local_rpc_on_peer_req("dev-follower", u32ReqID, u32LinkID, stHead.u8Flag,
                                   (const char *)(pu8Pay + u32Off), (size_t)(u32PayLen - u32Off),
                                   NULL);
      g_stCluster.stStatus.eRole = eSaved;
      bf_str_copy(g_stCluster.stStatus.acLocalDeviceID,
                  sizeof(g_stCluster.stStatus.acLocalDeviceID), "dev-follower");
      bf_str_copy(g_stLocalRpc.acLocalDeviceID, sizeof(g_stLocalRpc.acLocalDeviceID),
                  "dev-follower");
    }
  }
  else if (BF_SYNC_RPC_OP_RESP == stHead.u.stNotify.u16TopicID)
  {
    sync__rpc_on_frame("dev-primary", BF_SYNC_RPC_OP_RESP, 0u, pu8Pay, u32PayLen);
  }
  return DM_OK;
}

typedef struct db_str_query
{
  const char *pcSql;
  int64 i64Arg;
  const char *pcArg;
  char *pcOut;
  size_t uCap;
  int iPending;
} db_str_query_st;

static int tk__db_str_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  db_str_query_st *pstQ = (db_str_query_st *)pvU;
  dm_stmt_st *pstS = NULL;
  if (DM_OK == dm_db_prep(pstDb, pstQ->pcSql, &pstS))
  {
    if (NULL != pstQ->pcArg)
    {
      (void)dm_db_bind_text(pstS, 1, pstQ->pcArg, -1);
    }
    else if (pstQ->i64Arg > 0)
    {
      (void)dm_db_bind_int64(pstS, 1, pstQ->i64Arg);
    }
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcV = dm_db_col_text(pstS, 0);
      size_t uL = (NULL != pcV) ? strlen(pcV) : 0u;
      if (uL >= pstQ->uCap)
      {
        uL = pstQ->uCap - 1u;
      }
      if (uL > 0u)
      {
        memcpy(pstQ->pcOut, pcV, uL);
      }
      pstQ->pcOut[uL] = '\0';
    }
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static void tk__db_str_done(dm_in int iRc, dm_io void *pvU)
{
  db_str_query_st *pstQ = (db_str_query_st *)pvU;
  (void)iRc;
  pstQ->iPending--;
}

static void tk__query_str(dm_in const char *pcSql, dm_in int64 i64Arg, dm_in const char *pcArg,
                          dm_out char *pcOut, dm_in size_t uCap)
{
  db_str_query_st stQ;
  memset(&stQ, 0, sizeof(stQ));
  pcOut[0] = '\0';
  stQ.pcSql = pcSql;
  stQ.i64Arg = i64Arg;
  stQ.pcArg = pcArg;
  stQ.pcOut = pcOut;
  stQ.uCap = uCap;
  stQ.iPending = 1;
  T_CHECK_EQ(dm_db_submit(tk__db_str_job, tk__db_str_done, &stQ), DM_OK);
  while (stQ.iPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

typedef struct db_exec_job
{
  const char *pcSql;
  int iPending;
} db_exec_job_st;

static int tk__db_exec_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  db_exec_job_st *pstJ = (db_exec_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static void tk__db_exec_done(dm_in int iRc, dm_io void *pvU)
{
  db_exec_job_st *pstJ = (db_exec_job_st *)pvU;
  T_CHECK_EQ(iRc, DM_OK);
  pstJ->iPending--;
}

static void tk__exec_sql(dm_in const char *pcSql)
{
  db_exec_job_st stJ = {pcSql, 1};
  T_CHECK_EQ(dm_db_submit(tk__db_exec_fn, tk__db_exec_done, &stJ), DM_OK);
  while (stJ.iPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void tk__sync_flush_done(dm_in int iRc, dm_io void *pvU)
{
  int *piPend = (int *)pvU;
  (void)iRc;
  (*piPend)--;
}

typedef struct sync_apply_job
{
  const char *pcDelta;
  int iPending;
} sync_apply_job_st;

static int tk__sync_apply_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sync_apply_job_st *pstA = (sync_apply_job_st *)pvU;
  return sync_apply_delta_frame(pstDb, "dev-primary", pstA->pcDelta, strlen(pstA->pcDelta));
}

static void tk__sync_apply_done(dm_in int iRc, dm_io void *pvU)
{
  sync_apply_job_st *pstA = (sync_apply_job_st *)pvU;
  T_CHECK_EQ(iRc, DM_OK);
  pstA->iPending--;
}

static void tk__make_tmpdir(dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8R[4];

  memset(acTmp, 0, sizeof(acTmp));
  T_CHECK_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8R, 0, sizeof(au8R));
  T_CHECK_EQ(dm_crypto_random(au8R, sizeof(au8R)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf638_w1b_tk_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8R[0], (unsigned)au8R[1], (unsigned)au8R[2],
                 (unsigned)au8R[3]);
  T_CHECK_EQ(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

int main(void)
{
  char acDir[512];
  char acDb[576];
  bf_svc_push_hooks_st stPushHooks;
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_biz_task_hooks_st stHooks;
  tk_wait_st stW;

  tk__make_tmpdir(acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/w1b_tk.db", acDir);

  T_CHECK_EQ(dm_db_open(acDb), DM_OK);
  dm_set_init_phase(DM_TRUE);
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = tk__on_push_send;
  T_CHECK_EQ(bf_svc_push_init(&stPushHooks), DM_OK);
  T_CHECK_EQ(bf_svc_push_sub_add(1u, 0xFFFFFFFFu), DM_OK);
  T_CHECK_EQ(bf_svc_sec_init(NULL), DM_OK);

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev-primary";
  T_CHECK_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  {
    bf_svc_sync_transport_hooks_st stTrH;
    memset(&stTrH, 0, sizeof(stTrH));
    stTrH.pfOnRpcReq = bf_api_local_rpc_on_peer_req;
    T_CHECK_EQ(bf_svc_sync_transport_start(0u, &stTrH), DM_OK);
  }

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev-primary";
  stClOpt.pcLocalName = "primary-mac";
  T_CHECK_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  T_CHECK_EQ(bf_biz_chat_init(NULL), DM_OK);
  T_CHECK_EQ(bf_biz_workspace_init(NULL), DM_OK);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfCancelActiveTurn = tk__on_cancel_turn;
  T_CHECK_EQ(bf_biz_task_init(&stHooks), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcDataDir = acDir;
  stRpcOpt.pcLocalDeviceID = "dev-primary";
  T_CHECK_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  T_CHECK_EQ(bf_svc_push_register_hooks(&stPushHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Seed chat_proj / chat_bot / chat_conv with known UIDs */
  tk__exec_sql("INSERT INTO chat_proj(id, proj_uid, name, created_ms, updated_ms) "
               "VALUES(10, 'prj_w1b_10', 'W1BProj', 1000, 1000);"
               "INSERT INTO chat_bot(id, bot_uid, proj_id, name, created_ms, updated_ms) "
               "VALUES(20, 'bot_w1b_20', 10, 'Worker20', 1000, 1000);"
               "INSERT INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, updated_ms) "
               "VALUES(30, 'cnv_w1b_30', 10, 'dm_human', 'DM30', 1000, 1000);");

  /* ===== 1. P0-6 & P1-4: Decision TOPIC_TODO omits raw id/decision_id; CAS + 4KB note ===== */
  g_u32PushCnt = 0u;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  {
    bf_task_decision_create_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = 10;
    stReq.i64ConvID = 30;
    stReq.i64BotID = 20;
    stReq.pcTitle = "Deploy v2?";
    stReq.pcContextText = "Ready";
    stReq.bRequired = DM_TRUE;
    T_CHECK_EQ(bf_task_decision_create(&stReq, tk__on_dec_create, &stW), DM_OK);
    tk__wait(&stW);
  }
  T_CHECK_EQ(stW.iRc, DM_OK);
  T_CHECK('\0' != stW.stDecCreate.acDecisionUID[0]);
  {
    uint32 u32I = 0u;
    bool_t bSawTodo = DM_FALSE;
    for (u32I = 0u; u32I < g_u32PushCnt; u32I++)
    {
      if (NULL != strstr(g_astPush[u32I].acJson, "decision_todo_open"))
      {
        bSawTodo = DM_TRUE;
        T_CHECK(NULL != strstr(g_astPush[u32I].acJson, stW.stDecCreate.acDecisionUID));
        T_CHECK(NULL == strstr(g_astPush[u32I].acJson, "\"decision_id\""));
        T_CHECK(NULL == strstr(g_astPush[u32I].acJson, "\"id\":"));
      }
    }
    T_CHECK(DM_TRUE == bSawTodo);
  }

  /* P0-14: 4KB answer_note persisted in full via 6155 CAS by decision_uid */
  {
    char acDecUid[BF_TASK_UID_CAP];
    char *pcNote4K = (char *)dm_malloc_tag(4097u, DM_MEM_TAG_SCENARIO);
    char *pcDbNote = (char *)dm_malloc_tag(4097u, DM_MEM_TAG_SCENARIO);
    T_CHECK((NULL != pcNote4K) && (NULL != pcDbNote));
    bf_str_copy(acDecUid, sizeof(acDecUid), stW.stDecCreate.acDecisionUID);
    memset(pcNote4K, 'N', 4096u);
    pcNote4K[4096] = '\0';

    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    T_CHECK_EQ(bf_task_decision_answer(acDecUid, "approve", pcNote4K, tk__on_op, &stW), DM_OK);
    tk__wait(&stW);
    T_CHECK_EQ(stW.iRc, DM_OK);

    /* Second CAS on same decision_uid MUST fail with BF_TASK_E_DECISION_CLOSED */
    stW.iPending = 1;
    T_CHECK_EQ(bf_task_decision_answer(acDecUid, "reject", "dup", tk__on_op, &stW), DM_OK);
    tk__wait(&stW);
    T_CHECK_EQ(stW.iRc, BF_TASK_E_DECISION_CLOSED);

    tk__query_str("SELECT answer_note FROM task_decision WHERE decision_uid=?1;", 0, acDecUid,
                  pcDbNote, 4097u);
    T_CHECK_EQ((int64)strlen(pcDbNote), 4096);
    dm_free_tag(pcNote4K);
    dm_free_tag(pcDbNote);
  }

  /* ===== 2. Follower 6155 proxy + wake & offline fail-fast ===== */
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  {
    bf_task_decision_create_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = 10;
    stReq.i64ConvID = 30;
    stReq.i64BotID = 20;
    stReq.pcTitle = "Follower proxy decision";
    stReq.bRequired = DM_TRUE;
    T_CHECK_EQ(bf_task_decision_create(&stReq, tk__on_dec_create, &stW), DM_OK);
    tk__wait(&stW);
  }
  T_CHECK_EQ(stW.iRc, DM_OK);
  /* Mark origin_device_id on its M4 todo & reload M4 memory cache so Primary wakes remote origin */
  {
    char acSql[256];
    (void)snprintf(
        acSql, sizeof(acSql),
        "UPDATE sec_gate_pending SET origin_device_id='dev-origin-x' WHERE todo_id='%s';",
        stW.stDecCreate.acM4TodoID);
    tk__exec_sql(acSql);
    bf_svc_sec_fini();
    dm_set_init_phase(DM_TRUE);
    T_CHECK_EQ(bf_svc_sec_init(NULL), DM_OK);
    dm_set_init_phase(DM_FALSE);
  }
  bf_str_copy(g_stCluster.stStatus.acLocalDeviceID, sizeof(g_stCluster.stStatus.acLocalDeviceID),
              "dev-follower");
  bf_str_copy(g_stLocalRpc.acLocalDeviceID, sizeof(g_stLocalRpc.acLocalDeviceID), "dev-follower");
  bf_str_copy(g_stSync.acLocalDevID, sizeof(g_stSync.acLocalDevID), "dev-follower");
  T_CHECK_EQ(sync_peer_register("dev-primary", NULL, DM_TRUE, tk__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-primary", DM_TRUE);
  T_CHECK_EQ(sync_peer_register("dev-follower", NULL, DM_TRUE, tk__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-follower", DM_TRUE);
  T_CHECK_EQ(sync_peer_register("dev-origin-x", NULL, DM_TRUE, tk__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-origin-x", DM_TRUE);

  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev-primary");
  bf_svc_sync_set_epoch(1u, DM_FALSE);
  bf_svc_sync_set_primary("dev-primary");
  g_u32PeerReqCnt = 0u;
  g_u32WakeCnt = 0u;
  g_bLoopbackToPrimary = DM_TRUE;
  {
    char acReq[256];
    tk_wait_st stRpcW;
    memset(&stRpcW, 0, sizeof(stRpcW));
    stRpcW.iPending = 1;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"decision_uid\":\"%s\",\"opt\":\"approve\",\"note\":\"ok\"}",
                   stW.stDecCreate.acDecisionUID);
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TASK_DECISION_ANSWER, acReq,
                                          strlen(acReq), tk__on_rpc, &stRpcW);
    tk__wait(&stRpcW);
    T_CHECK_EQ(stRpcW.iRc, DM_OK);
    T_CHECK_EQ(g_u32PeerReqCnt, 1u);
    T_CHECK_EQ(g_u32PeerLastLink, BF_RPC_TASK_DECISION_ANSWER);
    T_CHECK(g_u32WakeCnt >= 1u);
  }

  /* Offline Primary -> Follower 6155 fails fast with BF_CLUSTER_E_DEVICE_OFFLINE */
  sync_peer_disconnect("dev-primary");
  {
    tk_wait_st stRpcW;
    const char *pcReq = "{\"decision_uid\":\"dec_any\",\"opt\":\"approve\"}";
    memset(&stRpcW, 0, sizeof(stRpcW));
    stRpcW.iPending = 1;
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TASK_DECISION_ANSWER, pcReq,
                                          strlen(pcReq), tk__on_rpc, &stRpcW);
    tk__wait(&stRpcW);
    T_CHECK_EQ(stRpcW.iRc, BF_CLUSTER_E_DEVICE_OFFLINE);
  }
  /* Restore Primary role */
  bf_str_copy(g_stCluster.stStatus.acLocalDeviceID, sizeof(g_stCluster.stStatus.acLocalDeviceID),
              "dev-primary");
  bf_str_copy(g_stLocalRpc.acLocalDeviceID, sizeof(g_stLocalRpc.acLocalDeviceID), "dev-primary");
  bf_str_copy(g_stSync.acLocalDevID, sizeof(g_stSync.acLocalDevID), "dev-primary");
  g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  g_bLoopbackToPrimary = DM_FALSE;

  /* ===== 3. decision_expired carries decision_uid/m4_todo_id/proj_uid/conv_uid/bot_uid ===== */
  g_u32PushCnt = 0u;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  {
    bf_task_decision_create_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.i64ProjID = 10;
    stReq.i64ConvID = 30;
    stReq.i64BotID = 20;
    stReq.pcTitle = "Expire me";
    stReq.u32ExpireSec = 1u;
    T_CHECK_EQ(bf_task_decision_create(&stReq, tk__on_dec_create, &stW), DM_OK);
    tk__wait(&stW);
  }
  T_CHECK_EQ(stW.iRc, DM_OK);
  g_u32PushCnt = 0u;
  stW.iPending = 1;
  T_CHECK_EQ(bf_task_decision_sweep_expired(stW.stDecCreate.i64ExpireMs + 5000LL, tk__on_op, &stW),
             DM_OK);
  tk__wait(&stW);
  T_CHECK_EQ(stW.iRc, DM_OK);
  {
    uint32 u32I = 0u;
    bool_t bSawExp = DM_FALSE;
    for (u32I = 0u; u32I < g_u32PushCnt; u32I++)
    {
      if (NULL != strstr(g_astPush[u32I].acJson, "decision_expired"))
      {
        bSawExp = DM_TRUE;
        T_CHECK(NULL != strstr(g_astPush[u32I].acJson, stW.stDecCreate.acDecisionUID));
        T_CHECK(NULL != strstr(g_astPush[u32I].acJson, "prj_w1b_10"));
        T_CHECK(NULL != strstr(g_astPush[u32I].acJson, "cnv_w1b_30"));
        T_CHECK(NULL != strstr(g_astPush[u32I].acJson, "bot_w1b_20"));
      }
    }
    T_CHECK(DM_TRUE == bSawExp);
  }

  /* ===== 4. P0-14: 16KB desc + 4KB accept_criteria preserved across partial task_update ===== */
  {
    char *pcDesc16K = (char *)dm_malloc_tag(BF_TASK_DESC_MAX + 1u, DM_MEM_TAG_SCENARIO);
    char *pcCrit4K = (char *)dm_malloc_tag(BF_TASK_CRITERIA_MAX + 1u, DM_MEM_TAG_SCENARIO);
    char *pcCheck = (char *)dm_malloc_tag(BF_TASK_DESC_MAX + 1u, DM_MEM_TAG_SCENARIO);
    bf_task_create_req_st stCReq;
    bf_task_update_req_st stUReq;
    int64 i64TaskID = 0;

    T_CHECK((NULL != pcDesc16K) && (NULL != pcCrit4K) && (NULL != pcCheck));
    memset(pcDesc16K, 'D', BF_TASK_DESC_MAX);
    pcDesc16K[BF_TASK_DESC_MAX] = '\0';
    memset(pcCrit4K, 'C', BF_TASK_CRITERIA_MAX);
    pcCrit4K[BF_TASK_CRITERIA_MAX] = '\0';

    memset(&stCReq, 0, sizeof(stCReq));
    stCReq.i64ProjID = 10;
    stCReq.i64AssigneeBotID = 20;
    stCReq.pcStage = "制作";
    stCReq.pcTitle = "Long payload task";
    stCReq.pcDesc = pcDesc16K;
    stCReq.pcAcceptCriteria = pcCrit4K;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    T_CHECK_EQ(bf_task_create(&stCReq, tk__on_create, &stW), DM_OK);
    tk__wait(&stW);
    T_CHECK_EQ(stW.iRc, DM_OK);
    i64TaskID = stW.stCreate.i64ID;

    /* Partial update (progress_pct ONLY) MUST NOT truncate 16KB desc or 4KB accept_criteria! */
    memset(&stUReq, 0, sizeof(stUReq));
    stUReq.i64ID = i64TaskID;
    stUReq.u32Mask = BF_TASK_PATCH_PROGRESS;
    stUReq.i32ProgressPct = 55;
    stW.iPending = 1;
    T_CHECK_EQ(bf_task_update(&stUReq, tk__on_item, &stW), DM_OK);
    tk__wait(&stW);
    T_CHECK_EQ(stW.iRc, DM_OK);

    tk__query_str("SELECT description FROM task_item WHERE id=?1;", i64TaskID, NULL, pcCheck,
                  BF_TASK_DESC_MAX + 1u);
    T_CHECK_EQ((int64)strlen(pcCheck), (int64)BF_TASK_DESC_MAX);
    tk__query_str("SELECT accept_criteria FROM task_item WHERE id=?1;", i64TaskID, NULL, pcCheck,
                  BF_TASK_DESC_MAX + 1u);
    T_CHECK_EQ((int64)strlen(pcCheck), (int64)BF_TASK_CRITERIA_MAX);

    dm_free_tag(pcDesc16K);
    dm_free_tag(pcCrit4K);
    dm_free_tag(pcCheck);

    /* ===== 5. R-3 / P2-2: task_pause Migration #2 all 4 real scopes + 1KB reason + M3 sync =====
     */
    {
      char acSql[512];
      char acUidOut[128];
      (void)snprintf(
          acSql, sizeof(acSql),
          "DELETE FROM task_pause;"
          "INSERT INTO task_pause(scope_type,scope_id,scope_uid,proj_id,reason,paused_ms)"
          " VALUES('bot','20','',10,'legacy-bot',100),"
          " ('task','%lld','',10,'legacy-task',101),"
          " ('stage','10:制作','',10,'legacy-stage',102),"
          " ('project','prj_w1b_10','',10,'legacy-proj',103);",
          (long long)i64TaskID);
      tk__exec_sql(acSql);

      /* Re-init biz_task to exercise Migration #2 backfill + cache preload */
      bf_biz_task_fini();
      dm_set_init_phase(DM_TRUE);
      T_CHECK_EQ(bf_biz_task_init(&stHooks), DM_OK);
      dm_set_init_phase(DM_FALSE);

      tk__query_str("SELECT scope_uid FROM task_pause WHERE scope_type='bot';", 0, NULL, acUidOut,
                    sizeof(acUidOut));
      T_CHECK(0 == strcmp(acUidOut, "bot_w1b_20"));
      tk__query_str("SELECT scope_uid FROM task_pause WHERE scope_type='task';", 0, NULL, acUidOut,
                    sizeof(acUidOut));
      T_CHECK(0 == strcmp(acUidOut, stW.stCreate.acTaskUID));
      tk__query_str("SELECT scope_uid FROM task_pause WHERE scope_type='stage';", 0, NULL, acUidOut,
                    sizeof(acUidOut));
      T_CHECK(0 == strcmp(acUidOut, "prj_w1b_10:制作"));
      tk__query_str("SELECT scope_uid FROM task_pause WHERE scope_type='project';", 0, NULL,
                    acUidOut, sizeof(acUidOut));
      T_CHECK(0 == strcmp(acUidOut, "prj_w1b_10"));

      T_CHECK(DM_TRUE == bf_task_is_bot_paused(20, NULL, 0u));
      T_CHECK(DM_TRUE == bf_task_is_task_paused(i64TaskID, NULL, 0u));
      T_CHECK(DM_TRUE == bf_task_is_stage_paused(10, "制作", NULL, 0u));
      T_CHECK(DM_TRUE == bf_task_is_proj_paused(10, NULL, 0u));
    }
  }

  /* P0-14 1KB pause.reason + P1-6 cancel hook + M3 sync scope_uid round-trip */
  {
    char acReason1K[BF_TASK_PAUSE_REASON_MAX + 1u];
    char acReadBack[BF_TASK_PAUSE_REASON_MAX + 1u];
    int iFlushPend = 1;
    sync_apply_job_st stApply;

    memset(acReason1K, 'R', BF_TASK_PAUSE_REASON_MAX);
    acReason1K[BF_TASK_PAUSE_REASON_MAX] = '\0';
    g_i64CancelledBot = 0;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    T_CHECK_EQ(bf_task_pause("bot", "20", 10, acReason1K, DM_TRUE, tk__on_pause, &stW), DM_OK);
    tk__wait(&stW);
    T_CHECK_EQ(stW.iRc, DM_OK);
    T_CHECK_EQ(g_i64CancelledBot, 20);
    T_CHECK_EQ(stW.stPause.i64CancelledTurnID, 9001);
    T_CHECK(DM_TRUE == bf_task_is_bot_paused(20, acReadBack, sizeof(acReadBack)));
    T_CHECK_EQ((int64)strlen(acReadBack), (int64)BF_TASK_PAUSE_REASON_MAX);

    /* Flush M3 sync delta for task_pause and verify scope_uid is emitted */
    g_acSyncDeltaCap[0] = '\0';
    {
      iFlushPend = 1;
      (void)sync_notify_change("task_pause", "bot:bot_w1b_20", NULL);
      T_CHECK_EQ(sync_flush_async("dev-follower", tk__sync_flush_done, &iFlushPend), DM_OK);
      while (iFlushPend > 0)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      T_CHECK(NULL != strstr(g_acSyncDeltaCap, "bot_w1b_20"));

      /* Clear local task_pause + sync_entity_hash (fresh follower sim) + cache, then apply M3 delta
       */
      tk__exec_sql("DELETE FROM task_pause WHERE scope_type='bot';"
                   "DELETE FROM sync_entity_hash WHERE entity_uid='bot:bot_w1b_20';");
      task__pause_cache_remove_uid("bot", "20", "bot_w1b_20");
      T_CHECK(DM_FALSE == bf_task_is_bot_paused(20, NULL, 0u));

      stApply.pcDelta = g_acSyncDeltaCap;
      stApply.iPending = 1;
      T_CHECK_EQ(dm_db_submit(tk__sync_apply_fn, tk__sync_apply_done, &stApply), DM_OK);
      while (stApply.iPending > 0)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      T_CHECK(DM_TRUE == bf_task_is_bot_paused(20, acReadBack, sizeof(acReadBack)));
      T_CHECK_EQ((int64)strlen(acReadBack), (int64)BF_TASK_PAUSE_REASON_MAX);
    }
  }

  /* Clean teardown + 0B leak check */
  bf_api_local_rpc_fini();
  bf_biz_task_fini();
  bf_biz_workspace_fini();
  bf_biz_chat_fini();
  bf_biz_cluster_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  tk__drain();
  dm_db_close();
  tk__drain();
  (void)dm_fs_rm_rf(acDir);
  (void)dm_loop_close(dm_default_loop());

  T_CHECK_EQ(dm_mem_leaked_bytes(), 0u);
  (void)printf("test_bf638_w1b_decision_pause_uid: ALL PASSED (leaked_bytes=0)\n");
  return 0;
}
