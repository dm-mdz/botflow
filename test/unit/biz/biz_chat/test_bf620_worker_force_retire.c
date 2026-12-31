/**
 ******************************************************************************
 * @file    test_bf620_worker_force_retire.c
 * @brief   BF-620 R3 L1 单元测试：
 *          - TC-FR-01: P0-1 force_stop_busy SQL 与 named_group / 自发 dm_bot 隔离
 *          - TC-FR-02: 非临时母岗锚点 Bot 强退硬拒 (-207019) + host_stop_ex(force=true)
 *          - TC-FR-03: R3-1 结算非空 streaming->aborted + 删除空 streaming 占位 +
 *                      F-5 归档 dm_bot + WORKER_FORCE_RETIRED 不回声唤醒主控
 *          - TC-SG-01: ANOM-11 冷却守卫 + allow_cooled_down 覆盖 + 项目 allowed_exec_devices
 *                      冷缓存 DB 回退硬锁
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "biz/workspace/bf_biz_workspace_priv.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define fr_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define fr_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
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
    if (0 != strcmp((a), (b)))                                                                     \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__, (a), (b));               \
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
    fr_sleep_ms(3u);
  }
}

static uint32 g_u32ForceCancelCalls = 0u;
static int64 g_i64LastForceCancelBot = 0;
static uint32 g_u32RetireStopCalls = 0u;
static uint32 g_u32ManagerWakeCalls = 0u;

static int64 test__on_force_cancel_turn(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  g_u32ForceCancelCalls++;
  g_i64LastForceCancelBot = i64BotID;
  return 1;
}

static uint32 test__on_worker_retire_stop(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)i64BotID;
  (void)pvUser;
  g_u32RetireStopCalls++;
  return 1u;
}

static void test__on_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  (void)pvUser;
  if ((NULL != pstDisp) && (10 == pstDisp->i64BotID))
  {
    g_u32ManagerWakeCalls++;
  }
}

typedef struct fr_sql_ctx
{
  const char *pcSql;
  int64 i64Param1;
  int64 i64Val;
  char acText[256];
  int iPending;
  int iRc;
} fr_sql_ctx_st;

static int fr__exec_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  fr_sql_ctx_st *pstC = (fr_sql_ctx_st *)pvUser;
  return dm_db_exec(pstDb, pstC->pcSql);
}

static int fr__qstr_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  fr_sql_ctx_st *pstC = (fr_sql_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstC->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (pstC->i64Param1 > 0)
    (void)dm_db_bind_int64(pstS, 1, pstC->i64Param1);
  if (DM_DB_ROW == dm_db_step(pstS))
    bf_str_copy(pstC->acText, sizeof(pstC->acText), dm_db_col_text(pstS, 0));
  dm_db_finalize(pstS);
  return DM_OK;
}

static int fr__qint_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  fr_sql_ctx_st *pstC = (fr_sql_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstC->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (pstC->i64Param1 > 0)
    (void)dm_db_bind_int64(pstS, 1, pstC->i64Param1);
  if (DM_DB_ROW == dm_db_step(pstS))
    pstC->i64Val = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}

static void fr__sql_done(dm_in int iRc, dm_io void *pvUser)
{
  fr_sql_ctx_st *pstC = (fr_sql_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static int exec_sql_sync(const char *pcSql)
{
  fr_sql_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  stC.iPending = 1;
  if (DM_OK != dm_db_submit(fr__exec_db, fr__sql_done, &stC))
    return DM_IO;
  wait_zero(&stC.iPending);
  return stC.iRc;
}

static int query_str_sync(const char *pcSql, int64 i64Param1, char *pcOut, size_t uCap)
{
  fr_sql_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  stC.i64Param1 = i64Param1;
  stC.iPending = 1;
  if (DM_OK != dm_db_submit(fr__qstr_db, fr__sql_done, &stC))
    return DM_IO;
  wait_zero(&stC.iPending);
  bf_str_copy(pcOut, uCap, stC.acText);
  return stC.iRc;
}

static int64 query_int_sync(const char *pcSql, int64 i64Param1)
{
  fr_sql_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  stC.i64Param1 = i64Param1;
  stC.iPending = 1;
  if (DM_OK != dm_db_submit(fr__qint_db, fr__sql_done, &stC))
    return -1;
  wait_zero(&stC.iPending);
  return stC.i64Val;
}

typedef struct spawn_wait
{
  int iPending;
  int iRc;
  bf_chat_worker_spawn_out_st stOut;
} spawn_wait_st;

static void on_spawn_done(dm_in int iRc, dm_in const bf_chat_worker_spawn_out_st *pstOut,
                          dm_io void *pvUser)
{
  spawn_wait_st *pstW = (spawn_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

typedef struct retire_wait
{
  int iPending;
  int iRc;
  bf_chat_worker_retire_out_st stOut;
} retire_wait_st;

static void on_retire_done(dm_in int iRc, dm_in const bf_chat_worker_retire_out_st *pstOut,
                           dm_io void *pvUser)
{
  retire_wait_st *pstW = (retire_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

typedef struct host_stop_wait
{
  int iPending;
  int iRc;
  bf_chat_worker_host_stop_out_st stOut;
} host_stop_wait_st;

static void on_host_stop_done(dm_in int iRc, dm_in const bf_chat_worker_host_stop_out_st *pstOut,
                              dm_io void *pvUser)
{
  host_stop_wait_st *pstW = (host_stop_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

static int tc_fr_01_and_03_force_retire_isolation_and_streaming(void)
{
  bf_chat_worker_retire_in_st stRet;
  retire_wait_st stW;
  char acBuf[64];

  ASSERT_EQ(
      DM_OK,
      exec_sql_sync(
          "INSERT OR REPLACE INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) "
          "VALUES(1,'pj_fr1','FR Proj',10,1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_bot(id,bot_uid,proj_id,name,role_name,exec_device_id,ephemeral,retired_ms,created_"
          "ms,updated_ms) "
          "VALUES(10,'bot_mgr_fr',1,'Mgr','manager','dev_desktop',0,0,1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_bot(id,bot_uid,proj_id,name,role_name,exec_device_id,parent_bot_uid,ephemeral,"
          "retired_ms,created_ms,updated_ms) "
          "VALUES(20,'bot_w_fr',1,'W1','worker','dev_desktop','bot_mgr_fr',1,0,1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_bot(id,bot_uid,proj_id,name,role_name,exec_device_id,ephemeral,retired_ms,created_"
          "ms,updated_ms) "
          "VALUES(30,'bot_peer_fr',1,'Peer','worker','dev_desktop',0,0,1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_conv(id,conv_uid,proj_id,kind,title,dissolved,created_ms,updated_ms) "
          "VALUES(201,'c_dm_h',1,'dm_human','W1',0,1000,1000);"
          "INSERT OR REPLACE INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES(201,20,1000);"
          "INSERT OR REPLACE INTO "
          "chat_conv(id,conv_uid,proj_id,kind,title,dissolved,created_ms,updated_ms) "
          "VALUES(202,'c_dm_b',1,'dm_bot','W1-Peer',0,1000,1000);"
          "INSERT OR REPLACE INTO chat_conv_member(conv_id,bot_id,joined_ms) "
          "VALUES(202,20,1000),(202,30,1000);"
          "INSERT OR REPLACE INTO "
          "chat_conv(id,conv_uid,proj_id,kind,title,dissolved,created_ms,updated_ms) "
          "VALUES(203,'c_grp',1,'named_group','Group',0,1000,1000);"
          "INSERT OR REPLACE INTO chat_conv_member(conv_id,bot_id,joined_ms) "
          "VALUES(203,20,1000),(203,30,1000);"
          "INSERT OR REPLACE INTO "
          "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
          "VALUES(701,'tu_701',1,201,20,'streaming',1000,0);"
          /* 1) Human QUEUED msg to worker -> MUST become WITHDRAWN */
          "INSERT OR REPLACE INTO "
          "chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,body_text,queue_"
          "state,status,created_ms,updated_ms) "
          "VALUES(801,'m_q_dmh',201,1,'human',0,'text','hi','QUEUED','done',1000,1000);"
          /* 2) Worker-sent QUEUED msg to peer in dm_bot -> MUST stay QUEUED */
          "INSERT OR REPLACE INTO "
          "chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,body_text,queue_"
          "state,status,created_ms,updated_ms) "
          "VALUES(802,'m_q_dmb',202,1,'bot',20,'text','to peer','QUEUED','done',1000,1000);"
          /* 3) Shared named_group QUEUED msg -> MUST stay QUEUED */
          "INSERT OR REPLACE INTO "
          "chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,body_text,queue_"
          "state,status,created_ms,updated_ms) "
          "VALUES(803,'m_q_grp',203,1,'human',0,'text','group msg','QUEUED','done',1000,1000);"
          /* 4) Non-empty streaming msg -> MUST become aborted */
          "INSERT OR REPLACE INTO "
          "chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,body_text,queue_"
          "state,turn_id,status,created_ms,updated_ms) "
          "VALUES(804,'m_st_nonempty',201,2,'bot',20,'reply','half "
          "answer','SENT',701,'streaming',1000,1000);"
          /* 5) Empty streaming placeholder (default blocks_json='[]') -> MUST be physically DELETEd
           */
          "INSERT OR REPLACE INTO "
          "chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,body_text,"
          "thinking_text,blocks_json,queue_state,turn_id,status,created_ms,updated_ms) "
          "VALUES(805,'m_st_empty',201,3,'bot',20,'reply','','','[]','SENT',701,'streaming',1000,"
          "1000);"
          /* Pending wake for worker 20 & peer 30 */
          "INSERT OR REPLACE INTO "
          "chat_unread_pending(conv_id,bot_id,msg_id,conv_seq,want_wake,consumed_turn_id,created_"
          "ms) "
          "VALUES(203,20,803,1,2,0,1000),(203,30,803,1,2,0,1000);"
          /* Dangling DOING task on worker 20 */
          "INSERT OR REPLACE INTO "
          "task_item(id,task_uid,proj_id,assignee_bot_id,title,status,created_ms,updated_ms) "
          "VALUES(901,'tk_fr1',1,20,'Hung Worker Task','DOING',1000,1000);"));

  /* Default retire (force_stop_busy=false) MUST fail with BF_CHAT_E_WORKER_BUSY */
  memset(&stRet, 0, sizeof(stRet));
  stRet.i64CallerBotID = 10;
  stRet.i64CallerProjID = 1;
  stRet.i64BotID = 20;
  stRet.bForceStopBusy = DM_FALSE;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(DM_OK, bf_chat_worker_retire(&stRet, on_retire_done, &stW));
  wait_zero(&stW.iPending);
  ASSERT_EQ(BF_CHAT_E_WORKER_BUSY, stW.iRc);

  /* Force retire (force_stop_busy=true) MUST succeed with exact surgical cleanup */
  g_u32ForceCancelCalls = 0u;
  g_u32ManagerWakeCalls = 0u;
  stRet.bForceStopBusy = DM_TRUE;
  stRet.pcReason = "stuck_recovery";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(DM_OK, bf_chat_worker_retire(&stRet, on_retire_done, &stW));
  wait_zero(&stW.iPending);
  pump_ms(60u);

  ASSERT_EQ(DM_OK, stW.iRc);
  ASSERT_EQ(DM_TRUE, stW.stOut.bForceStoppedBusy);
  ASSERT_EQ(1u, stW.stOut.u32AbortedTurns);
  ASSERT_TRUE(stW.stOut.i64RetiredMs > 0);
  ASSERT_EQ(1u, g_u32ForceCancelCalls);
  ASSERT_EQ(20, g_i64LastForceCancelBot);

  /* chat_turn aborted with finished_ms > 0 */
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 701, acBuf, sizeof(acBuf)));
  ASSERT_STR_EQ(acBuf, "aborted");
  ASSERT_TRUE(query_int_sync("SELECT finished_ms FROM chat_turn WHERE id=?1;", 701) > 0);

  /* dm_human QUEUED withdrawn; worker-sent dm_bot & shared named_group preserved! */
  ASSERT_EQ(DM_OK, query_str_sync("SELECT queue_state FROM chat_msg WHERE id=?1;", 801, acBuf,
                                  sizeof(acBuf)));
  ASSERT_STR_EQ(acBuf, "WITHDRAWN");
  ASSERT_EQ(DM_OK, query_str_sync("SELECT queue_state FROM chat_msg WHERE id=?1;", 802, acBuf,
                                  sizeof(acBuf)));
  ASSERT_STR_EQ(acBuf, "QUEUED");
  ASSERT_EQ(DM_OK, query_str_sync("SELECT queue_state FROM chat_msg WHERE id=?1;", 803, acBuf,
                                  sizeof(acBuf)));
  ASSERT_STR_EQ(acBuf, "QUEUED");

  /* Non-empty streaming -> aborted; empty placeholder (blocks_json='[]') physically deleted & 0
   * sync */
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT status FROM chat_msg WHERE id=?1;", 804, acBuf, sizeof(acBuf)));
  ASSERT_STR_EQ(acBuf, "aborted");
  ASSERT_EQ(0, query_int_sync("SELECT COUNT(*) FROM chat_msg WHERE id=?1;", 805));
  ASSERT_EQ(
      0, query_int_sync("SELECT COUNT(*) FROM sync_entity_hash WHERE entity_uid='m_st_empty';", 0));

  /* chat_unread_pending cleared only for bot 20, peer 30 untouched */
  ASSERT_EQ(
      -1,
      query_int_sync(
          "SELECT consumed_turn_id FROM chat_unread_pending WHERE conv_id=203 AND bot_id=?1;", 20));
  ASSERT_EQ(
      0,
      query_int_sync(
          "SELECT consumed_turn_id FROM chat_unread_pending WHERE conv_id=203 AND bot_id=?1;", 30));

  /* F-5: dm_bot conv archived (dissolved=1) */
  ASSERT_EQ(1, query_int_sync("SELECT dissolved FROM chat_conv WHERE id=?1;", 202));

  /* DOING task -> BLOCKED, and NO redundant manager self-wake on WORKER_FORCE_RETIRED */
  ASSERT_EQ(DM_OK,
            query_str_sync("SELECT status FROM task_item WHERE id=?1;", 901, acBuf, sizeof(acBuf)));
  ASSERT_STR_EQ(acBuf, "BLOCKED");
  ASSERT_EQ(0u, g_u32ManagerWakeCalls);
  return 0;
}

static int tc_fr_02_non_ephemeral_and_host_stop_ex(void)
{
  bf_chat_worker_retire_in_st stRet;
  retire_wait_st stW;
  host_stop_wait_st stH;

  /* Anchor bot 10 (ephemeral=0) MUST be rejected even with force_stop_busy=true */
  memset(&stRet, 0, sizeof(stRet));
  stRet.i64CallerBotID = 10;
  stRet.i64CallerProjID = 1;
  stRet.i64BotID = 10;
  stRet.bForceStopBusy = DM_TRUE;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(DM_OK, bf_chat_worker_retire(&stRet, on_retire_done, &stW));
  wait_zero(&stW.iPending);
  ASSERT_EQ(BF_CHAT_E_WORKER_NOT_EPHEMERAL, stW.iRc);

  /* host_stop_ex(force_stop_busy=true) bypasses busy check and invokes force cancel hook */
  ASSERT_EQ(
      DM_OK,
      exec_sql_sync("INSERT OR REPLACE INTO "
                    "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
                    "VALUES(702,'tu_702',1,201,30,'streaming',1000,0);"));
  g_u32ForceCancelCalls = 0u;
  memset(&stH, 0, sizeof(stH));
  stH.iPending = 1;
  ASSERT_EQ(DM_OK, bf_chat_worker_host_stop_ex(30, NULL, "remote_force", DM_TRUE, on_host_stop_done,
                                               &stH));
  wait_zero(&stH.iPending);
  ASSERT_EQ(DM_OK, stH.iRc);
  ASSERT_EQ(1u, g_u32ForceCancelCalls);
  ASSERT_EQ(30, g_i64LastForceCancelBot);
  return 0;
}

static int tc_sg_01_cooldown_and_project_device_pin_cold_cache(void)
{
  bf_chat_worker_spawn_in_st stSp;
  spawn_wait_st stW;
  bf_cluster_cooldown_cfg_st stCfg;

  ASSERT_EQ(DM_OK,
            exec_sql_sync(
                "INSERT OR REPLACE INTO "
                "chat_bot_device_binding(bot_id,device_id,vendor,model,effort,perm_mode,enabled,"
                "updated_ms) "
                "VALUES(10,'dev_desktop','agy','m','medium','default',1,1000);"
                "UPDATE chat_proj SET allowed_exec_devices_json='[\"dev_desktop\"]' WHERE id=1;"));

  /* Force cold cache to verify P2-1 DB fallback in bf_ws_is_proj_exec_dev_allowed_db */
  ws__cache_exec_devs_remove(1);

  /* 1) Spawn onto device outside allowed_exec_devices_json -> BF_MCP_E_FORBIDDEN */
  memset(&stSp, 0, sizeof(stSp));
  stSp.i64CallerBotID = 10;
  stSp.i64CallerProjID = 1;
  stSp.i64ParentBotID = 10;
  stSp.pcLabel = "blocked-mac";
  stSp.pcExecDeviceID = "dev_mac_mini";
  stSp.pcVendor = "agy";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(DM_OK, bf_chat_worker_spawn(&stSp, on_spawn_done, &stW));
  wait_zero(&stW.iPending);
  ASSERT_EQ(BF_MCP_E_FORBIDDEN, stW.iRc);

  /* 2) Cooled-down (dev_desktop, agy) blocks spawn when allow_cooled_down=false */
  bf_cluster_cooldown_reset_all();
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.u32MinTtlMs = 50u;
  bf_cluster_cooldown_set_cfg(&stCfg);
  bf_cluster_cooldown_mark("dev_desktop", "agy", "QUOTA_EXHAUSTED", "quota", 120u, 0,
                           "retry_after");

  stSp.pcLabel = "cd-blocked";
  stSp.pcExecDeviceID = "dev_desktop";
  stSp.bAllowCooledDown = DM_FALSE;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(DM_OK, bf_chat_worker_spawn(&stSp, on_spawn_done, &stW));
  wait_zero(&stW.iPending);
  ASSERT_EQ(BF_CLUSTER_E_VENDOR_COOLDOWN, stW.iRc);

  /* 3) allow_cooled_down=true succeeds with cooldown_warning */
  stSp.pcLabel = "cd-override";
  stSp.bAllowCooledDown = DM_TRUE;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(DM_OK, bf_chat_worker_spawn(&stSp, on_spawn_done, &stW));
  wait_zero(&stW.iPending);
  ASSERT_EQ(DM_OK, stW.iRc);
  ASSERT_EQ(DM_TRUE, stW.stOut.bCooldownWarning);
  ASSERT_TRUE(stW.stOut.u32CooldownRemainingSec > 0u);
  ASSERT_TRUE(stW.stOut.i64CooldownResetAtMs > 0);

  /* 4) After cooldown expires, normal spawn (allow_cooled_down=false) succeeds automatically! */
  fr_sleep_ms(160u);
  stSp.pcLabel = "cd-recovered";
  stSp.bAllowCooledDown = DM_FALSE;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ(DM_OK, bf_chat_worker_spawn(&stSp, on_spawn_done, &stW));
  wait_zero(&stW.iPending);
  ASSERT_EQ(DM_OK, stW.iRc);
  ASSERT_EQ(DM_FALSE, stW.stOut.bCooldownWarning);
  return 0;
}

int main(void)
{
  char acDir[256];
  char acDbPath[320];
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_task_hooks_st stTaskHooks;
  int iRc = 0;

  (void)snprintf(acDir, sizeof(acDir), "bf620_fr_test_%lld", (long long)bf_now_utc_ms());
  (void)dm_fs_mkdir_p(acDir, 0700);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/test.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(DM_OK, dm_db_open(acDbPath));
  ASSERT_EQ(DM_OK, bf_svc_sched_init(DM_TRUE, 1u));
  ASSERT_EQ(DM_OK, bf_svc_push_init(NULL));
  ASSERT_EQ(DM_OK, bf_svc_sync_init(NULL));
  ASSERT_EQ(DM_OK, bf_svc_sec_init(NULL));

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_desktop";
  stWsHooks.pcLocalOs = dm_os_platform_tag();
  ASSERT_EQ(DM_OK, bf_biz_workspace_init(&stWsHooks));

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_desktop";
  stChatHooks.pfOnDispatch = test__on_dispatch;
  stChatHooks.pfOnWorkerRetireStop = test__on_worker_retire_stop;
  stChatHooks.pfOnWorkerForceCancelTurn = test__on_force_cancel_turn;
  ASSERT_EQ(DM_OK, bf_biz_chat_init(&stChatHooks));

  memset(&stTaskHooks, 0, sizeof(stTaskHooks));
  ASSERT_EQ(DM_OK, bf_biz_task_init(&stTaskHooks));
  dm_set_init_phase(DM_FALSE);

  if (0 == iRc)
    iRc = tc_fr_01_and_03_force_retire_isolation_and_streaming();
  if (0 == iRc)
    iRc = tc_fr_02_non_ephemeral_and_host_stop_ex();
  if (0 == iRc)
    iRc = tc_sg_01_cooldown_and_project_device_pin_cold_cache();

  bf_cluster_cooldown_reset_all();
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
    printf("[PASS] test_bf620_worker_force_retire (TC-FR-01..03, TC-SG-01)\n");
  }
  return iRc;
}
