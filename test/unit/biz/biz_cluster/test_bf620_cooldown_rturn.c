/**
 ******************************************************************************
 * @file    test_bf620_cooldown_rturn.c
 * @brief   BF-620 R3 L1 单元测试：
 *          - TC-CD-01: 可恢复定时冷却完整生命周期（到期自愈、0 默认有限、超上限钳制、
 *                      手动清零、bf_cluster_rturn_dispatch 命中冷却拒发与恢复后放行）
 *          - TC-CD-02: 主节点远端轮静默看门狗（acp.heartbeat 不续期 -> 触发
 *                      REMOTE_TURN_SILENCE_TIMEOUT + 6423 取消 + error + task BLOCKED；
 *                      acp.chunk 续期不误触发）
 *          - TC-CD-03: 6410 故障/冷却回传 + status=done 自动清零 + 6403 action=clear_cooldown
 *                      + 6404 vendor_cooldowns[] + bf_biz_cluster_fini() 零残留
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include "../../common/bf_test_rpc_sync.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define cd_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define cd_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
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
    cd_sleep_ms(3u);
  }
}

typedef struct cd_sql_ctx
{
  const char *pcSql;
  int64 i64Param1;
  char acText[256];
  int iPending;
  int iRc;
} cd_sql_ctx_st;

static int cd__exec_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  cd_sql_ctx_st *pstC = (cd_sql_ctx_st *)pvUser;
  return dm_db_exec(pstDb, pstC->pcSql);
}

static int cd__query_str_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  cd_sql_ctx_st *pstC = (cd_sql_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstC->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (pstC->i64Param1 > 0)
    (void)dm_db_bind_int64(pstS, 1, pstC->i64Param1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    bf_str_copy(pstC->acText, sizeof(pstC->acText), dm_db_col_text(pstS, 0));
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void cd__sql_done(dm_in int iRc, dm_io void *pvUser)
{
  cd_sql_ctx_st *pstC = (cd_sql_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static int exec_sql_sync(const char *pcSql)
{
  cd_sql_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  stC.iPending = 1;
  if (DM_OK != dm_db_submit(cd__exec_db, cd__sql_done, &stC))
    return DM_IO;
  wait_zero(&stC.iPending);
  return stC.iRc;
}

static int query_str_sync(const char *pcSql, int64 i64Param1, char *pcOut, size_t uCap)
{
  cd_sql_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  stC.i64Param1 = i64Param1;
  stC.iPending = 1;
  if (DM_OK != dm_db_submit(cd__query_str_db, cd__sql_done, &stC))
    return DM_IO;
  wait_zero(&stC.iPending);
  bf_str_copy(pcOut, uCap, stC.acText);
  return stC.iRc;
}

/* Captured peer RPC frames via sync_peer_register */
static uint32 g_u32RpcDispatchCalls = 0u;
static uint32 g_u32RpcCancelCalls = 0u;
static uint32 g_u32RpcReconcileCalls = 0u;
static char g_acLastReconcileJson[2048];
static uint32 g_u32ManagerWakeCalls = 0u;

static int test__sync_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                              dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  dm_frame_head_st stH;
  uint32 u32HeadBytes = 0u;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;

  (void)pcPeerID;
  (void)u8ChanID;
  (void)pvUser;
  if ((NULL == pu8Frame) || (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stH, 0, sizeof(stH));
  if (DM_OK != dm_frame_get(pu8Frame, &stH))
  {
    return DM_OK;
  }
  u32HeadBytes = (uint32)stH.u8Hlen * 4u;
  if ((u32HeadBytes >= u32Len) || (BF_SYNC_RPC_OP_REQ != stH.u.stNotify.u16TopicID))
  {
    return DM_OK;
  }
  pu8Pay = pu8Frame + u32HeadBytes;
  u32PayLen = u32Len - u32HeadBytes;
  if (u32PayLen >= 10u)
  {
    uint32 u32LinkID = ((uint32)pu8Pay[4] << 24u) | ((uint32)pu8Pay[5] << 16u) |
                       ((uint32)pu8Pay[6] << 8u) | (uint32)pu8Pay[7];
    uint32 u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
    const char *pcBody = (u32Off <= u32PayLen) ? (const char *)(pu8Pay + u32Off) : "";
    size_t uBodyLen = (u32Off <= u32PayLen) ? (size_t)(u32PayLen - u32Off) : 0u;
    if (6409u == u32LinkID)
    {
      g_u32RpcDispatchCalls++;
    }
    else if (6423u == u32LinkID)
    {
      g_u32RpcCancelCalls++;
    }
    else if (6410u == u32LinkID)
    {
      size_t uCp = (uBodyLen < (sizeof(g_acLastReconcileJson) - 1u))
                       ? uBodyLen
                       : (sizeof(g_acLastReconcileJson) - 1u);
      g_u32RpcReconcileCalls++;
      if (uCp > 0u)
      {
        memcpy(g_acLastReconcileJson, pcBody, uCp);
      }
      g_acLastReconcileJson[uCp] = '\0';
    }
  }
  return DM_OK;
}

static void test__on_chat_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  (void)pvUser;
  if ((NULL != pstDisp) && (10 == pstDisp->i64BotID))
  {
    g_u32ManagerWakeCalls++;
  }
}

static int call_local_rpc(uint32 u32Role, uint32 u32LinkID, const char *pcJson, char *pcRespOut,
                          size_t uCap)
{
  bf_api_rpc_resp_st stResp;
  int iRc = DM_OK;
  memset(&stResp, 0, sizeof(stResp));
  iRc = bf_api_local_rpc_dispatch(u32Role, 0u, u32LinkID, pcJson, strlen(pcJson), &stResp);
  if ((NULL != pcRespOut) && (uCap > 0u))
  {
    bf_str_copy(pcRespOut, uCap, (NULL != stResp.pcJson) ? stResp.pcJson : "");
  }
  bf_api_local_rpc_resp_free(&stResp);
  return iRc;
}

static int tc_cd_01_lifecycle_and_rturn_dispatch(void)
{
  bf_cluster_cooldown_cfg_st stCfg;
  bf_cluster_cooldown_info_st stInfo;
  bf_chat_dispatch_out_st stDisp;
  char acStatus[64];

  bf_cluster_cooldown_reset_all();
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.u32MinTtlMs = 50u;
  stCfg.u32QuotaTtlSec = 900u;
  stCfg.u32MaxTtlSec = 3600u;
  bf_cluster_cooldown_set_cfg(&stCfg);

  /* 1) Finite short TTL auto-expires */
  bf_cluster_cooldown_mark("dev_mac", "agy", "QUOTA_EXHAUSTED", "quota hit", 120u, 0,
                           "retry_after");
  CHECK_EQ(DM_TRUE, bf_cluster_cooldown_check("dev_mac", "agy", &stInfo));
  CHECK(stInfo.u32RemainingSec > 0u);
  CHECK(stInfo.i64ResetAtUtcMs > 0);
  cd_sleep_ms(160u);
  CHECK_EQ(DM_FALSE, bf_cluster_cooldown_check("dev_mac", "agy", NULL));

  /* 2) ttl=0 uses configured finite default (900s), never infinite */
  bf_cluster_cooldown_mark("dev_mac", "agy", "QUOTA_EXHAUSTED", "zero ttl", 0u, 0, "default_ttl");
  CHECK_EQ(DM_TRUE, bf_cluster_cooldown_check("dev_mac", "agy", &stInfo));
  CHECK((stInfo.u32RemainingSec >= 890u) && (stInfo.u32RemainingSec <= 901u));

  /* 3) Huge ttl clamped to u32MaxTtlSec (3600s) */
  bf_cluster_cooldown_mark("dev_mac", "codex", "QUOTA_EXHAUSTED", "huge", 999999999u, 0,
                           "default_ttl");
  CHECK_EQ(DM_TRUE, bf_cluster_cooldown_check("dev_mac", "codex", &stInfo));
  CHECK(stInfo.u32RemainingSec <= 3601u);

  /* 4) Manual clear works immediately */
  CHECK_EQ(1u, bf_cluster_cooldown_clear("dev_mac", "codex"));
  CHECK_EQ(DM_FALSE, bf_cluster_cooldown_check("dev_mac", "codex", NULL));

  /* 5) bf_cluster_rturn_dispatch rejects cooled-down (dev_mac, agy) inside send_after_uid */
  CHECK_EQ(
      DM_OK,
      exec_sql_sync(
          "INSERT OR REPLACE INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) "
          "VALUES(1,'pj_cd1','CD Proj',10,1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_bot(id,bot_uid,proj_id,name,role_name,exec_device_id,created_ms,updated_ms) "
          "VALUES(10,'bot_mgr_cd',1,'Mgr','manager','dev_pri',1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_bot(id,bot_uid,proj_id,name,role_name,exec_device_id,created_ms,updated_ms) "
          "VALUES(12,'bot_rem_cd',1,'RemBot','worker','dev_mac',1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_bot_device_binding(bot_id,device_id,vendor,model,effort,perm_mode,enabled,updated_"
          "ms) "
          "VALUES(12,'dev_mac','agy','m','medium','default',1,1000);"
          "INSERT OR REPLACE INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
          "VALUES(120,'conv_rem_cd',1,'dm_human','Rem',1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
          "VALUES(601,'tu_601',1,120,12,'queued',1000,0);"
          "INSERT OR REPLACE INTO "
          "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
          "VALUES(602,'tu_602',1,120,12,'queued',1000,0);"));

  g_u32RpcDispatchCalls = 0u;
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64TurnID = 601;
  stDisp.i64ConvID = 120;
  stDisp.i64BotID = 12;
  bf_str_copy(stDisp.acExecDeviceID, sizeof(stDisp.acExecDeviceID), "dev_mac");
  stDisp.pcMergedPrompt = "hello";
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_dispatch(&stDisp, NULL));
  pump_ms(60u);
  CHECK_EQ(0u, g_u32RpcDispatchCalls);
  CHECK_EQ(DM_OK, query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 601, acStatus,
                                 sizeof(acStatus)));
  CHECK_EQ(0, strcmp(acStatus, "error"));

  /* After clearing cooldown, dispatch succeeds! */
  CHECK_EQ(1u, bf_cluster_cooldown_clear("dev_mac", "agy"));
  stDisp.i64TurnID = 602;
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_dispatch(&stDisp, NULL));
  pump_ms(60u);
  CHECK_EQ(1u, g_u32RpcDispatchCalls);
  bf_cluster_rturn_on_reconciled(602);
  return 0;
}

static int tc_cd_02_primary_rturn_watchdog(void)
{
  bf_chat_dispatch_out_st stDisp;
  bf_push_presence_st stPres;
  char acStatus[64];

  CHECK_EQ(DM_OK,
           exec_sql_sync(
               "INSERT OR REPLACE INTO "
               "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
               "VALUES(603,'tu_603',1,120,12,'streaming',1000,0);"
               "INSERT OR REPLACE INTO "
               "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
               "VALUES(604,'tu_604',1,120,12,'streaming',1000,0);"
               "INSERT OR REPLACE INTO "
               "task_item(id,task_uid,proj_id,assignee_bot_id,title,status,created_ms,updated_ms) "
               "VALUES(801,'tk_cd2',1,12,'Remote Stuck','DOING',1000,1000);"));

  bf_cluster_rturn_set_watchdog_cfg(140u, 35u);
  g_u32RpcCancelCalls = 0u;

  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64TurnID = 603;
  stDisp.i64ConvID = 120;
  stDisp.i64BotID = 12;
  bf_str_copy(stDisp.acExecDeviceID, sizeof(stDisp.acExecDeviceID), "dev_mac");
  stDisp.pcMergedPrompt = "work";
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_dispatch(&stDisp, NULL));
  pump_ms(40u);

  /* Send only silent heartbeat turn_snapshot: MUST NOT reset silence clock */
  bf_cluster_rturn_note_stream_activity(
      603, "turn_snapshot",
      "{\"event\":\"turn_snapshot\",\"reason\":\"heartbeat\",\"working_silent\":true}");
  cd_sleep_ms(160u);
  pump_ms(80u);

  CHECK(g_u32RpcCancelCalls >= 1u);
  CHECK_EQ(DM_OK, query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 603, acStatus,
                                 sizeof(acStatus)));
  CHECK_EQ(0, strcmp(acStatus, "error"));
  memset(&stPres, 0, sizeof(stPres));
  CHECK_EQ(DM_OK, push_presence_get(12, &stPres));
  CHECK_EQ(BF_BOT_ST_ERROR, stPres.eState);
  CHECK_EQ(DM_OK, query_str_sync("SELECT status FROM task_item WHERE id=?1;", 801, acStatus,
                                 sizeof(acStatus)));
  CHECK_EQ(0, strcmp(acStatus, "BLOCKED"));

  /* Turn 604 receiving turn_delta keeps timer reset and stays active */
  stDisp.i64TurnID = 604;
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_dispatch(&stDisp, NULL));
  pump_ms(50u);
  bf_cluster_rturn_note_stream_activity(
      604, "turn_delta", "{\"event\":\"turn_delta\",\"delta_kind\":\"text\",\"text\":\"ok\"}");
  pump_ms(70u);
  bf_cluster_rturn_note_stream_activity(
      604, "turn_delta", "{\"event\":\"turn_delta\",\"delta_kind\":\"text\",\"text\":\"ok2\"}");
  pump_ms(60u);
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_has_active());
  bf_cluster_rturn_on_reconciled(604);
  bf_cluster_rturn_set_watchdog_cfg(0u, 0u);
  return 0;
}

static void test__noop_in_exec(dm_in const bf_cluster_rturn_exec_st *pstReq, dm_io void *pvUser)
{
  (void)pstReq;
  (void)pvUser;
}

static int tc_cd_03_reconcile_fault_and_recovery(void)
{
  bf_cluster_rturn_finish_in_st stRf;
  char acResp[2048];
  char acStatus[64];

  CHECK_EQ(DM_OK,
           exec_sql_sync(
               "INSERT OR REPLACE INTO "
               "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
               "VALUES(605,'tu_605',1,120,12,'streaming',1000,0);"
               "INSERT OR REPLACE INTO "
               "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
               "VALUES(606,'tu_606',1,120,12,'streaming',1000,0);"
               "INSERT OR REPLACE INTO "
               "task_item(id,task_uid,proj_id,assignee_bot_id,title,status,created_ms,updated_ms) "
               "VALUES(802,'tk_cd3',1,12,'Remote Quota','DOING',1000,1000);"));

  /* 1) Outbound bf_cluster_rturn_finish serializes cooldown metadata into 6410 JSON
   *    (register legacy E=0 inbound slot per BF-845 Matrix:280 before finish) */
  bf_cluster_rturn_on_incoming("dev_origin", 605, 120, 12, "bot_rem_cd", "conv_rem_cd", "hi", "[]",
                               test__noop_in_exec, NULL);
  pump_ms(40u);
  g_u32RpcReconcileCalls = 0u;
  g_acLastReconcileJson[0] = '\0';
  memset(&stRf, 0, sizeof(stRf));
  stRf.pcOriginDeviceID = "dev_origin";
  stRf.i64OriginTurnID = 605;
  stRf.i64OriginConvID = 120;
  stRf.i64OriginBotID = 12;
  stRf.pcStatus = "error";
  stRf.pcReplyText = "RESOURCE_EXHAUSTED";
  stRf.pcThinkingText = "";
  stRf.pcUsageJson = "{}";
  stRf.pcErrCode = "QUOTA_EXHAUSTED";
  stRf.pcVendor = "agy";
  stRf.pcExecDeviceID = "dev_mac";
  stRf.u32CooldownSec = 900u;
  stRf.i64CooldownResetAtMs = bf_now_utc_ms() + 900000LL;
  stRf.pcTtlSource = "retry_after";
  bf_cluster_rturn_finish(&stRf, NULL);
  CHECK_EQ(1u, g_u32RpcReconcileCalls);
  CHECK(NULL != strstr(g_acLastReconcileJson, "\"error_code\":\"QUOTA_EXHAUSTED\""));
  CHECK(NULL != strstr(g_acLastReconcileJson, "\"cooldown_sec\":900"));

  /* 2) Feed 6410 into Primary RPC handler -> marks cooldown + blocks task */
  CHECK_EQ(DM_OK,
           call_local_rpc(DM_ROLE_PEER, 6410u, g_acLastReconcileJson, acResp, sizeof(acResp)));
  pump_ms(60u);
  CHECK_EQ(DM_TRUE, bf_cluster_cooldown_check("dev_mac", "agy", NULL));
  CHECK_EQ(DM_OK, query_str_sync("SELECT status FROM task_item WHERE id=?1;", 802, acStatus,
                                 sizeof(acStatus)));
  CHECK_EQ(0, strcmp(acStatus, "BLOCKED"));

  /* 3) 6404 dev.cluster.status exposes vendor_cooldowns[] */
  CHECK_EQ(DM_OK, call_local_rpc(DM_ROLE_UI, 6404u, "{}", acResp, sizeof(acResp)));
  CHECK(NULL != strstr(acResp, "\"vendor_cooldowns\""));
  CHECK(NULL != strstr(acResp, "\"dev_mac\""));

  /* 4) Reconcile with status="done" on fresh turn_id=606 auto-clears cooldown (R-2; faulted 605
   *    is guarded by F2 already_faulted=true) */
  CHECK_EQ(DM_OK, call_local_rpc(
                      DM_ROLE_PEER, 6410u,
                      "{\"turn_id\":606,\"conv_id\":120,\"bot_id\":12,\"status\":\"done\","
                      "\"reply_text\":\"ok\",\"exec_device_id\":\"dev_mac\",\"vendor\":\"agy\"}",
                      acResp, sizeof(acResp)));
  CHECK_EQ(DM_FALSE, bf_cluster_cooldown_check("dev_mac", "agy", NULL));

  /* 5) Re-mark then clear via 6403 dev.node.update action="clear_cooldown" (R-4) */
  bf_cluster_cooldown_mark("dev_mac", "agy", "QUOTA_EXHAUSTED", "again", 300000u, 0, "default_ttl");
  CHECK_EQ(DM_TRUE, bf_cluster_cooldown_check("dev_mac", "agy", NULL));
  CHECK_EQ(
      DM_OK,
      call_local_rpc(DM_ROLE_UI, 6403u,
                     "{\"action\":\"clear_cooldown\",\"device_id\":\"dev_mac\",\"vendor\":\"agy\"}",
                     acResp, sizeof(acResp)));
  CHECK(NULL != strstr(acResp, "\"cleared\":1"));
  CHECK_EQ(DM_FALSE, bf_cluster_cooldown_check("dev_mac", "agy", NULL));
  return 0;
}

int main(void)
{
  char acDir[256];
  char acDbPath[320];
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_task_hooks_st stTaskHooks;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  int iRc = 0;

  (void)snprintf(acDir, sizeof(acDir), "bf620_cd_test_%lld", (long long)bf_now_utc_ms());
  (void)dm_fs_mkdir_p(acDir, 0700);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/test.db", acDir);

  dm_set_init_phase(DM_TRUE);
  CHECK_EQ(DM_OK, dm_db_open(acDbPath));
  CHECK_EQ(DM_OK, bf_svc_sched_init(DM_TRUE, 1u));
  CHECK_EQ(DM_OK, bf_svc_push_init(NULL));
  {
    bf_svc_sync_opt_st stSyncOpt;
    memset(&stSyncOpt, 0, sizeof(stSyncOpt));
    stSyncOpt.pcLocalDeviceID = "dev_pri";
    CHECK_EQ(DM_OK, bf_svc_sync_init(&stSyncOpt));
    bf_svc_sync_set_epoch(1u, DM_TRUE);
  }
  CHECK_EQ(DM_OK, bf_svc_sec_init(NULL));

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_pri";
  stWsHooks.pcLocalOs = dm_os_platform_tag();
  CHECK_EQ(DM_OK, bf_biz_workspace_init(&stWsHooks));

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_pri";
  stChatHooks.pfOnDispatch = test__on_chat_dispatch;
  CHECK_EQ(DM_OK, bf_biz_chat_init(&stChatHooks));

  memset(&stTaskHooks, 0, sizeof(stTaskHooks));
  CHECK_EQ(DM_OK, bf_biz_task_init(&stTaskHooks));

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_pri";
  stClOpt.pcLocalName = "Primary";
  stClOpt.pcLocalOs = dm_os_platform_tag();
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  CHECK_EQ(DM_OK, bf_biz_cluster_init(&stClOpt));

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_pri";
  CHECK_EQ(DM_OK, bf_api_local_rpc_init(&stRpcOpt));
  dm_set_init_phase(DM_FALSE);

  CHECK_EQ(DM_OK, bf_svc_sync_transport_start(0u, NULL));
  CHECK_EQ(DM_OK, sync_peer_register("dev_mac", NULL, DM_TRUE, test__sync_peer_tx, NULL));
  sync_peer_set_authed("dev_mac", DM_TRUE);
  CHECK_EQ(DM_OK, sync_peer_register("dev_origin", NULL, DM_TRUE, test__sync_peer_tx, NULL));
  sync_peer_set_authed("dev_origin", DM_TRUE);

  if (0 == iRc)
    iRc = tc_cd_01_lifecycle_and_rturn_dispatch();
  if (0 == iRc)
    iRc = tc_cd_02_primary_rturn_watchdog();
  if (0 == iRc)
    iRc = tc_cd_03_reconcile_fault_and_recovery();

  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  /* Verify bf_biz_cluster_fini() leaves 0 cooldown entries */
  CHECK_EQ(0u, bf_cluster_cooldown_list(NULL, 0u));
  sync_peer_remove("dev_mac");
  sync_peer_remove("dev_origin");
  bf_svc_sync_transport_stop();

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
    printf("[PASS] test_bf620_cooldown_rturn (TC-CD-01..03)\n");
  }
  return iRc;
}
