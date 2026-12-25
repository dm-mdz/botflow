/**
 ******************************************************************************
 * @file    test_bf613_worker_db.c
 * @brief   BF-613 W1-A 核心持久化、四道铁门、150+历史隔离、同步/导库/拷贝单测
 *          覆盖 TC-613-01 .. TC-613-07 及 TC-613-09 离线收缩同步补停。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/screen.h>

#include "biz/chat/bf_biz_chat.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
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
    if (0 != strcmp((a), (b)))                                                                     \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s ('%s') != %s ('%s')\n", __FILE__, __LINE__, #a, (a), #b,   \
              (b));                                                                                \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static uint32 g_u32StopHookCalls = 0u;
static int64 g_i64StopHookLastBot = 0;

static uint32 test__on_worker_retire_stop(dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  g_u32StopHookCalls++;
  g_i64StopHookLastBot = i64BotID;
  return 1u;
}

static bool_t test__is_exec_dev_allowed(dm_in const char *pcDeviceID, dm_io void *pvUser)
{
  (void)pvUser;
  if ((NULL != pcDeviceID) && (0 == strcmp(pcDeviceID, "dev_phone_ios")))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t test__is_dev_online(dm_in const char *pcDeviceID, dm_io void *pvUser)
{
  (void)pcDeviceID;
  (void)pvUser;
  return DM_TRUE;
}

static void wait_until_zero(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void make_temp_dir(char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8Rand, 0, sizeof(au8Rand));
  ASSERT_EQ_INT(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf613_w1a_%u_%02x%02x%02x%02x", acTmp, (unsigned)dm_os_getpid(),
                 (unsigned)au8Rand[0], (unsigned)au8Rand[1], (unsigned)au8Rand[2],
                 (unsigned)au8Rand[3]);
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

/* ======================== 异步回调等待器 ======================== */

typedef struct proj_create_wait
{
  int iPending;
  int iRc;
  bf_ws_proj_create_res_st stRes;
} proj_create_wait_st;

static void on_proj_create(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                           dm_io void *pvUser)
{
  proj_create_wait_st *pstW = (proj_create_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stRes = *pstRes;
  }
  pstW->iPending = 0;
}

typedef struct proj_get_wait
{
  int iPending;
  int iRc;
  bf_proj_st stProj;
} proj_get_wait_st;

static void on_proj_get(dm_in int iRc, dm_in const bf_proj_st *pstProj, dm_io void *pvUser)
{
  proj_get_wait_st *pstW = (proj_get_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstProj)
  {
    pstW->stProj = *pstProj;
  }
  pstW->iPending = 0;
}

typedef struct id_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
} id_wait_st;

static void on_id(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvUser)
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

static void on_bot_create(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                          dm_io void *pvUser)
{
  bot_create_wait_st *pstW = (bot_create_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct bot_get_wait
{
  int iPending;
  int iRc;
  bf_chat_bot_st stBot;
} bot_get_wait_st;

static void on_bot_get(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot, dm_io void *pvUser)
{
  bot_get_wait_st *pstW = (bot_get_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstBot)
  {
    pstW->stBot = *pstBot;
  }
  pstW->iPending = 0;
}

typedef struct bot_list_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  bf_chat_bot_st astBots[16];
} bot_list_wait_st;

static void on_bot_list(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots, dm_in uint32 u32Count,
                        dm_io void *pvUser)
{
  bot_list_wait_st *pstW = (bot_list_wait_st *)pvUser;
  uint32 u32Cp = (u32Count < 16u) ? u32Count : 16u;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  if ((NULL != pastBots) && (u32Cp > 0u))
  {
    memcpy(pstW->astBots, pastBots, u32Cp * sizeof(bf_chat_bot_st));
  }
  pstW->iPending = 0;
}

typedef struct spawn_wait
{
  int iPending;
  int iRc;
  bf_chat_worker_spawn_out_st stOut;
} spawn_wait_st;

static void on_spawn(dm_in int iRc, dm_in const bf_chat_worker_spawn_out_st *pstOut,
                     dm_io void *pvUser)
{
  spawn_wait_st *pstW = (spawn_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct precheck_wait
{
  int iPending;
  int iRc;
  bf_chat_worker_retire_precheck_out_st stOut;
} precheck_wait_st;

static void on_precheck(dm_in int iRc, dm_in const bf_chat_worker_retire_precheck_out_st *pstOut,
                        dm_io void *pvUser)
{
  precheck_wait_st *pstW = (precheck_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct host_stop_wait
{
  int iPending;
  int iRc;
  bf_chat_worker_host_stop_out_st stOut;
} host_stop_wait_st;

static void on_host_stop(dm_in int iRc, dm_in const bf_chat_worker_host_stop_out_st *pstOut,
                         dm_io void *pvUser)
{
  host_stop_wait_st *pstW = (host_stop_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct retire_wait
{
  int iPending;
  int iRc;
  bf_chat_worker_retire_out_st stOut;
} retire_wait_st;

static void on_retire(dm_in int iRc, dm_in const bf_chat_worker_retire_out_st *pstOut,
                      dm_io void *pvUser)
{
  retire_wait_st *pstW = (retire_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct wake_wait
{
  int iPending;
  int iRc;
  bf_chat_worker_wake_out_st stOut;
} wake_wait_st;

static void on_wake(dm_in int iRc, dm_in const bf_chat_worker_wake_out_st *pstOut,
                    dm_io void *pvUser)
{
  wake_wait_st *pstW = (wake_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct retired_list_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  uint32 u32Total;
  bool_t bHasMore;
  bf_chat_bot_st astBots[64];
} retired_list_wait_st;

static void on_retired_list(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
                            dm_in uint32 u32Count, dm_in uint32 u32Total, dm_in bool_t bHasMore,
                            dm_io void *pvUser)
{
  retired_list_wait_st *pstW = (retired_list_wait_st *)pvUser;
  uint32 u32Cp = (u32Count < 64u) ? u32Count : 64u;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  pstW->u32Total = u32Total;
  pstW->bHasMore = bHasMore;
  if ((NULL != pastBots) && (u32Cp > 0u))
  {
    memcpy(pstW->astBots, pastBots, u32Cp * sizeof(bf_chat_bot_st));
  }
  pstW->iPending = 0;
}

typedef struct send_wait
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} send_wait_st;

static void on_send(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut, dm_io void *pvUser)
{
  send_wait_st *pstW = (send_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct ws_dir_wait
{
  int iPending;
  int iRc;
  bf_ws_bot_dir_st stData;
} ws_dir_wait_st;

static void on_ws_dir(dm_in int iRc, dm_in const bf_ws_bot_dir_st *pstData, dm_io void *pvUser)
{
  ws_dir_wait_st *pstW = (ws_dir_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstData)
  {
    pstW->stData = *pstData;
  }
  pstW->iPending = 0;
}

typedef struct sql_job
{
  int iPending;
  int iRc;
  const char *pcSql;
  int64 i64Out;
} sql_job_st;

static int run_sql_exec_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_job_st *pstJ = (sql_job_st *)pvUser;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static int run_sql_scalar_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_job_st *pstJ = (sql_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstJ->i64Out = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void on_sql_done(dm_in int iRc, dm_io void *pvUser)
{
  sql_job_st *pstJ = (sql_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static void exec_sql(const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  ASSERT_EQ_INT(dm_db_submit(run_sql_exec_db, on_sql_done, &stJ), DM_OK);
  wait_until_zero(&stJ.iPending);
  ASSERT_EQ_INT(stJ.iRc, DM_OK);
}

static int64 query_scalar(const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  ASSERT_EQ_INT(dm_db_submit(run_sql_scalar_db, on_sql_done, &stJ), DM_OK);
  wait_until_zero(&stJ.iPending);
  ASSERT_EQ_INT(stJ.iRc, DM_OK);
  return stJ.i64Out;
}

/* ======================== TC-613-01: v7 -> v8 迁移与三级降级 ======================== */

static void test_tc01_migration_and_v7_preload(const char *pcDir)
{
  char acDbPath[512];
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stHooks;
  char acPath[512];
  bool_t bExists = DM_FALSE;

  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/tc01_v7.db", pcDir);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);

  /* 1. 构造 v7 老库（无 parent_bot_uid / ephemeral / retired_ms 列） */
  {
    dm_db_st *pstDb = dm_db_init_handle();
    ASSERT_TRUE(NULL != pstDb);
    ASSERT_EQ_INT(
        dm_db_exec(
            pstDb,
            "CREATE TABLE IF NOT EXISTS dm_schema_version ("
            "  mod TEXT PRIMARY KEY, ver INTEGER NOT NULL, updated_ms INTEGER NOT NULL);"
            "INSERT OR REPLACE INTO dm_schema_version(mod, ver, updated_ms) "
            "VALUES('biz_chat', 7, 1000);"
            "CREATE TABLE chat_bot ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT, bot_uid TEXT NOT NULL UNIQUE,"
            "  proj_id INTEGER NOT NULL, role_id INTEGER NOT NULL DEFAULT 0,"
            "  group_id INTEGER NOT NULL DEFAULT 0, name TEXT NOT NULL,"
            "  avatar_json TEXT NOT NULL DEFAULT '{}', pinned INTEGER NOT NULL DEFAULT 0,"
            "  hidden INTEGER NOT NULL DEFAULT 0, sort_order INTEGER NOT NULL DEFAULT 0,"
            "  handoff_summary INTEGER NOT NULL DEFAULT 1, exec_device_id TEXT NOT NULL DEFAULT '',"
            "  bind_epoch INTEGER NOT NULL DEFAULT 1, created_ms INTEGER NOT NULL,"
            "  updated_ms INTEGER NOT NULL, role_name TEXT NOT NULL DEFAULT '',"
            "  handoff_summary_text TEXT NOT NULL DEFAULT '',"
            "  handoff_updated_ms INTEGER NOT NULL DEFAULT 0);"
            "INSERT INTO chat_bot(bot_uid, proj_id, name, exec_device_id, created_ms, updated_ms) "
            "VALUES('uid_v7_resident', 1, 'LegacyBot', 'dev_local', 1000, 1000);"
            "CREATE TABLE ws_bot_work_dir ("
            "  bot_uid TEXT NOT NULL, device_id TEXT NOT NULL,"
            "  local_work_dir TEXT NOT NULL DEFAULT '', path_exists INTEGER NOT NULL DEFAULT 0,"
            "  updated_ms INTEGER NOT NULL DEFAULT 0, PRIMARY KEY (bot_uid, device_id));"
            "INSERT INTO ws_bot_work_dir(bot_uid, device_id, local_work_dir, path_exists, "
            "updated_ms) VALUES('uid_v7_resident', 'dev_local', '/tmp/v7_dir', 1, 1000);"),
        DM_OK);
  }

  /* 2. 先启 workspace_init（严格复现 main_hooks 启动顺序）：Level 2 降级应成功预载 */
  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_local";
  stWsHooks.pcLocalOs = dm_os_platform_tag();
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsHooks), DM_OK);
  ASSERT_EQ_INT(
      bf_ws_resolve_bot_dir("uid_v7_resident", "dev_local", acPath, sizeof(acPath), &bExists),
      DM_OK);
  ASSERT_EQ_STR(acPath, "/tmp/v7_dir");

  /* 3. 再启 biz_chat_init：自动执行 Migration #8，校验 schema 版本与索引 */
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev_local";
  ASSERT_EQ_INT(bf_biz_chat_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ_INT(query_scalar("SELECT ver FROM dm_schema_version WHERE mod='biz_chat';"), 13);
  ASSERT_EQ_INT(query_scalar("SELECT COUNT(*) FROM sqlite_master WHERE type='index' "
                             "AND name IN ('idx_chat_bot_parent_retired', "
                             "'idx_chat_bot_active_ephemeral');"),
                2);
  ASSERT_EQ_INT(query_scalar("SELECT COUNT(*) FROM chat_bot WHERE bot_uid='uid_v7_resident' "
                             "AND parent_bot_uid='' AND ephemeral=0 AND retired_ms=0 "
                             "AND org_role='worker';"),
                1);

  /* 4. 写入已收缩分身目录后重启 workspace + chat 验证幂等迁移与 Level 1 排除已收缩分身 */
  exec_sql("INSERT INTO chat_bot(bot_uid, proj_id, name, exec_device_id, created_ms, updated_ms, "
           "parent_bot_uid, ephemeral, retired_ms, hidden) "
           "VALUES('uid_v8_ret', 1, 'RetBot', 'dev_local', 2000, 2000, "
           "'uid_v7_resident', 1, 3000, 1);"
           "INSERT INTO ws_bot_work_dir(bot_uid, device_id, local_work_dir, path_exists, "
           "updated_ms) VALUES('uid_v8_ret', 'dev_local', '/tmp/ret_dir', 1, 2000);");

  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  dm_db_close();

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsHooks), DM_OK);
  ASSERT_EQ_INT(bf_biz_chat_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ_INT(
      bf_ws_resolve_bot_dir("uid_v7_resident", "dev_local", acPath, sizeof(acPath), &bExists),
      DM_OK);
  ASSERT_EQ_INT(bf_ws_resolve_bot_dir("uid_v8_ret", "dev_local", acPath, sizeof(acPath), &bExists),
                DM_NOT_FOUND);

  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  dm_db_close();
  printf("[PASS] TC-613-01 migration #8 & v7->v8 3-level preload\n");
}

/* ======================== TC-613-02..06: 四道铁门与 150 历史隔离 ======================== */

static void test_tc02_to_06_gates_and_isolation(const char *pcDir)
{
  char acDbPath[512];
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stHooks;
  proj_create_wait_st stPW;
  id_wait_st stRW;
  bot_create_wait_st stBC;
  int64 i64ProjID = 0;
  int64 i64RoleID = 0;
  int64 i64ParentID = 0;
  char acParentUID[BF_CHAT_UID_CAP];
  int64 i64Worker1 = 0;
  char acWorker1UID[BF_CHAT_UID_CAP];
  int64 i64Worker1Conv = 0;
  int64 i64RolesBefore = 0;

  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/tc02_06.db", pcDir);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_local";
  stWsHooks.pcLocalOs = dm_os_platform_tag();
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev_local";
  stHooks.pfIsDeviceOnline = test__is_dev_online;
  stHooks.pfOnWorkerRetireStop = test__on_worker_retire_stop;
  stHooks.pfIsExecDeviceAllowed = test__is_exec_dev_allowed;
  ASSERT_EQ_INT(bf_biz_chat_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 创建项目 + 岗位 + 母岗（perm_mode=auto） */
  memset(&stPW, 0, sizeof(stPW));
  stPW.iPending = 1;
  {
    bf_ws_proj_create_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcName = "ElasticProj";
    stReq.pcDesc = "BF-613 test";
    ASSERT_EQ_INT(bf_ws_proj_create(&stReq, on_proj_create, &stPW), DM_OK);
    wait_until_zero(&stPW.iPending);
    ASSERT_EQ_INT(stPW.iRc, DM_OK);
    i64ProjID = stPW.stRes.i64ID;
  }

  memset(&stRW, 0, sizeof(stRW));
  stRW.iPending = 1;
  {
    bf_chat_role_st stRole;
    memset(&stRole, 0, sizeof(stRole));
    stRole.i64ProjID = i64ProjID;
    (void)snprintf(stRole.acName, sizeof(stRole.acName), "CoreDev");
    (void)snprintf(stRole.acRolePrompt, sizeof(stRole.acRolePrompt), "C11 expert");
    ASSERT_EQ_INT(bf_chat_role_upsert(&stRole, on_id, &stRW), DM_OK);
  }
  wait_until_zero(&stRW.iPending);
  ASSERT_EQ_INT(stRW.iRc, DM_OK);
  i64RoleID = stRW.i64ID;

  memset(&stBC, 0, sizeof(stBC));
  stBC.iPending = 1;
  {
    bf_chat_bot_create_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ProjID = i64ProjID;
    stIn.i64RoleID = i64RoleID;
    stIn.pcName = "CoreC";
    stIn.pcRole = "CoreDev";
    stIn.pcVendor = "agy";
    stIn.pcPermMode = "auto";
    stIn.pcExecDeviceID = "dev_local";
    ASSERT_EQ_INT(bf_chat_bot_create(&stIn, on_bot_create, &stBC), DM_OK);
    wait_until_zero(&stBC.iPending);
    ASSERT_EQ_INT(stBC.iRc, DM_OK);
    i64ParentID = stBC.stOut.i64BotID;
    (void)snprintf(acParentUID, sizeof(acParentUID), "%s", stBC.stOut.acBotUID);
  }
  i64RolesBefore = query_scalar("SELECT COUNT(*) FROM chat_role;");

  /* TC-613-02 & TC-613-04: 正常派生 + 零 role 克隆 + local work_dir */
  {
    spawn_wait_st stSW;
    bf_chat_worker_spawn_in_st stIn;
    char acPath[512];
    bool_t bEx = DM_FALSE;

    memset(&stSW, 0, sizeof(stSW));
    memset(&stIn, 0, sizeof(stIn));
    stSW.iPending = 1;
    stIn.i64CallerBotID = i64ParentID;
    stIn.i64CallerProjID = i64ProjID;
    stIn.i64ParentBotID = i64ParentID;
    stIn.pcWorkDir = pcDir;
    stIn.pcPermMode = "acceptEdits"; /* rank 2 <= parent rank 3(auto) */
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stIn, on_spawn, &stSW), DM_OK);
    wait_until_zero(&stSW.iPending);
    ASSERT_EQ_INT(stSW.iRc, DM_OK);
    ASSERT_EQ_INT(stSW.stOut.stBot.bEphemeral, DM_TRUE);
    ASSERT_EQ_INT(stSW.stOut.stBot.i64RetiredMs, 0);
    ASSERT_EQ_INT(stSW.stOut.stBot.i64ParentBotID, i64ParentID);
    ASSERT_EQ_STR(stSW.stOut.stBot.acParentBotUID, acParentUID);
    ASSERT_EQ_STR(stSW.stOut.stBot.acName, "CoreC-2");
    ASSERT_EQ_INT(stSW.stOut.stBot.i64RoleID, i64RoleID);
    ASSERT_EQ_STR(stSW.stOut.stBot.acPermMode, "acceptEdits");
    ASSERT_EQ_INT(stSW.stOut.u32ActiveWorkerCount, 1);
    ASSERT_EQ_INT(stSW.stOut.bNeedRemoteWorkDir, DM_FALSE);
    ASSERT_EQ_INT(query_scalar("SELECT COUNT(*) FROM chat_role;"), i64RolesBefore);
    ASSERT_EQ_INT(
        bf_ws_resolve_bot_dir(stSW.stOut.stBot.acBotUID, "dev_local", acPath, sizeof(acPath), &bEx),
        DM_OK);
    i64Worker1 = stSW.stOut.stBot.i64ID;
    i64Worker1Conv = stSW.stOut.stBot.i64DmConvID;
    (void)snprintf(acWorker1UID, sizeof(acWorker1UID), "%s", stSW.stOut.stBot.acBotUID);
  }

  /* TC-613-02: 深度硬锁 + 临时分身作调用者越权 + 跨项目越权 + 禁设 manager_bot_id + 禁 update
   * hidden */
  {
    spawn_wait_st stSW;
    bf_chat_worker_spawn_in_st stIn;
    proj_get_wait_st stUpdP;
    bf_ws_proj_update_req_st stUReq;
    bot_get_wait_st stUpdB;
    bf_chat_bot_update_in_st stBUpd;

    /* 分身二次派生 -> DEPTH */
    memset(&stSW, 0, sizeof(stSW));
    memset(&stIn, 0, sizeof(stIn));
    stSW.iPending = 1;
    stIn.i64ParentBotID = i64Worker1;
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stIn, on_spawn, &stSW), DM_OK);
    wait_until_zero(&stSW.iPending);
    ASSERT_EQ_INT(stSW.iRc, BF_CHAT_E_WORKER_DEPTH);

    /* 临时分身作为调用者 -> FORBIDDEN */
    memset(&stSW, 0, sizeof(stSW));
    memset(&stIn, 0, sizeof(stIn));
    stSW.iPending = 1;
    stIn.i64CallerBotID = i64Worker1;
    stIn.i64CallerProjID = i64ProjID;
    stIn.i64ParentBotID = i64ParentID;
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stIn, on_spawn, &stSW), DM_OK);
    wait_until_zero(&stSW.iPending);
    ASSERT_EQ_INT(stSW.iRc, BF_MCP_E_FORBIDDEN);

    /* 跨项目 -> FORBIDDEN */
    memset(&stSW, 0, sizeof(stSW));
    memset(&stIn, 0, sizeof(stIn));
    stSW.iPending = 1;
    stIn.i64CallerProjID = i64ProjID + 99;
    stIn.i64ParentBotID = i64ParentID;
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stIn, on_spawn, &stSW), DM_OK);
    wait_until_zero(&stSW.iPending);
    ASSERT_EQ_INT(stSW.iRc, BF_MCP_E_FORBIDDEN);

    /* chat.proj.update 设 manager_bot_id 为分身 -> DEPTH */
    memset(&stUpdP, 0, sizeof(stUpdP));
    memset(&stUReq, 0, sizeof(stUReq));
    stUpdP.iPending = 1;
    stUReq.i64ID = i64ProjID;
    stUReq.u32Mask = BF_PROJ_PATCH_MANAGER_BOT;
    stUReq.i64ManagerBotID = i64Worker1;
    ASSERT_EQ_INT(bf_ws_proj_update(&stUReq, on_proj_get, &stUpdP), DM_OK);
    wait_until_zero(&stUpdP.iPending);
    ASSERT_EQ_INT(stUpdP.iRc, BF_CHAT_E_WORKER_DEPTH);

    /* 普通 chat.bot.update 隐藏分身 -> DM_INVALID */
    memset(&stUpdB, 0, sizeof(stUpdB));
    memset(&stBUpd, 0, sizeof(stBUpd));
    stUpdB.iPending = 1;
    stBUpd.i64BotID = i64Worker1;
    stBUpd.u32BotMask = BF_BOT_UPD_HIDDEN;
    stBUpd.bHidden = DM_TRUE;
    ASSERT_EQ_INT(bf_chat_bot_update(&stBUpd, on_bot_get, &stUpdB), DM_OK);
    wait_until_zero(&stUpdB.iPending);
    ASSERT_EQ_INT(stUpdB.iRc, DM_INVALID);
  }

  /* TC-613-TIER2-SCALE: permanent Tier-2 worker under Foreman CAN spawn clone, depth=1 intact */
  {
    bot_create_wait_st stForeman;
    bot_create_wait_st stTier2;
    bot_get_wait_st stUpdF;
    bot_get_wait_st stUpdT2;
    bf_chat_bot_create_in_st stBIn;
    bf_chat_bot_update_in_st stBUpd;
    spawn_wait_st stSWClone;
    spawn_wait_st stSWDepth;
    spawn_wait_st stSWCaller;
    retire_wait_st stRet;
    bf_chat_worker_spawn_in_st stWIn;
    bf_chat_worker_retire_in_st stRIn;
    int64 i64ForemanID = 0;
    int64 i64Tier2ID = 0;
    int64 i64CloneID = 0;

    memset(&stForeman, 0, sizeof(stForeman));
    memset(&stBIn, 0, sizeof(stBIn));
    stForeman.iPending = 1;
    stBIn.i64ProjID = i64ProjID;
    stBIn.i64RoleID = i64RoleID;
    stBIn.pcName = "Tier1Foreman";
    stBIn.pcVendor = "agy";
    stBIn.pcModel = "gemini-2.5-pro";
    stBIn.pcPermMode = "auto";
    stBIn.pcExecDeviceID = "dev_local";
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create, &stForeman), DM_OK);
    wait_until_zero(&stForeman.iPending);
    ASSERT_EQ_INT(stForeman.iRc, DM_OK);
    i64ForemanID = stForeman.stOut.i64BotID;

    memset(&stUpdF, 0, sizeof(stUpdF));
    memset(&stBUpd, 0, sizeof(stBUpd));
    stUpdF.iPending = 1;
    stBUpd.i64BotID = i64ForemanID;
    stBUpd.u32BotMask = BF_BOT_UPD_ORG_ROLE;
    stBUpd.pcOrgRole = "foreman";
    ASSERT_EQ_INT(bf_chat_bot_update(&stBUpd, on_bot_get, &stUpdF), DM_OK);
    wait_until_zero(&stUpdF.iPending);
    ASSERT_EQ_INT(stUpdF.iRc, DM_OK);

    memset(&stTier2, 0, sizeof(stTier2));
    stTier2.iPending = 1;
    stBIn.pcName = "Tier2Spec";
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create, &stTier2), DM_OK);
    wait_until_zero(&stTier2.iPending);
    ASSERT_EQ_INT(stTier2.iRc, DM_OK);
    i64Tier2ID = stTier2.stOut.i64BotID;

    memset(&stUpdT2, 0, sizeof(stUpdT2));
    memset(&stBUpd, 0, sizeof(stBUpd));
    stUpdT2.iPending = 1;
    stBUpd.i64BotID = i64Tier2ID;
    stBUpd.u32BotMask = BF_BOT_UPD_PARENT_BOT_UID;
    stBUpd.pcParentBotUID = stUpdF.stBot.acBotUID;
    stBUpd.bSetParentBotUID = DM_TRUE;
    ASSERT_EQ_INT(bf_chat_bot_update(&stBUpd, on_bot_get, &stUpdT2), DM_OK);
    wait_until_zero(&stUpdT2.iPending);
    ASSERT_EQ_INT(stUpdT2.iRc, DM_OK);
    ASSERT_EQ_STR(stUpdT2.stBot.acParentBotUID, stUpdF.stBot.acBotUID);

    /* 1. Foreman spawns ephemeral clone from permanent Tier-2 worker -> DM_OK */
    memset(&stSWClone, 0, sizeof(stSWClone));
    memset(&stWIn, 0, sizeof(stWIn));
    stSWClone.iPending = 1;
    stWIn.i64CallerBotID = i64ForemanID;
    stWIn.i64CallerProjID = i64ProjID;
    stWIn.i64ParentBotID = i64Tier2ID;
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stWIn, on_spawn, &stSWClone), DM_OK);
    wait_until_zero(&stSWClone.iPending);
    ASSERT_EQ_INT(stSWClone.iRc, DM_OK);
    ASSERT_TRUE(DM_TRUE == stSWClone.stOut.stBot.bEphemeral);
    ASSERT_EQ_STR(stSWClone.stOut.stBot.acParentBotUID, stUpdT2.stBot.acBotUID);
    ASSERT_EQ_STR(stSWClone.stOut.stBot.acName, "Tier2Spec-2");
    i64CloneID = stSWClone.stOut.stBot.i64ID;

    /* 2. Spawning from the ephemeral clone -> BF_CHAT_E_WORKER_DEPTH */
    memset(&stSWDepth, 0, sizeof(stSWDepth));
    memset(&stWIn, 0, sizeof(stWIn));
    stSWDepth.iPending = 1;
    stWIn.i64ParentBotID = i64CloneID;
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stWIn, on_spawn, &stSWDepth), DM_OK);
    wait_until_zero(&stSWDepth.iPending);
    ASSERT_EQ_INT(stSWDepth.iRc, BF_CHAT_E_WORKER_DEPTH);

    /* 3. Ephemeral clone as caller -> BF_MCP_E_FORBIDDEN */
    memset(&stSWCaller, 0, sizeof(stSWCaller));
    memset(&stWIn, 0, sizeof(stWIn));
    stSWCaller.iPending = 1;
    stWIn.i64CallerBotID = i64CloneID;
    stWIn.i64CallerProjID = i64ProjID;
    stWIn.i64ParentBotID = i64Tier2ID;
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stWIn, on_spawn, &stSWCaller), DM_OK);
    wait_until_zero(&stSWCaller.iPending);
    ASSERT_EQ_INT(stSWCaller.iRc, BF_MCP_E_FORBIDDEN);

    /* 4. Retire clone -> DM_OK, Tier-2 permanent parent intact */
    memset(&stRet, 0, sizeof(stRet));
    memset(&stRIn, 0, sizeof(stRIn));
    stRet.iPending = 1;
    stRIn.i64BotID = i64CloneID;
    stRIn.pcReason = "tier2_scale_cleanup";
    ASSERT_EQ_INT(bf_chat_worker_retire(&stRIn, on_retire, &stRet), DM_OK);
    wait_until_zero(&stRet.iPending);
    ASSERT_EQ_INT(stRet.iRc, DM_OK);

    memset(&stUpdT2, 0, sizeof(stUpdT2));
    stUpdT2.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_get(i64Tier2ID, on_bot_get, &stUpdT2), DM_OK);
    wait_until_zero(&stUpdT2.iPending);
    ASSERT_EQ_INT(stUpdT2.iRc, DM_OK);
    ASSERT_TRUE(DM_FALSE == stUpdT2.stBot.bEphemeral);
    ASSERT_EQ_INT(stUpdT2.stBot.i64RetiredMs, 0);
    ASSERT_EQ_STR(stUpdT2.stBot.acParentBotUID, stUpdF.stBot.acBotUID);
  }
  printf("[PASS] TC-613-TIER2-SCALE permanent Tier-2 worker under Foreman clone & depth=1 guard\n");

  /* TC-613-04: 权限天花板拦截(auto->turbo) + 移动端(control_only)拦截 */
  {
    spawn_wait_st stSW;
    bf_chat_worker_spawn_in_st stIn;

    memset(&stSW, 0, sizeof(stSW));
    memset(&stIn, 0, sizeof(stIn));
    stSW.iPending = 1;
    stIn.i64ParentBotID = i64ParentID;
    stIn.pcPermMode = "turbo";
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stIn, on_spawn, &stSW), DM_OK);
    wait_until_zero(&stSW.iPending);
    ASSERT_EQ_INT(stSW.iRc, BF_MCP_E_FORBIDDEN);

    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ParentBotID = i64ParentID;
    stIn.pcExecDeviceID = "dev_phone_ios";
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stIn, on_spawn, &stSW), BF_MCP_E_FORBIDDEN);
  }
  printf("[PASS] TC-613-02 & TC-613-04 depth/caller/perm-ceiling/mobile gates\n");

  /* ANOM-3: 同项目存在同名常驻 Bot 时，自动编号与显式 label 均必须去重 */
  {
    bot_create_wait_st stResParent;
    bot_create_wait_st stResCollision;
    bf_chat_bot_create_in_st stBIn;
    spawn_wait_st stSWAuto;
    spawn_wait_st stSWLabel;
    bf_chat_worker_spawn_in_st stWIn;

    memset(&stResParent, 0, sizeof(stResParent));
    memset(&stBIn, 0, sizeof(stBIn));
    stResParent.iPending = 1;
    stBIn.i64ProjID = i64ProjID;
    stBIn.i64RoleID = i64RoleID;
    stBIn.pcName = "DedupRole";
    stBIn.pcVendor = "agy";
    stBIn.pcModel = "gemini-2.5-pro";
    stBIn.pcPermMode = "auto";
    stBIn.pcExecDeviceID = "dev_local";
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create, &stResParent), DM_OK);
    wait_until_zero(&stResParent.iPending);
    ASSERT_EQ_INT(stResParent.iRc, DM_OK);

    memset(&stResCollision, 0, sizeof(stResCollision));
    stResCollision.iPending = 1;
    stBIn.pcName = "DedupRole-2";
    ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_bot_create, &stResCollision), DM_OK);
    wait_until_zero(&stResCollision.iPending);
    ASSERT_EQ_INT(stResCollision.iRc, DM_OK);

    memset(&stSWAuto, 0, sizeof(stSWAuto));
    memset(&stWIn, 0, sizeof(stWIn));
    stSWAuto.iPending = 1;
    stWIn.i64ParentBotID = stResParent.stOut.i64BotID;
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stWIn, on_spawn, &stSWAuto), DM_OK);
    wait_until_zero(&stSWAuto.iPending);
    ASSERT_EQ_INT(stSWAuto.iRc, DM_OK);
    ASSERT_EQ_STR(stSWAuto.stOut.stBot.acName, "DedupRole-3");

    memset(&stSWLabel, 0, sizeof(stSWLabel));
    memset(&stWIn, 0, sizeof(stWIn));
    stSWLabel.iPending = 1;
    stWIn.i64ParentBotID = stResParent.stOut.i64BotID;
    stWIn.pcLabel = "DedupRole-2";
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stWIn, on_spawn, &stSWLabel), DM_OK);
    wait_until_zero(&stSWLabel.iPending);
    ASSERT_EQ_INT(stSWLabel.iRc, DM_OK);
    ASSERT_EQ_STR(stSWLabel.stOut.stBot.acName, "DedupRole-2-2");

    /* 收缩两枚测试分身，不干扰后续配额用例计数 */
    {
      retire_wait_st stR1;
      retire_wait_st stR2;
      bf_chat_worker_retire_in_st stRIn;
      memset(&stR1, 0, sizeof(stR1));
      memset(&stRIn, 0, sizeof(stRIn));
      stR1.iPending = 1;
      stRIn.i64BotID = stSWAuto.stOut.stBot.i64ID;
      ASSERT_EQ_INT(bf_chat_worker_retire(&stRIn, on_retire, &stR1), DM_OK);
      wait_until_zero(&stR1.iPending);
      ASSERT_EQ_INT(stR1.iRc, DM_OK);

      memset(&stR2, 0, sizeof(stR2));
      memset(&stRIn, 0, sizeof(stRIn));
      stR2.iPending = 1;
      stRIn.i64BotID = stSWLabel.stOut.stBot.i64ID;
      ASSERT_EQ_INT(bf_chat_worker_retire(&stRIn, on_retire, &stR2), DM_OK);
      wait_until_zero(&stR2.iPending);
      ASSERT_EQ_INT(stR2.iRc, DM_OK);
    }
    printf("[PASS] ANOM-3 worker auto-numbering & label dedup against resident bots\n");
  }

  /* TC-613-03 / ANOM-4: 用户拍板弹性分身硬上限 5u -> 7u：
   * 旧预期：已有 1 个活跃 + 并发 7 路 -> 4 成功 / 3 QUOTA / 总 5；
   * 新预期：已有 1 个活跃 + 并发 9 路 -> 6 成功 / 3 QUOTA / 总
   * 7（BF_CHAT_WORKER_MAX_ACTIVE_PER_PROJ=7u） */
  {
    spawn_wait_st astSW[9];
    bf_chat_worker_spawn_in_st stIn;
    uint32 u32I = 0u;
    uint32 u32Ok = 0u;
    uint32 u32Quota = 0u;

    memset(astSW, 0, sizeof(astSW));
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ParentBotID = i64ParentID;
    stIn.pcExecDeviceID = "dev_mac_remote";
    stIn.pcWorkDir = "/Users/example/wt";
    for (u32I = 0u; u32I < 9u; u32I++)
    {
      astSW[u32I].iPending = 1;
      ASSERT_EQ_INT(bf_chat_worker_spawn(&stIn, on_spawn, &astSW[u32I]), DM_OK);
    }
    for (u32I = 0u; u32I < 9u; u32I++)
    {
      wait_until_zero(&astSW[u32I].iPending);
      if (DM_OK == astSW[u32I].iRc)
      {
        u32Ok++;
        ASSERT_EQ_INT(astSW[u32I].stOut.bNeedRemoteWorkDir, DM_TRUE);
        ASSERT_EQ_INT(astSW[u32I].stOut.u32QuotaMax, 7);
      }
      else
      {
        ASSERT_EQ_INT(astSW[u32I].iRc, BF_CHAT_E_WORKER_QUOTA);
        u32Quota++;
      }
    }
    ASSERT_EQ_INT(u32Ok, 6);
    ASSERT_EQ_INT(u32Quota, 3);
    ASSERT_EQ_INT(query_scalar("SELECT COUNT(*) FROM chat_bot WHERE ephemeral=1 AND retired_ms=0;"),
                  7);
  }
  printf("[PASS] TC-613-03 / ANOM-4 concurrent atomic quota <= 7\n");

  /* TC-613-05: 忙碌拦截（turn / QUEUED）+ 收缩后禁发/禁@唤醒 + 唤醒恢复 */
  {
    char acSql[512];
    precheck_wait_st stPC;
    retire_wait_st stRWt;
    host_stop_wait_st stHS;
    bf_chat_worker_retire_precheck_in_st stPIn;
    bf_chat_worker_retire_in_st stRIn;

    /* 常驻岗不可 retire */
    memset(&stRWt, 0, sizeof(stRWt));
    memset(&stRIn, 0, sizeof(stRIn));
    stRWt.iPending = 1;
    stRIn.i64BotID = i64ParentID;
    ASSERT_EQ_INT(bf_chat_worker_retire(&stRIn, on_retire, &stRWt), DM_OK);
    wait_until_zero(&stRWt.iPending);
    ASSERT_EQ_INT(stRWt.iRc, BF_CHAT_E_WORKER_NOT_EPHEMERAL);

    /* streaming turn -> precheck / retire / host_stop 全返 BUSY */
    (void)snprintf(acSql, sizeof(acSql),
                   "INSERT INTO chat_turn(turn_uid, proj_id, conv_id, bot_id, exec_device_id, "
                   "status, started_ms) VALUES('t_busy_1', %lld, %lld, %lld, 'dev_local', "
                   "'streaming', 1000);",
                   (long long)i64ProjID, (long long)i64Worker1Conv, (long long)i64Worker1);
    exec_sql(acSql);

    memset(&stPC, 0, sizeof(stPC));
    memset(&stPIn, 0, sizeof(stPIn));
    stPC.iPending = 1;
    stPIn.i64BotID = i64Worker1;
    ASSERT_EQ_INT(bf_chat_worker_precheck_retire(&stPIn, on_precheck, &stPC), DM_OK);
    wait_until_zero(&stPC.iPending);
    ASSERT_EQ_INT(stPC.iRc, BF_CHAT_E_WORKER_BUSY);

    memset(&stHS, 0, sizeof(stHS));
    stHS.iPending = 1;
    ASSERT_EQ_INT(bf_chat_worker_host_stop(i64Worker1, NULL, "test", on_host_stop, &stHS), DM_OK);
    wait_until_zero(&stHS.iPending);
    ASSERT_EQ_INT(stHS.iRc, BF_CHAT_E_WORKER_BUSY);

    exec_sql("UPDATE chat_turn SET status='done' WHERE turn_uid='t_busy_1';");

    /* QUEUED 消息 -> BUSY */
    (void)snprintf(acSql, sizeof(acSql),
                   "INSERT INTO chat_msg(msg_uid, conv_id, conv_seq, sender_type, body_text, "
                   "queue_state, created_ms, updated_ms) "
                   "VALUES('m_q_1', %lld, 1, 'human', 'hi', 'QUEUED', 1000, 1000);",
                   (long long)i64Worker1Conv);
    exec_sql(acSql);
    memset(&stRWt, 0, sizeof(stRWt));
    memset(&stRIn, 0, sizeof(stRIn));
    stRWt.iPending = 1;
    stRIn.i64BotID = i64Worker1;
    ASSERT_EQ_INT(bf_chat_worker_retire(&stRIn, on_retire, &stRWt), DM_OK);
    wait_until_zero(&stRWt.iPending);
    ASSERT_EQ_INT(stRWt.iRc, BF_CHAT_E_WORKER_BUSY);

    exec_sql("UPDATE chat_msg SET queue_state='SENT' WHERE msg_uid='m_q_1';");

    /* 空闲态 precheck + retire 成功 */
    memset(&stPC, 0, sizeof(stPC));
    stPC.iPending = 1;
    ASSERT_EQ_INT(bf_chat_worker_precheck_retire(&stPIn, on_precheck, &stPC), DM_OK);
    wait_until_zero(&stPC.iPending);
    ASSERT_EQ_INT(stPC.iRc, DM_OK);
    ASSERT_EQ_INT(stPC.stOut.bIsLocalExec, DM_TRUE);
    ASSERT_EQ_INT(stPC.stOut.bAlreadyRetired, DM_FALSE);

    g_u32StopHookCalls = 0u;
    memset(&stRWt, 0, sizeof(stRWt));
    memset(&stRIn, 0, sizeof(stRIn));
    stRWt.iPending = 1;
    stRIn.i64BotID = i64Worker1;
    stRIn.pcReason = "wave_done";
    ASSERT_EQ_INT(bf_chat_worker_retire(&stRIn, on_retire, &stRWt), DM_OK);
    wait_until_zero(&stRWt.iPending);
    ASSERT_EQ_INT(stRWt.iRc, DM_OK);
    ASSERT_EQ_INT(stRWt.stOut.bAlreadyRetired, DM_FALSE);
    ASSERT_TRUE(stRWt.stOut.i64RetiredMs > 0);
    ASSERT_EQ_INT(stRWt.stOut.u32StoppedSlots, 1);
    ASSERT_EQ_INT(g_u32StopHookCalls, 1);
    ASSERT_EQ_INT(g_i64StopHookLastBot, i64Worker1);

    /* 热目录缓存已驱逐，但 DB 行完整保留 */
    {
      char acPath[512];
      bool_t bEx = DM_FALSE;
      ASSERT_EQ_INT(bf_ws_resolve_bot_dir(acWorker1UID, "dev_local", acPath, sizeof(acPath), &bEx),
                    DM_NOT_FOUND);
      ASSERT_EQ_INT(query_scalar("SELECT COUNT(*) FROM ws_bot_work_dir;"), 1);
    }

    /* 再次 retire 幂等返回 already_retired=true */
    memset(&stRWt, 0, sizeof(stRWt));
    stRWt.iPending = 1;
    ASSERT_EQ_INT(bf_chat_worker_retire(&stRIn, on_retire, &stRWt), DM_OK);
    wait_until_zero(&stRWt.iPending);
    ASSERT_EQ_INT(stRWt.iRc, DM_OK);
    ASSERT_EQ_INT(stRWt.stOut.bAlreadyRetired, DM_TRUE);

    /* 已收缩分身禁止 chat.bot.update 改回 hidden=0 */
    {
      bot_get_wait_st stUpdB;
      bf_chat_bot_update_in_st stBUpd;
      memset(&stUpdB, 0, sizeof(stUpdB));
      memset(&stBUpd, 0, sizeof(stBUpd));
      stUpdB.iPending = 1;
      stBUpd.i64BotID = i64Worker1;
      stBUpd.u32BotMask = BF_BOT_UPD_HIDDEN;
      stBUpd.bHidden = DM_FALSE;
      ASSERT_EQ_INT(bf_chat_bot_update(&stBUpd, on_bot_get, &stUpdB), DM_OK);
      wait_until_zero(&stUpdB.iPending);
      ASSERT_EQ_INT(stUpdB.iRc, BF_CHAT_E_WORKER_RETIRED);
    }

    /* 向已收缩分身 dm_human 发消息 -> BF_CHAT_E_WORKER_RETIRED */
    {
      send_wait_st stSend;
      bf_chat_msg_send_in_st stSIn;
      memset(&stSend, 0, sizeof(stSend));
      memset(&stSIn, 0, sizeof(stSIn));
      stSend.iPending = 1;
      stSIn.i64ConvID = i64Worker1Conv;
      stSIn.pcSenderType = "human";
      stSIn.pcBodyText = "wake up retired";
      ASSERT_EQ_INT(bf_chat_msg_send(&stSIn, on_send, &stSend), DM_OK);
      wait_until_zero(&stSend.iPending);
      ASSERT_EQ_INT(stSend.iRc, BF_CHAT_E_WORKER_RETIRED);
    }

    /* 群聊 @已收缩分身 不触发唤醒 */
    {
      id_wait_st stGrp;
      send_wait_st stSend;
      bf_chat_conv_create_in_st stCIn;
      bf_chat_msg_send_in_st stSIn;
      int64 ai64Mems[2] = {i64ParentID, i64Worker1};

      memset(&stGrp, 0, sizeof(stGrp));
      memset(&stCIn, 0, sizeof(stCIn));
      stGrp.iPending = 1;
      stCIn.i64ProjID = i64ProjID;
      stCIn.pcKind = "named_group";
      stCIn.pcTitle = "GrpTest";
      stCIn.pi64MemberBotIDs = ai64Mems;
      stCIn.u32MemberCount = 2u;
      ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id, &stGrp), DM_OK);
      wait_until_zero(&stGrp.iPending);
      ASSERT_EQ_INT(stGrp.iRc, DM_OK);

      memset(&stSend, 0, sizeof(stSend));
      memset(&stSIn, 0, sizeof(stSIn));
      stSend.iPending = 1;
      stSIn.i64ConvID = stGrp.i64ID;
      stSIn.pcSenderType = "bot";
      stSIn.i64SenderBotID = i64ParentID;
      stSIn.pcBodyText = "@CoreC-2 please do work";
      ASSERT_EQ_INT(bf_chat_msg_send(&stSIn, on_send, &stSend), DM_OK);
      wait_until_zero(&stSend.iPending);
      ASSERT_EQ_INT(stSend.iRc, DM_OK);
      ASSERT_EQ_INT(stSend.stOut.i64TurnID, 0);
    }

    /* 重新唤醒 worker1（ANOM-4 上限对齐 7u：旧预期 4->5，新预期 6->7，并恢复热目录缓存） */
    {
      wake_wait_st stWW;
      char acPath[512];
      bool_t bEx = DM_FALSE;
      memset(&stWW, 0, sizeof(stWW));
      stWW.iPending = 1;
      ASSERT_EQ_INT(bf_chat_worker_wake(i64Worker1, NULL, on_wake, &stWW), DM_OK);
      wait_until_zero(&stWW.iPending);
      ASSERT_EQ_INT(stWW.iRc, DM_OK);
      ASSERT_EQ_INT(stWW.stOut.u32ActiveWorkerCount, BF_CHAT_WORKER_MAX_ACTIVE_PER_PROJ);
      ASSERT_EQ_INT(stWW.stOut.stBot.bHidden, DM_FALSE);
      ASSERT_EQ_INT(stWW.stOut.stBot.i64RetiredMs, 0);
      ASSERT_EQ_INT(bf_ws_resolve_bot_dir(acWorker1UID, "dev_local", acPath, sizeof(acPath), &bEx),
                    DM_OK);
    }
  }
  printf("[PASS] TC-613-05 busy retire, retired send/@ block & reversible wake\n");

  /* TC-613-06: 150 已收缩分身不塞爆 128 列表 / 256 缓存 / 512 目录缓存，且分页精确 */
  {
    proj_create_wait_st stP2;
    bot_create_wait_st stB2;
    bot_list_wait_st stBL;
    retired_list_wait_st stRL;
    bf_chat_worker_list_retired_in_st stRLIn;
    int64 i64Proj2 = 0;
    int64 i64Root2 = 0;
    char acRoot2Uid[BF_CHAT_UID_CAP];
    uint32 u32I = 0u;
    char acSql[512];
    char acPath[512];
    bool_t bEx = DM_FALSE;

    memset(&stP2, 0, sizeof(stP2));
    stP2.iPending = 1;
    {
      bf_ws_proj_create_req_st stReq;
      memset(&stReq, 0, sizeof(stReq));
      stReq.pcName = "Scale150Proj";
      ASSERT_EQ_INT(bf_ws_proj_create(&stReq, on_proj_create, &stP2), DM_OK);
      wait_until_zero(&stP2.iPending);
      ASSERT_EQ_INT(stP2.iRc, DM_OK);
      i64Proj2 = stP2.stRes.i64ID;
    }
    for (u32I = 0u; u32I < 4u; u32I++)
    {
      bf_chat_bot_create_in_st stIn;
      char acNm[32];
      (void)snprintf(acNm, sizeof(acNm), "Res_%u", (unsigned)u32I);
      memset(&stB2, 0, sizeof(stB2));
      memset(&stIn, 0, sizeof(stIn));
      stB2.iPending = 1;
      stIn.i64ProjID = i64Proj2;
      stIn.pcName = acNm;
      stIn.pcExecDeviceID = "dev_local";
      ASSERT_EQ_INT(bf_chat_bot_create(&stIn, on_bot_create, &stB2), DM_OK);
      wait_until_zero(&stB2.iPending);
      ASSERT_EQ_INT(stB2.iRc, DM_OK);
      if (0u == u32I)
      {
        i64Root2 = stB2.stOut.i64BotID;
        (void)snprintf(acRoot2Uid, sizeof(acRoot2Uid), "%s", stB2.stOut.acBotUID);
      }
      if (3u == u32I)
      {
        bot_get_wait_st stUpd;
        bf_chat_bot_update_in_st stU;
        memset(&stUpd, 0, sizeof(stUpd));
        memset(&stU, 0, sizeof(stU));
        stUpd.iPending = 1;
        stU.i64BotID = stB2.stOut.i64BotID;
        stU.u32BotMask = BF_BOT_UPD_HIDDEN;
        stU.bHidden = DM_TRUE;
        ASSERT_EQ_INT(bf_chat_bot_update(&stU, on_bot_get, &stUpd), DM_OK);
        wait_until_zero(&stUpd.iPending);
        ASSERT_EQ_INT(stUpd.iRc, DM_OK);
      }
    }
    exec_sql("BEGIN;");
    for (u32I = 0u; u32I < 150u; u32I++)
    {
      (void)snprintf(acSql, sizeof(acSql),
                     "INSERT INTO chat_bot(bot_uid, proj_id, name, hidden, exec_device_id, "
                     "created_ms, updated_ms, parent_bot_uid, ephemeral, retired_ms) "
                     "VALUES('ret150_%u', %lld, 'W_%u', 1, 'dev_local', 1000, 1000, "
                     "'%s', 1, %lld);"
                     "INSERT INTO ws_bot_work_dir(bot_uid, device_id, local_work_dir, path_exists, "
                     "updated_ms) VALUES('ret150_%u', 'dev_local', '/tmp/r%u', 1, 1000);",
                     (unsigned)u32I, (long long)i64Proj2, (unsigned)u32I, acRoot2Uid,
                     (long long)(5000 + u32I), (unsigned)u32I, (unsigned)u32I);
      exec_sql(acSql);
    }
    exec_sql("COMMIT;");

    /* 模拟冷重启重加载 */
    bf_biz_chat_fini();
    bf_biz_workspace_fini();
    dm_db_close();
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
    ASSERT_EQ_INT(bf_biz_workspace_init(&stWsHooks), DM_OK);
    ASSERT_EQ_INT(bf_biz_chat_init(&stHooks), DM_OK);
    dm_set_init_phase(DM_FALSE);

    memset(&stBL, 0, sizeof(stBL));
    stBL.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_list(i64Proj2, DM_TRUE, on_bot_list, &stBL), DM_OK);
    wait_until_zero(&stBL.iPending);
    ASSERT_EQ_INT(stBL.iRc, DM_OK);
    ASSERT_EQ_INT(stBL.u32Count, 4);

    memset(&stBL, 0, sizeof(stBL));
    stBL.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_list(i64Proj2, DM_FALSE, on_bot_list, &stBL), DM_OK);
    wait_until_zero(&stBL.iPending);
    ASSERT_EQ_INT(stBL.iRc, DM_OK);
    ASSERT_EQ_INT(stBL.u32Count, 3);

    ASSERT_EQ_INT(bf_ws_resolve_bot_dir("ret150_0", "dev_local", acPath, sizeof(acPath), &bEx),
                  DM_NOT_FOUND);

    memset(&stRL, 0, sizeof(stRL));
    memset(&stRLIn, 0, sizeof(stRLIn));
    stRL.iPending = 1;
    stRLIn.i64ProjID = i64Proj2;
    stRLIn.i64ParentBotID = i64Root2;
    stRLIn.u32Limit = 50u;
    stRLIn.u32Offset = 0u;
    ASSERT_EQ_INT(bf_chat_worker_list_retired(&stRLIn, on_retired_list, &stRL), DM_OK);
    wait_until_zero(&stRL.iPending);
    ASSERT_EQ_INT(stRL.iRc, DM_OK);
    ASSERT_EQ_INT(stRL.u32Count, 50);
    ASSERT_EQ_INT(stRL.u32Total, 150);
    ASSERT_EQ_INT(stRL.bHasMore, DM_TRUE);
    ASSERT_EQ_STR(stRL.astBots[0].acBotUID, "ret150_149");

    memset(&stRL, 0, sizeof(stRL));
    stRL.iPending = 1;
    stRLIn.u32Offset = 100u;
    ASSERT_EQ_INT(bf_chat_worker_list_retired(&stRLIn, on_retired_list, &stRL), DM_OK);
    wait_until_zero(&stRL.iPending);
    ASSERT_EQ_INT(stRL.iRc, DM_OK);
    ASSERT_EQ_INT(stRL.u32Count, 50);
    ASSERT_EQ_INT(stRL.u32Total, 150);
    ASSERT_EQ_INT(stRL.bHasMore, DM_FALSE);
  }
  printf("[PASS] TC-613-06 150 retired workers isolated & paginated\n");

  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_push_fini();
  dm_db_close();
}

/* ======================== TC-613-07 & TC-613-09: 同步/导库/拷贝 ======================== */

typedef struct sync_test_job
{
  int iPending;
  int iRc;
  char *pcChildJson;
  char *pcParentJson;
  char *pcRetChildJson;
  bf__sync_entity_st *pstBotEnt;
  int64 i64ChildNewID;
} sync_test_job_st;

static int sync_test_ooo_apply_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sync_test_job_st *pstJ = (sync_test_job_st *)pvUser;
  int iRc = pstJ->pstBotEnt->stReg.pfApply(pstDb, "sync_child_uid", pstJ->pcChildJson,
                                           pstJ->pstBotEnt->stReg.pvCtx);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = pstJ->pstBotEnt->stReg.pfApply(pstDb, "sync_parent_uid", pstJ->pcParentJson,
                                       pstJ->pstBotEnt->stReg.pvCtx);
  if (DM_OK == iRc)
  {
    dm_stmt_st *pstS = NULL;
    if (DM_OK ==
        dm_db_prep(pstDb, "SELECT id FROM chat_bot WHERE bot_uid='sync_child_uid';", &pstS))
    {
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        pstJ->i64ChildNewID = dm_db_col_int64(pstS, 0);
      }
      dm_db_finalize(pstS);
    }
  }
  return iRc;
}

static int sync_test_retire_apply_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sync_test_job_st *pstJ = (sync_test_job_st *)pvUser;
  return pstJ->pstBotEnt->stReg.pfApply(pstDb, "sync_child_uid", pstJ->pcRetChildJson,
                                        pstJ->pstBotEnt->stReg.pvCtx);
}

static void sync_test_done(dm_in int iRc, dm_io void *pvUser)
{
  sync_test_job_st *pstJ = (sync_test_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

typedef struct copy_db_job
{
  int iPending;
  int iRc;
  int64 i64SrcProj;
  int64 i64DstProj;
  char acDstUid[64];
  int64 i64SrcMgr;
} copy_db_job_st;

static int run_copy_team_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  copy_db_job_st *pstJ = (copy_db_job_st *)pvUser;
  int64 i64NewMgr = 0;
  int64 i64DmConv = 0;
  bf_chat_id_pair_st astPairs[32];
  uint32 u32Cnt = 0u;
  int iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf_chat_copy_project_team_db(pstDb, pstJ->i64SrcProj, pstJ->i64DstProj, pstJ->acDstUid,
                                     pstJ->i64SrcMgr, DM_TRUE, DM_FALSE, DM_TRUE, &i64NewMgr,
                                     &i64DmConv, astPairs, 32u, &u32Cnt);
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void on_copy_db_done(dm_in int iRc, dm_io void *pvUser)
{
  copy_db_job_st *pstJ = (copy_db_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

typedef struct exp_imp_job
{
  int iPending;
  int iRc;
  bool_t bIsImport;
  const char *pcTag;
  const char *pcPayload;
  char *pcExtraOut;
  char *pcRedactedOut;
  bf_chat_import_counts_st stCounts;
} exp_imp_job_st;

static int run_exp_imp_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  exp_imp_job_st *pstJ = (exp_imp_job_st *)pvUser;
  if (DM_FALSE == pstJ->bIsImport)
  {
    return bf_chat_export_extra_db(pstDb, DM_TRUE, &pstJ->pcExtraOut, &pstJ->pcRedactedOut);
  }
  return bf_chat_import_extra_db(pstDb, pstJ->pcTag, pstJ->pcPayload, strlen(pstJ->pcPayload), NULL,
                                 &pstJ->stCounts);
}

static void on_exp_imp_done(dm_in int iRc, dm_io void *pvUser)
{
  exp_imp_job_st *pstJ = (exp_imp_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static void test_tc07_09_sync_io_copy(const char *pcDir)
{
  char acDbPath[512];
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stHooks;
  bf_svc_sync_opt_st stSyncOpt;
  proj_create_wait_st stPW;
  bot_create_wait_st stBC;
  spawn_wait_st stSW1;
  spawn_wait_st stSW2;
  retire_wait_st stRet;
  int64 i64Proj1 = 0;
  int64 i64Proj2 = 0;
  int64 i64Parent1 = 0;
  char acProj1Uid[64];
  char acProj2Uid[64];
  char acParent1Uid[BF_CHAT_UID_CAP];

  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/tc07_09.db", pcDir);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_local";
  ASSERT_EQ_INT(bf_svc_sync_init(&stSyncOpt), DM_OK);

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_local";
  stWsHooks.pcLocalOs = dm_os_platform_tag();
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev_local";
  stHooks.pfOnWorkerRetireStop = test__on_worker_retire_stop;
  ASSERT_EQ_INT(bf_biz_chat_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 创建源项目 + 母岗 + 1 活跃分身 + 1 已收缩分身 */
  memset(&stPW, 0, sizeof(stPW));
  stPW.iPending = 1;
  {
    bf_ws_proj_create_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcName = "SyncCopySrc";
    ASSERT_EQ_INT(bf_ws_proj_create(&stReq, on_proj_create, &stPW), DM_OK);
    wait_until_zero(&stPW.iPending);
    ASSERT_EQ_INT(stPW.iRc, DM_OK);
    i64Proj1 = stPW.stRes.i64ID;
    (void)snprintf(acProj1Uid, sizeof(acProj1Uid), "%s", stPW.stRes.acProjUID);
  }
  memset(&stBC, 0, sizeof(stBC));
  stBC.iPending = 1;
  {
    bf_chat_bot_create_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ProjID = i64Proj1;
    stIn.pcName = "Mom";
    stIn.pcExecDeviceID = "dev_local";
    ASSERT_EQ_INT(bf_chat_bot_create(&stIn, on_bot_create, &stBC), DM_OK);
    wait_until_zero(&stBC.iPending);
    ASSERT_EQ_INT(stBC.iRc, DM_OK);
    i64Parent1 = stBC.stOut.i64BotID;
    (void)snprintf(acParent1Uid, sizeof(acParent1Uid), "%s", stBC.stOut.acBotUID);
  }
  memset(&stSW1, 0, sizeof(stSW1));
  stSW1.iPending = 1;
  {
    bf_chat_worker_spawn_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ParentBotID = i64Parent1;
    stIn.pcLabel = "ActiveKid";
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stIn, on_spawn, &stSW1), DM_OK);
    wait_until_zero(&stSW1.iPending);
    ASSERT_EQ_INT(stSW1.iRc, DM_OK);
  }
  memset(&stSW2, 0, sizeof(stSW2));
  stSW2.iPending = 1;
  {
    bf_chat_worker_spawn_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ParentBotID = i64Parent1;
    stIn.pcLabel = "RetKid";
    ASSERT_EQ_INT(bf_chat_worker_spawn(&stIn, on_spawn, &stSW2), DM_OK);
    wait_until_zero(&stSW2.iPending);
    ASSERT_EQ_INT(stSW2.iRc, DM_OK);
  }
  memset(&stRet, 0, sizeof(stRet));
  stRet.iPending = 1;
  {
    bf_chat_worker_retire_in_st stIn;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64BotID = stSW2.stOut.stBot.i64ID;
    ASSERT_EQ_INT(bf_chat_worker_retire(&stIn, on_retire, &stRet), DM_OK);
    wait_until_zero(&stRet.iPending);
    ASSERT_EQ_INT(stRet.iRc, DM_OK);
  }

  /* 1. 测试 M3 乱序同步 + 离线收缩后 after_commit 补停 */
  {
    bf__sync_entity_st *pstEnt = sync__find_entity("bot");
    sync_test_job_st stSJ;
    char acChildBuf[512];
    char acParentBuf[512];
    char acRetChildBuf[512];
    bot_get_wait_st stBG;
    ws_dir_wait_st stWD;
    char acPath[512];
    bool_t bEx = DM_FALSE;

    ASSERT_TRUE(NULL != pstEnt);
    (void)snprintf(acChildBuf, sizeof(acChildBuf),
                   "{\"bot_uid\":\"sync_child_uid\",\"proj_uid\":\"%s\","
                   "\"name\":\"SyncKid\",\"exec_device_id\":\"dev_local\","
                   "\"parent_bot_uid\":\"sync_parent_uid\",\"ephemeral\":1,\"retired_ms\":0,"
                   "\"bindings_json\":\"[]\"}",
                   acProj1Uid);
    (void)snprintf(acParentBuf, sizeof(acParentBuf),
                   "{\"bot_uid\":\"sync_parent_uid\",\"proj_uid\":\"%s\","
                   "\"name\":\"SyncMom\",\"exec_device_id\":\"dev_local\","
                   "\"parent_bot_uid\":\"\",\"ephemeral\":0,\"retired_ms\":0,"
                   "\"bindings_json\":\"[]\"}",
                   acProj1Uid);
    (void)snprintf(acRetChildBuf, sizeof(acRetChildBuf),
                   "{\"bot_uid\":\"sync_child_uid\",\"proj_uid\":\"%s\","
                   "\"name\":\"SyncKid\",\"hidden\":1,\"exec_device_id\":\"dev_local\","
                   "\"parent_bot_uid\":\"sync_parent_uid\",\"ephemeral\":1,\"retired_ms\":999999,"
                   "\"bindings_json\":\"[]\"}",
                   acProj1Uid);

    memset(&stSJ, 0, sizeof(stSJ));
    stSJ.iPending = 1;
    stSJ.pstBotEnt = pstEnt;
    stSJ.pcChildJson = acChildBuf;
    stSJ.pcParentJson = acParentBuf;
    stSJ.pcRetChildJson = acRetChildBuf;
    ASSERT_EQ_INT(dm_db_submit(sync_test_ooo_apply_db, sync_test_done, &stSJ), DM_OK);
    wait_until_zero(&stSJ.iPending);
    ASSERT_EQ_INT(stSJ.iRc, DM_OK);
    pstEnt->stReg.pfAfterCommit(2u, pstEnt->stReg.pvCtx);

    memset(&stBG, 0, sizeof(stBG));
    stBG.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_get(stSJ.i64ChildNewID, on_bot_get, &stBG), DM_OK);
    wait_until_zero(&stBG.iPending);
    ASSERT_EQ_INT(stBG.iRc, DM_OK);
    ASSERT_EQ_INT(stBG.stBot.bEphemeral, DM_TRUE);
    ASSERT_EQ_STR(stBG.stBot.acParentBotUID, "sync_parent_uid");
    ASSERT_TRUE(stBG.stBot.i64ParentBotID > 0);

    memset(&stWD, 0, sizeof(stWD));
    stWD.iPending = 1;
    ASSERT_EQ_INT(bf_ws_bot_work_dir_set("sync_child_uid", "dev_local", dm_os_platform_tag(), pcDir,
                                         on_ws_dir, &stWD),
                  DM_OK);
    wait_until_zero(&stWD.iPending);
    ASSERT_EQ_INT(stWD.iRc, DM_OK);
    ASSERT_EQ_INT(
        bf_ws_resolve_bot_dir("sync_child_uid", "dev_local", acPath, sizeof(acPath), &bEx), DM_OK);

    g_u32StopHookCalls = 0u;
    stSJ.iPending = 1;
    ASSERT_EQ_INT(dm_db_submit(sync_test_retire_apply_db, sync_test_done, &stSJ), DM_OK);
    wait_until_zero(&stSJ.iPending);
    ASSERT_EQ_INT(stSJ.iRc, DM_OK);
    pstEnt->stReg.pfAfterCommit(1u, pstEnt->stReg.pvCtx);
    ASSERT_EQ_INT(g_u32StopHookCalls, 1);
    ASSERT_EQ_INT(g_i64StopHookLastBot, stSJ.i64ChildNewID);
    ASSERT_EQ_INT(
        bf_ws_resolve_bot_dir("sync_child_uid", "dev_local", acPath, sizeof(acPath), &bEx),
        DM_NOT_FOUND);
  }
  printf("[PASS] TC-613-07(sync) & TC-613-09 out-of-order sync & after_commit retire stop\n");

  /* 2. 测试项目拷贝 copy_project_team_db：排除已收缩分身，活跃分身 parent_bot_uid 重映射 */
  {
    copy_db_job_st stCJ;
    bot_list_wait_st stBL;
    bf_ws_proj_create_req_st stReq;
    uint32 u32I = 0u;
    char acNewMomUid[BF_CHAT_UID_CAP] = "";
    char acNewKidParentUid[BF_CHAT_UID_CAP] = "";
    bool_t bFoundKid = DM_FALSE;

    memset(&stPW, 0, sizeof(stPW));
    memset(&stReq, 0, sizeof(stReq));
    stPW.iPending = 1;
    stReq.pcName = "SyncCopyDst";
    ASSERT_EQ_INT(bf_ws_proj_create(&stReq, on_proj_create, &stPW), DM_OK);
    wait_until_zero(&stPW.iPending);
    ASSERT_EQ_INT(stPW.iRc, DM_OK);
    i64Proj2 = stPW.stRes.i64ID;
    (void)snprintf(acProj2Uid, sizeof(acProj2Uid), "%s", stPW.stRes.acProjUID);

    memset(&stCJ, 0, sizeof(stCJ));
    stCJ.iPending = 1;
    stCJ.i64SrcProj = i64Proj1;
    stCJ.i64DstProj = i64Proj2;
    (void)snprintf(stCJ.acDstUid, sizeof(stCJ.acDstUid), "%s", acProj2Uid);
    stCJ.i64SrcMgr = i64Parent1;
    ASSERT_EQ_INT(dm_db_submit(run_copy_team_db, on_copy_db_done, &stCJ), DM_OK);
    wait_until_zero(&stCJ.iPending);
    ASSERT_EQ_INT(stCJ.iRc, DM_OK);

    {
      char acSql[256];
      (void)snprintf(acSql, sizeof(acSql),
                     "SELECT COUNT(*) FROM chat_bot WHERE proj_id=%lld "
                     "AND ephemeral=1 AND retired_ms>0;",
                     (long long)i64Proj2);
      ASSERT_EQ_INT(query_scalar(acSql), 0);
    }
    memset(&stBL, 0, sizeof(stBL));
    stBL.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_list(i64Proj2, DM_TRUE, on_bot_list, &stBL), DM_OK);
    wait_until_zero(&stBL.iPending);
    ASSERT_EQ_INT(stBL.iRc, DM_OK);
    ASSERT_EQ_INT(stBL.u32Count, 3);
    for (u32I = 0u; u32I < stBL.u32Count; u32I++)
    {
      if (0 == strcmp(stBL.astBots[u32I].acName, "Mom"))
      {
        (void)snprintf(acNewMomUid, sizeof(acNewMomUid), "%s", stBL.astBots[u32I].acBotUID);
      }
      if (0 == strcmp(stBL.astBots[u32I].acName, "ActiveKid"))
      {
        bFoundKid = DM_TRUE;
        ASSERT_EQ_INT(stBL.astBots[u32I].bEphemeral, DM_TRUE);
        (void)snprintf(acNewKidParentUid, sizeof(acNewKidParentUid), "%s",
                       stBL.astBots[u32I].acParentBotUID);
      }
    }
    ASSERT_TRUE(DM_TRUE == bFoundKid);
    ASSERT_TRUE('\0' != acNewMomUid[0]);
    ASSERT_EQ_STR(acNewKidParentUid, acNewMomUid);
  }
  printf("[PASS] TC-613-07(copy_team) retired excluded & active parent remapped\n");

  /* 3. 测试 BF-610 导出保真 + 乱序/冲突 UID 重映射导入 */
  {
    exp_imp_job_st stEJ;
    char acImpJson[1024];

    memset(&stEJ, 0, sizeof(stEJ));
    stEJ.iPending = 1;
    stEJ.bIsImport = DM_FALSE;
    ASSERT_EQ_INT(dm_db_submit(run_exp_imp_db, on_exp_imp_done, &stEJ), DM_OK);
    wait_until_zero(&stEJ.iPending);
    ASSERT_EQ_INT(stEJ.iRc, DM_OK);
    ASSERT_TRUE(NULL != stEJ.pcExtraOut);
    ASSERT_TRUE(NULL != strstr(stEJ.pcExtraOut, "\"parent_bot_uid\""));
    ASSERT_TRUE(NULL != strstr(stEJ.pcExtraOut, "\"ephemeral\":1"));
    ASSERT_TRUE(NULL != strstr(stEJ.pcExtraOut, "\"retired_ms\":"));
    ASSERT_TRUE(NULL != strstr(stEJ.pcExtraOut, "RetKid"));
    dm_free_tag(stEJ.pcExtraOut);
    if (NULL != stEJ.pcRedactedOut)
    {
      dm_free_tag(stEJ.pcRedactedOut);
    }

    ASSERT_TRUE('\0' != acParent1Uid[0]);
    (void)snprintf(
        acImpJson, sizeof(acImpJson),
        "{\"projects\":[{\"proj_uid\":\"%s\",\"name\":\"SyncCopySrc\"}],"
        "\"bots\":["
        "{\"bot_uid\":\"imp_child_uid_1\",\"proj_uid\":\"%s\",\"name\":\"ImpKid\","
        " \"parent_bot_uid\":\"old_mom_key\",\"ephemeral\":1,\"retired_ms\":7777,\"hidden\":1},"
        "{\"legacy_id\":\"old_mom_key\",\"proj_uid\":\"%s\",\"name\":\"ImpMom\","
        " \"parent_bot_uid\":\"\",\"ephemeral\":0,\"retired_ms\":0,\"hidden\":0}"
        "]}",
        acProj1Uid, acProj1Uid, acProj1Uid);

    memset(&stEJ, 0, sizeof(stEJ));
    stEJ.iPending = 1;
    stEJ.bIsImport = DM_TRUE;
    stEJ.pcTag = "bf613_imp_remap";
    stEJ.pcPayload = acImpJson;
    ASSERT_EQ_INT(dm_db_submit(run_exp_imp_db, on_exp_imp_done, &stEJ), DM_OK);
    wait_until_zero(&stEJ.iPending);
    ASSERT_EQ_INT(stEJ.iRc, DM_OK);
    ASSERT_EQ_INT(stEJ.stCounts.u32Bots, 2);

    ASSERT_EQ_INT(query_scalar("SELECT COUNT(*) FROM chat_bot c "
                               "JOIN chat_bot p ON p.bot_uid = c.parent_bot_uid "
                               "WHERE c.name='ImpKid' AND p.name='ImpMom' "
                               "  AND c.ephemeral=1 AND c.retired_ms=7777;"),
                  1);
  }
  printf("[PASS] TC-613-07(export/import) full fidelity & 2-pass parent UID remap\n");

  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  dm_db_close();
}

int main(void)
{
  char acDir[384];
  size_t uLeak = 0u;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  make_temp_dir(acDir, sizeof(acDir));

  test_tc01_migration_and_v7_preload(acDir);
  test_tc02_to_06_gates_and_isolation(acDir);
  test_tc07_09_sync_io_copy(acDir);

  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] SLUB leaked %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_bf613_worker_db all cases passed (0 bytes leaked)\n");
  return 0;
}
