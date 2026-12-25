/**
 ******************************************************************************
 * @file    test_bf638_w1b_sec_bot_uid.c
 * @brief   BF-638 W1-B P2-3 (sec_gate_pending turn_uid + dev.sec.todo_proxy_open UID 重映射)
 *          与 P2-4 (bot.exec_device.switch 冷缓存 DB 回退) 单元测试：
 *          1. dev.sec.todo_proxy_open 优先按 proj_uid/conv_uid/bot_uid 重映射本地 FK，
 *             忽略远端伪造数字 ID，保留 turn_uid；未知 bot_uid 严格 fail-closed；
 *          2. sec_gate_pending M3 同步序列化与回放完整保留 turn_uid；
 *          3. Follower bot.exec_device.switch 在缓存冷未命中时异步回退 bf_chat_bot_get_uid_async
 *             并携带解析出的 bot_uid 转发至 Primary；DM_ROLE_PEER 缺 bot_uid 严拒 + 0 泄漏。
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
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

#define S_CHECK(cond)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define S_CHECK_EQ(a, b)                                                                           \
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

typedef struct sec_rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[2048];
} sec_rpc_cap_st;

static uint32 g_u32FwdCount = 0u;
static uint32 g_u32FwdLink = 0u;
static char g_acFwdJson[2048];
static char g_acDeltaJson[8192];

static uint32 s__get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void s__put_u32_be(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static void s__on_rpc(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  sec_rpc_cap_st *pstC = (sec_rpc_cap_st *)pvU;
  size_t uCopy = (uLen < sizeof(pstC->acJson)) ? uLen : (sizeof(pstC->acJson) - 1u);
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
  {
    memcpy(pstC->acJson, pcJson, uCopy);
  }
  pstC->acJson[uCopy] = '\0';
  pstC->bDone = DM_TRUE;
}

static void s__wait(dm_in const sec_rpc_cap_st *pstC)
{
  int iLim = 0;
  while ((DM_FALSE == pstC->bDone) && (iLim < 2000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  S_CHECK(DM_TRUE == pstC->bDone);
}

static void s__drain(void)
{
  int iI = 0;
  for (iI = 0; iI < 12; iI++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static int s__mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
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

  if ((BF_CHAN_ID_SYNC == u8ChanID) && (BF_SYNC_OP_DELTA == stHead.u.stNotify.u16TopicID))
  {
    size_t uCopy = (u32PayLen < sizeof(g_acDeltaJson)) ? u32PayLen : (sizeof(g_acDeltaJson) - 1u);
    memcpy(g_acDeltaJson, pu8Pay, uCopy);
    g_acDeltaJson[uCopy] = '\0';
    return DM_OK;
  }

  if ((BF_CHAN_ID_RPC == u8ChanID) && (BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID) &&
      (u32PayLen >= 10u))
  {
    uint32 u32ReqID = s__get_u32_be(pu8Pay);
    uint32 u32LinkID = s__get_u32_be(pu8Pay + 4u);
    uint32 u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
    if (u32Off <= u32PayLen)
    {
      size_t uJL = u32PayLen - u32Off;
      if (uJL >= sizeof(g_acFwdJson))
      {
        uJL = sizeof(g_acFwdJson) - 1u;
      }
      memcpy(g_acFwdJson, pu8Pay + u32Off, uJL);
      g_acFwdJson[uJL] = '\0';
      g_u32FwdCount++;
      g_u32FwdLink = u32LinkID;

      /* Auto-reply OK so Follower async switch completes cleanly */
      {
        const char *pcSrc = pcPeerID;
        const char *pcDst = "dev-follower";
        const char *pcRep = "{\"ok\":true,\"applied\":true,\"bind_epoch\":2}";
        uint8 au8Resp[256];
        size_t uSL = strlen(pcSrc);
        size_t uDL = strlen(pcDst);
        size_t uRL = strlen(pcRep);
        s__put_u32_be(au8Resp, u32ReqID);
        s__put_u32_be(au8Resp + 4u, (uint32)DM_OK);
        au8Resp[8] = (uint8)uSL;
        au8Resp[9] = (uint8)uDL;
        memcpy(au8Resp + 10u, pcSrc, uSL);
        memcpy(au8Resp + 10u + uSL, pcDst, uDL);
        memcpy(au8Resp + 10u + uSL + uDL, pcRep, uRL);
        sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, au8Resp,
                           (uint32)(10u + uSL + uDL + uRL));
      }
    }
  }
  return DM_OK;
}

typedef struct s_sql_job
{
  const char *pcSql;
  int iPending;
} s_sql_job_st;

static int s__exec_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  s_sql_job_st *pstJ = (s_sql_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static void s__exec_done(dm_in int iRc, dm_io void *pvU)
{
  s_sql_job_st *pstJ = (s_sql_job_st *)pvU;
  S_CHECK_EQ(iRc, DM_OK);
  pstJ->iPending--;
}

static void s__exec_sql(dm_in const char *pcSql)
{
  s_sql_job_st stJ = {pcSql, 1};
  S_CHECK_EQ(dm_db_submit(s__exec_fn, s__exec_done, &stJ), DM_OK);
  while (stJ.iPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

typedef struct s_apply_job
{
  const char *pcDelta;
  int iPending;
} s_apply_job_st;

static int s__apply_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  s_apply_job_st *pstA = (s_apply_job_st *)pvU;
  return sync_apply_delta_frame(pstDb, "dev-primary", pstA->pcDelta, strlen(pstA->pcDelta));
}

static void s__apply_done(dm_in int iRc, dm_io void *pvU)
{
  s_apply_job_st *pstA = (s_apply_job_st *)pvU;
  S_CHECK_EQ(iRc, DM_OK);
  pstA->iPending--;
}

static void s__on_flush_done(dm_in int iRc, dm_io void *pvU)
{
  int *piPend = (int *)pvU;
  S_CHECK_EQ(iRc, DM_OK);
  (*piPend)--;
}

static void s__make_tmpdir(dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8R[4];

  memset(acTmp, 0, sizeof(acTmp));
  S_CHECK_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8R, 0, sizeof(au8R));
  S_CHECK_EQ(dm_crypto_random(au8R, sizeof(au8R)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf638_sec_bot_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8R[0], (unsigned)au8R[1], (unsigned)au8R[2],
                 (unsigned)au8R[3]);
  S_CHECK_EQ(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

int main(void)
{
  char acDir[512];
  char acDb[576];
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  sec_rpc_cap_st stCap;
  char acTodoID[65];

  s__make_tmpdir(acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/sec_bot.db", acDir);

  S_CHECK_EQ(dm_db_open(acDb), DM_OK);
  dm_set_init_phase(DM_TRUE);
  S_CHECK_EQ(bf_svc_push_init(NULL), DM_OK);

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev-primary";
  S_CHECK_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  {
    bf_svc_sync_transport_hooks_st stTrH;
    memset(&stTrH, 0, sizeof(stTrH));
    stTrH.pfOnRpcReq = bf_api_local_rpc_on_peer_req;
    S_CHECK_EQ(bf_svc_sync_transport_start(0u, &stTrH), DM_OK);
  }
  S_CHECK_EQ(bf_svc_sec_init(NULL), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev-primary";
  stClOpt.pcLocalName = "primary-mac";
  S_CHECK_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  S_CHECK_EQ(bf_biz_chat_init(NULL), DM_OK);
  S_CHECK_EQ(bf_biz_workspace_init(NULL), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcDataDir = acDir;
  stRpcOpt.pcLocalDeviceID = "dev-primary";
  S_CHECK_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Seed local chat_proj/chat_bot/chat_conv and warm cache via re-init */
  s__exec_sql("INSERT INTO chat_proj(id, proj_uid, name, created_ms, updated_ms) "
              "VALUES(41, 'prj_sec_41', 'SecProj', 1000, 1000);"
              "INSERT INTO chat_bot(id, bot_uid, proj_id, name, created_ms, updated_ms) "
              "VALUES(42, 'bot_sec_42', 41, 'SecBot', 1000, 1000);"
              "INSERT INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, updated_ms) "
              "VALUES(43, 'cnv_sec_43', 41, 'dm_human', 'SecConv', 1000, 1000);");
  bf_biz_workspace_fini();
  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  S_CHECK_EQ(bf_biz_chat_init(NULL), DM_OK);
  S_CHECK_EQ(bf_biz_workspace_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. P2-3: dev.sec.todo_proxy_open remaps proj_uid/conv_uid/bot_uid & preserves turn_uid */
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq =
        "{\"kind\":\"approval\",\"proj_id\":999,\"conv_id\":999,\"bot_id\":999,"
        "\"proj_uid\":\"prj_sec_41\",\"conv_uid\":\"cnv_sec_43\",\"bot_uid\":\"bot_sec_42\","
        "\"turn_uid\":\"trn_remote_xyz_77\",\"title\":\"Approve remote cmd\","
        "\"origin_device_id\":\"dev-follower\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_DEV_SEC_TODO_PROXY_OPEN, pcReq,
                                          strlen(pcReq), s__on_rpc, &stCap);
    s__wait(&stCap);
  }
  S_CHECK_EQ(stCap.iRc, DM_OK);
  {
    dm_json_doc_t *pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 2048u, NULL);
    bf_sec_todo_item_st astItems[8];
    uint32 u32Cnt = 0u;
    uint32 u32I = 0u;
    bool_t bFound = DM_FALSE;

    S_CHECK(NULL != pstDoc);
    bf_str_copy(acTodoID, sizeof(acTodoID), dm_json_str(dm_json_doc_root(pstDoc), "/todo_id", ""));
    dm_json_doc_free(pstDoc);
    S_CHECK('\0' != acTodoID[0]);

    S_CHECK_EQ(gate_todo_list(0, NULL, astItems, 8u, &u32Cnt), DM_OK);
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (0 == strcmp(astItems[u32I].acTodoID, acTodoID))
      {
        bFound = DM_TRUE;
        S_CHECK_EQ(astItems[u32I].i64ProjID, 41);
        S_CHECK_EQ(astItems[u32I].i64ConvID, 43);
        S_CHECK_EQ(astItems[u32I].i64BotID, 42);
        S_CHECK(0 == strcmp(astItems[u32I].acTurnUID, "trn_remote_xyz_77"));
      }
    }
    S_CHECK(DM_TRUE == bFound);
  }

  /* 1b. Unknown bot_uid on dev.sec.todo_proxy_open fails closed with DM_NOT_FOUND */
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"kind\":\"approval\",\"bot_uid\":\"bot_missing_999\",\"title\":\"Bad\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_DEV_SEC_TODO_PROXY_OPEN, pcReq,
                                          strlen(pcReq), s__on_rpc, &stCap);
    s__wait(&stCap);
  }
  S_CHECK_EQ(stCap.iRc, DM_NOT_FOUND);

  /* 1c. M3 sec_gate_pending sync preserves turn_uid end-to-end */
  S_CHECK_EQ(sync_peer_register("dev-follower", NULL, DM_TRUE, s__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-follower", DM_TRUE);
  g_acDeltaJson[0] = '\0';
  {
    int iFlushPend = 1;
    (void)sync_notify_change("sec_gate_pending", acTodoID, NULL);
    S_CHECK_EQ(sync_flush_async("dev-follower", s__on_flush_done, &iFlushPend), DM_OK);
    while (iFlushPend > 0)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
  }
  S_CHECK(NULL != strstr(g_acDeltaJson, "trn_remote_xyz_77"));

  /* Delete local row + sync_entity_hash (simulating fresh follower) and replay delta */
  {
    char acDel[256];
    s_apply_job_st stApply = {g_acDeltaJson, 1};
    (void)snprintf(acDel, sizeof(acDel),
                   "DELETE FROM sec_gate_pending WHERE todo_id='%s';"
                   "DELETE FROM sync_entity_hash WHERE entity_uid='%s';",
                   acTodoID, acTodoID);
    s__exec_sql(acDel);
    S_CHECK_EQ(dm_db_submit(s__apply_fn, s__apply_done, &stApply), DM_OK);
    while (stApply.iPending > 0)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    bf_svc_sec_fini();
    dm_set_init_phase(DM_TRUE);
    S_CHECK_EQ(bf_svc_sec_init(NULL), DM_OK);
    dm_set_init_phase(DM_FALSE);
    {
      bf_sec_todo_item_st astItems[8];
      uint32 u32Cnt = 0u;
      uint32 u32I = 0u;
      bool_t bRestored = DM_FALSE;
      S_CHECK_EQ(gate_todo_list(0, NULL, astItems, 8u, &u32Cnt), DM_OK);
      for (u32I = 0u; u32I < u32Cnt; u32I++)
      {
        if (0 == strcmp(astItems[u32I].acTodoID, acTodoID))
        {
          S_CHECK(0 == strcmp(astItems[u32I].acTurnUID, "trn_remote_xyz_77"));
          bRestored = DM_TRUE;
        }
      }
      S_CHECK(DM_TRUE == bRestored);
    }
  }

  /* 2. P2-4: bot.exec_device.switch cold-cache DB fallback on Follower */
  /* Insert bot 777 directly into SQLite so bf_chat_bot_get_uid_cached(777) MISSES */
  s__exec_sql("INSERT INTO chat_bot(id, bot_uid, proj_id, name, created_ms, updated_ms) "
              "VALUES(777, 'bot_cold_cache_777', 41, 'ColdBot', 1000, 1000);");
  {
    char acCheck[64];
    S_CHECK(DM_OK != bf_chat_bot_get_uid_cached(777, acCheck, sizeof(acCheck)));
  }

  /* Switch node to Follower with online Primary */
  bf_str_copy(g_stCluster.stStatus.acLocalDeviceID, sizeof(g_stCluster.stStatus.acLocalDeviceID),
              "dev-follower");
  bf_str_copy(g_stLocalRpc.acLocalDeviceID, sizeof(g_stLocalRpc.acLocalDeviceID), "dev-follower");
  bf_str_copy(g_stSync.acLocalDevID, sizeof(g_stSync.acLocalDevID), "dev-follower");
  S_CHECK_EQ(sync_peer_register("dev-primary", NULL, DM_TRUE, s__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-primary", DM_TRUE);
  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev-primary");
  bf_svc_sync_set_epoch(1u, DM_FALSE);
  bf_svc_sync_set_primary("dev-primary");

  g_u32FwdCount = 0u;
  g_acFwdJson[0] = '\0';
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"bot_id\":777,\"target_device_id\":\"dev-primary\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_BOT_EXEC_DEVICE_SWITCH, pcReq,
                                          strlen(pcReq), s__on_rpc, &stCap);
    s__wait(&stCap);
  }
  S_CHECK_EQ(stCap.iRc, DM_OK);
  S_CHECK_EQ(g_u32FwdCount, 1u);
  S_CHECK_EQ(g_u32FwdLink, BF_RPC_BOT_EXEC_DEVICE_SWITCH);
  S_CHECK(NULL != strstr(g_acFwdJson, "bot_cold_cache_777"));

  /* 2b. Primary RX DM_ROLE_PEER without bot_uid fails closed with DM_NOT_FOUND */
  bf_str_copy(g_stCluster.stStatus.acLocalDeviceID, sizeof(g_stCluster.stStatus.acLocalDeviceID),
              "dev-primary");
  bf_str_copy(g_stLocalRpc.acLocalDeviceID, sizeof(g_stLocalRpc.acLocalDeviceID), "dev-primary");
  g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"bot_id\":42,\"target_device_id\":\"dev-primary\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_BOT_EXEC_DEVICE_SWITCH, pcReq,
                                          strlen(pcReq), s__on_rpc, &stCap);
    s__wait(&stCap);
  }
  S_CHECK_EQ(stCap.iRc, DM_NOT_FOUND);

  /* Teardown + 0B leak check */
  bf_api_local_rpc_fini();
  bf_biz_workspace_fini();
  bf_biz_chat_fini();
  bf_biz_cluster_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  s__drain();
  dm_db_close();
  s__drain();
  (void)dm_fs_rm_rf(acDir);
  (void)dm_loop_close(dm_default_loop());

  S_CHECK_EQ(dm_mem_leaked_bytes(), 0u);
  (void)printf("test_bf638_w1b_sec_bot_uid: ALL PASSED (leaked_bytes=0)\n");
  return 0;
}
