/**
 ******************************************************************************
 * @file    test_bf_hierarchy_biz.c
 * @brief   Slice 1a-biz 单元测试：
 *          1. Tier-1 一级项目管理服务端原子自动创建、默认云朵星眸头像、改名允许、
 *             禁止隐藏/删除/升工头、条件不可变门禁（老项目一次绑定，已绑定硬拒）；
 *          2. org_role 持久化/校验/临时分身强制 worker/工头派生禁切模禁克隆一级/
 *             项目复制/导出导入/M3 跨机同步即时刷新主线程缓存/RPC 序列化解析；
 *          3. 工头任务派发/提审/驳回/故障告警精准回唤工头、批次终态回声抑制
 *             (i64AcceptorBotID == i64WakeupBotID)、工头降级/删除回退一级项目管理、
 *             以及同项目日程删除隔离 (bf_task_schedule_delete_scoped)。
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

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int sync_apply_delta_frame(dm_in dm_db_st *pstDb, dm_in const char *pcFromPeerID,
                                  dm_in const char *pcDeltaJson, dm_in size_t uJsonLen);

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ(a, b)                                                                            \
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

static void wait_zero(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void drain_loop(uint32 u32Rounds)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Rounds; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static int noop_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pstDb;
  (void)pvUser;
  return DM_OK;
}

static void noop_db_done(dm_in int iRc, dm_io void *pvUser)
{
  int *piPending = (int *)pvUser;
  (void)iRc;
  (*piPending)--;
}

static void flush_db_hops(uint32 u32Hops)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Hops; u32I++)
  {
    int iPending = 1;
    ASSERT_EQ(dm_db_submit(noop_db_job, noop_db_done, &iPending), DM_OK);
    wait_zero(&iPending);
    drain_loop(4u);
  }
}

static void make_temp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8R[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8R, 0, sizeof(au8R));
  ASSERT_EQ(dm_crypto_random(au8R, sizeof(au8R)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf_hier_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8R[0], (unsigned)au8R[1], (unsigned)au8R[2],
                 (unsigned)au8R[3]);
  ASSERT_EQ(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

/* ======================== 通用同步/异步回调上下文 ======================== */

typedef struct wait_ctx
{
  int iPending;
  int iRc;
  int64 i64ID;
  bf_ws_proj_create_res_st stProjCreate;
  bf_proj_st stProj;
  bf_chat_bot_create_out_st stBotCreate;
  bf_chat_bot_st stBot;
  bf_chat_worker_spawn_out_st stSpawn;
  bf_task_create_res_st stTaskCreate;
  bf_task_accept_res_st stTaskAccept;
  bf_task_reject_res_st stTaskReject;
  bf_task_batch_create_res_st stBatchCreate;
  bf_task_schedule_upsert_res_st stSchedUpsert;
  uint32 u32TaskCount;
  bf_task_item_st astTasks[16];
  uint32 u32BotCount;
  bf_chat_bot_st astBots[16];
  char acRpcResp[8192];
} wait_ctx_st;

static void on_rc(dm_in int iRc, dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static void on_proj_create(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                           dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
    pstC->stProjCreate = *pstRes;
  pstC->iPending--;
}

static void on_proj_get(dm_in int iRc, dm_in const bf_proj_st *pstP, dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstP)
    pstC->stProj = *pstP;
  pstC->iPending--;
}

static void on_bot_create(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                          dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstOut)
    pstC->stBotCreate = *pstOut;
  pstC->iPending--;
}

static void on_bot_get(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot, dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstBot)
    pstC->stBot = *pstBot;
  pstC->iPending--;
}

static void on_bot_list(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots, dm_in uint32 u32Cnt,
                        dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  uint32 u32N = (u32Cnt < 16u) ? u32Cnt : 16u;
  pstC->iRc = iRc;
  pstC->u32BotCount = u32Cnt;
  if ((u32N > 0u) && (NULL != pastBots))
    memcpy(pstC->astBots, pastBots, (size_t)u32N * sizeof(bf_chat_bot_st));
  pstC->iPending--;
}

static void on_spawn(dm_in int iRc, dm_in const bf_chat_worker_spawn_out_st *pstOut,
                     dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstOut)
    pstC->stSpawn = *pstOut;
  pstC->iPending--;
}

static void on_task_create(dm_in int iRc, dm_in const bf_task_create_res_st *pstRes,
                           dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
    pstC->stTaskCreate = *pstRes;
  pstC->iPending--;
}

static void on_task_list(dm_in int iRc, dm_in const bf_task_list_res_st *pstRes, dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->u32TaskCount = 0u;
  if ((NULL != pstRes) && (NULL != pstRes->pstItems))
  {
    uint32 u32N = (pstRes->u32Count < 16u) ? pstRes->u32Count : 16u;
    pstC->u32TaskCount = pstRes->u32Count;
    if (u32N > 0u)
      memcpy(pstC->astTasks, pstRes->pstItems, (size_t)u32N * sizeof(bf_task_item_st));
  }
  pstC->iPending--;
}

static void on_task_accept(dm_in int iRc, dm_in const bf_task_accept_res_st *pstRes,
                           dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
    pstC->stTaskAccept = *pstRes;
  pstC->iPending--;
}

static void on_task_reject(dm_in int iRc, dm_in const bf_task_reject_res_st *pstRes,
                           dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
    pstC->stTaskReject = *pstRes;
  pstC->iPending--;
}

static void on_batch_create(dm_in int iRc, dm_in const bf_task_batch_create_res_st *pstRes,
                            dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
    pstC->stBatchCreate = *pstRes;
  pstC->iPending--;
}

static void on_sched_upsert(dm_in int iRc, dm_in const bf_task_schedule_upsert_res_st *pstRes,
                            dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
    pstC->stSchedUpsert = *pstRes;
  pstC->iPending--;
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                        dm_io void *pvUser)
{
  wait_ctx_st *pstC = (wait_ctx_st *)pvUser;
  size_t uCopy = 0u;
  pstC->iRc = iRc;
  pstC->acRpcResp[0] = '\0';
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    uCopy = (uRespLen < (sizeof(pstC->acRpcResp) - 1u)) ? uRespLen : (sizeof(pstC->acRpcResp) - 1u);
    memcpy(pstC->acRpcResp, pcRespJson, uCopy);
    pstC->acRpcResp[uCopy] = '\0';
  }
  pstC->iPending--;
}

/* 记录主循环分发到的唤醒目标 Bot 与提示文本 */
typedef struct wake_rec
{
  int64 i64BotID;
  int64 i64ConvID;
  char acPrompt[512];
} wake_rec_st;

static wake_rec_st g_astWakes[32];
static uint32 g_u32WakeCnt = 0u;

static void on_chat_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL != pstDisp)
  {
    if (g_u32WakeCnt < 32u)
    {
      wake_rec_st *pstW = &g_astWakes[g_u32WakeCnt++];
      pstW->i64BotID = pstDisp->i64BotID;
      pstW->i64ConvID = pstDisp->i64ConvID;
      (void)snprintf(pstW->acPrompt, sizeof(pstW->acPrompt), "%s",
                     (NULL != pstDisp->pcMergedPrompt) ? pstDisp->pcMergedPrompt : "");
    }
    if (pstDisp->i64TurnID > 0)
    {
      (void)bf_chat_turn_finish(pstDisp->i64TurnID, pstDisp->i64ConvID, pstDisp->i64BotID, "", "{}",
                                "done", NULL, NULL);
    }
  }
}

static void reset_wakes(void)
{
  memset(g_astWakes, 0, sizeof(g_astWakes));
  g_u32WakeCnt = 0u;
}

static bool_t has_wake_for(int64 i64BotID, const char *pcNeedle)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < g_u32WakeCnt; u32I++)
  {
    if ((g_astWakes[u32I].i64BotID == i64BotID) &&
        ((NULL == pcNeedle) || (NULL != strstr(g_astWakes[u32I].acPrompt, pcNeedle))))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

/* 同步 SQL 执行小工具（DB 线程安全） */
typedef struct sql_job
{
  const char *pcSql;
  int64 i64Out;
  int iRc;
  int iPending;
} sql_job_st;

static int exec_sql_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_job_st *pstJ = (sql_job_st *)pvUser;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static int query_i64_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sql_job_st *pstJ = (sql_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    pstJ->i64Out = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}

static void sql_done(dm_in int iRc, dm_io void *pvUser)
{
  sql_job_st *pstJ = (sql_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending--;
}

static void run_sql(const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.pcSql = pcSql;
  stJ.iPending = 1;
  ASSERT_EQ(dm_db_submit(exec_sql_db_job, sql_done, &stJ), DM_OK);
  wait_zero(&stJ.iPending);
  ASSERT_EQ(stJ.iRc, DM_OK);
}

static int64 query_i64(const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.pcSql = pcSql;
  stJ.iPending = 1;
  ASSERT_EQ(dm_db_submit(query_i64_db_job, sql_done, &stJ), DM_OK);
  wait_zero(&stJ.iPending);
  ASSERT_EQ(stJ.iRc, DM_OK);
  return stJ.i64Out;
}

typedef struct delta_job
{
  const char *pcDelta;
  int iRc;
  int iPending;
} delta_job_st;

static int delta_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  delta_job_st *pstJ = (delta_job_st *)pvUser;
  return sync_apply_delta_frame(pstDb, "peer_primary", pstJ->pcDelta, strlen(pstJ->pcDelta));
}

static void delta_done(dm_in int iRc, dm_io void *pvUser)
{
  delta_job_st *pstJ = (delta_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending--;
}

static void apply_sync_delta(const char *pcDeltaJson)
{
  delta_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.pcDelta = pcDeltaJson;
  stJ.iPending = 1;
  ASSERT_EQ(dm_db_submit(delta_db_job, delta_done, &stJ), DM_OK);
  wait_zero(&stJ.iPending);
  ASSERT_EQ(stJ.iRc, DM_OK);
  drain_loop(16u);
}

/* ======================== 测试主体 ======================== */

static void test_hierarchy_all(void)
{
  char acBase[512];
  char acDb[576];
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stChat;
  bf_api_local_rpc_opt_st stRpc;
  wait_ctx_st stW;
  int64 i64Proj1 = 0;
  int64 i64Proj2 = 0;
  int64 i64Tier1 = 0;
  int64 i64Foreman = 0;
  int64 i64Worker = 0;
  int64 i64EphWorker = 0;
  char acProj1Uid[64];
  char acForemanUid[64];

  make_temp_dir("all", acBase, sizeof(acBase));
  (void)snprintf(acDb, sizeof(acDb), "%s/hier.db", acBase);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev_hier"}), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);

  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev_hier";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acBase;
  bf_ws_wire_default_hooks(&stWs);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);

  memset(&stChat, 0, sizeof(stChat));
  stChat.pcLocalDeviceID = "dev_hier";
  stChat.pfOnDispatch = on_chat_dispatch;
  bf_chat_wire_default_hooks(&stChat);
  ASSERT_EQ(bf_biz_chat_init(&stChat), DM_OK);
  ASSERT_EQ(bf_biz_task_init_with_defaults(NULL, NULL), DM_OK);

  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.pcLocalDeviceID = "dev_hier";
  stRpc.pcDataDir = acBase;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpc), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* ---- TC-HIER-01: 原子建项目 -> 自动建 Tier-1 + 不可变保护 ---- */
  {
    bf_ws_proj_create_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcName = "HierProj1";
    stReq.pcVendor = "agy";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_ws_proj_create(&stReq, on_proj_create, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_TRUE(stW.stProjCreate.i64ID > 0);
    ASSERT_TRUE(stW.stProjCreate.i64ManagerBotID > 0);
    ASSERT_TRUE(stW.stProjCreate.i64DmConvID > 0);
    i64Proj1 = stW.stProjCreate.i64ID;
    i64Tier1 = stW.stProjCreate.i64ManagerBotID;
    (void)snprintf(acProj1Uid, sizeof(acProj1Uid), "%s", stW.stProjCreate.acProjUID);
    ASSERT_EQ(bf_ws_manager_bot_id(i64Proj1), i64Tier1);
    ASSERT_EQ(bf_ws_is_manager_bot(i64Proj1, i64Tier1), DM_TRUE);

    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_get(i64Tier1, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_TRUE(0 == strcmp(stW.stBot.acName, "一级项目管理"));
    ASSERT_TRUE(0 == strcmp(stW.stBot.acOrgRole, "worker"));
    ASSERT_EQ(stW.stBot.bEphemeral, DM_FALSE);
    ASSERT_TRUE(NULL != strstr(stW.stBot.acAvatarJson, "#4D8DFF"));
    ASSERT_TRUE(NULL != strstr(stW.stBot.acAvatarJson, "cloud"));
    ASSERT_TRUE(NULL != strstr(stW.stBot.acAvatarJson, "sparkle"));

    /* D-1 Option A: 允许改显示别名，禁止隐藏、删除、升工头 */
    {
      bf_chat_bot_update_in_st stU;
      memset(&stU, 0, sizeof(stU));
      stU.i64BotID = i64Tier1;
      stU.u32BotMask = BF_BOT_UPD_NAME;
      stU.pcName = "项目总监·小星";
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      ASSERT_TRUE(0 == strcmp(stW.stBot.acName, "项目总监·小星"));

      memset(&stU, 0, sizeof(stU));
      stU.i64BotID = i64Tier1;
      stU.u32BotMask = BF_BOT_UPD_HIDDEN;
      stU.bHidden = DM_TRUE;
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, BF_CHAT_E_MANAGER_PROTECTED);

      memset(&stU, 0, sizeof(stU));
      stU.i64BotID = i64Tier1;
      stU.u32BotMask = BF_BOT_UPD_ORG_ROLE;
      stU.pcOrgRole = "foreman";
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, BF_CHAT_E_FOREMAN_INVALID);

      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_chat_bot_delete(i64Tier1, on_rc, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, BF_CHAT_E_MANAGER_PROTECTED);
    }

    /* 禁止清零或替换已有 manager_bot_id */
    {
      bf_ws_proj_update_req_st stPU;
      memset(&stPU, 0, sizeof(stPU));
      stPU.i64ID = i64Proj1;
      stPU.u32Mask = BF_PROJ_PATCH_MANAGER_BOT;
      stPU.i64ManagerBotID = 0;
      ASSERT_EQ(bf_ws_proj_update(&stPU, on_proj_get, &stW), BF_CHAT_E_MANAGER_PROTECTED);
    }
  }

  /* ---- TC-HIER-01b: 老项目 manager_bot_id==0 允许一次性绑定，绑定后锁定不可再换 ---- */
  {
    int64 i64LegacyProj = 0;
    int64 i64LegB1 = 0;
    int64 i64LegB2 = 0;
    bf_chat_bot_create_in_st stB;
    bf_ws_proj_update_req_st stPU;

    run_sql("INSERT INTO chat_proj(proj_uid, name, stage, description, stages_json, "
            "manager_bot_id, ext_director, archived, sort_order, created_ms, updated_ms) "
            "VALUES('uid_legacy_p0', 'LegacyProj', '', '', '[]', 0, 0, 0, 9, 1000, 1000);");
    i64LegacyProj = query_i64("SELECT id FROM chat_proj WHERE proj_uid='uid_legacy_p0';");
    ASSERT_TRUE(i64LegacyProj > 0);

    memset(&stB, 0, sizeof(stB));
    stB.i64ProjID = i64LegacyProj;
    stB.pcName = "LegMgr1";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_create, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    i64LegB1 = stW.stBotCreate.i64BotID;

    stB.pcName = "LegMgr2";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_create, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    i64LegB2 = stW.stBotCreate.i64BotID;

    memset(&stPU, 0, sizeof(stPU));
    stPU.i64ID = i64LegacyProj;
    stPU.u32Mask = BF_PROJ_PATCH_MANAGER_BOT;
    stPU.i64ManagerBotID = i64LegB1;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_ws_proj_update(&stPU, on_proj_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_EQ(stW.stProj.i64ManagerBotID, i64LegB1);

    /* 二次替换必须硬拒 */
    stPU.i64ManagerBotID = i64LegB2;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_ws_proj_update(&stPU, on_proj_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, BF_CHAT_E_MANAGER_PROTECTED);
  }

  /* ---- TC-HIER-02: org_role CRUD/校验/分身强制 worker/工头派生门禁/复制/Sync/RPC ---- */
  {
    bf_chat_bot_create_in_st stB;
    bf_chat_bot_update_in_st stU;
    bf_chat_worker_spawn_in_st stSp;

    /* 非法 org_role 创建被拒 */
    memset(&stB, 0, sizeof(stB));
    stB.i64ProjID = i64Proj1;
    stB.pcName = "BadRoleBot";
    stB.pcOrgRole = "director";
    ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_create, &stW), BF_CHAT_E_FOREMAN_INVALID);

    /* 创建常驻工头候选 + 常驻执行岗位 */
    stB.pcName = "Foreman1";
    stB.pcOrgRole = NULL;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_create, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    i64Foreman = stW.stBotCreate.i64BotID;
    (void)snprintf(acForemanUid, sizeof(acForemanUid), "%s", stW.stBotCreate.acBotUID);
    ASSERT_EQ(bf_chat_bot_is_foreman_cached(i64Proj1, i64Foreman), DM_FALSE);

    stB.pcName = "Worker1";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_create, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    i64Worker = stW.stBotCreate.i64BotID;

    /* 升格 Foreman1 -> foreman；拒绝非法串 */
    memset(&stU, 0, sizeof(stU));
    stU.i64BotID = i64Foreman;
    stU.u32BotMask = BF_BOT_UPD_ORG_ROLE;
    stU.pcOrgRole = "boss";
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), BF_CHAT_E_FOREMAN_INVALID);

    stU.pcOrgRole = "foreman";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_TRUE(0 == strcmp(stW.stBot.acOrgRole, "foreman"));
    ASSERT_EQ(bf_chat_bot_is_foreman_cached(i64Proj1, i64Foreman), DM_TRUE);

    /* 工头派生临时分身：禁克隆 Tier-1、禁私切模型/effort/cooldown，合法派生强制 org_role='worker'
     */
    memset(&stSp, 0, sizeof(stSp));
    stSp.i64CallerBotID = i64Foreman;
    stSp.i64CallerProjID = i64Proj1;
    stSp.i64ParentBotID = i64Tier1;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_worker_spawn(&stSp, on_spawn, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, BF_MCP_E_FORBIDDEN);

    stSp.i64ParentBotID = i64Worker;
    stSp.pcModel = "other-model";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_worker_spawn(&stSp, on_spawn, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, BF_MCP_E_FORBIDDEN);

    stSp.pcModel = NULL;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_worker_spawn(&stSp, on_spawn, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    i64EphWorker = stW.stSpawn.stBot.i64ID;
    ASSERT_EQ(stW.stSpawn.stBot.bEphemeral, DM_TRUE);
    ASSERT_TRUE(0 == strcmp(stW.stSpawn.stBot.acOrgRole, "worker"));

    /* 临时分身禁止设为 foreman */
    memset(&stU, 0, sizeof(stU));
    stU.i64BotID = i64EphWorker;
    stU.u32BotMask = BF_BOT_UPD_ORG_ROLE;
    stU.pcOrgRole = "foreman";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, BF_CHAT_E_FOREMAN_INVALID);

    /* RPC chat.bot.list & chat.snapshot 序列化 org_role，chat.bot.update 解析 org_role */
    {
      char acReq[256];
      (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)i64Proj1);
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_LIST, acReq,
                                                strlen(acReq), on_rpc_done, &stW),
                DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      ASSERT_TRUE(NULL != strstr(stW.acRpcResp, "\"org_role\":\"foreman\""));
      ASSERT_TRUE(NULL != strstr(stW.acRpcResp, "\"org_role\":\"worker\""));

      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, acReq,
                                                strlen(acReq), on_rpc_done, &stW),
                DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      ASSERT_TRUE(NULL != strstr(stW.acRpcResp, "\"org_role\":\"foreman\""));

      (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"org_role\":\"worker\"}",
                     (long long)i64Foreman);
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_UPDATE, acReq,
                                                strlen(acReq), on_rpc_done, &stW),
                DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      ASSERT_TRUE(NULL != strstr(stW.acRpcResp, "\"org_role\":\"worker\""));
      ASSERT_EQ(bf_chat_bot_is_foreman_cached(i64Proj1, i64Foreman), DM_FALSE);
    }

    /* M3 同步增量将 Foreman1 升回 foreman -> 落库并立即刷新主线程缓存 */
    {
      char acDelta[1024];
      (void)snprintf(acDelta, sizeof(acDelta),
                     "{\"epoch\":0,\"seq\":1,\"items\":[{\"entity_type\":\"bot\","
                     "\"uid\":\"%s\",\"op\":\"put\",\"payload\":{"
                     "\"bot_uid\":\"%s\",\"proj_uid\":\"%s\","
                     "\"name\":\"Foreman1\",\"role_name\":\"\",\"avatar_json\":\"{}\","
                     "\"pinned\":0,\"hidden\":0,\"sort_order\":0,\"handoff_summary\":1,"
                     "\"exec_device_id\":\"dev_hier\",\"bind_epoch\":1,"
                     "\"created_ms\":1000,\"updated_ms\":9999999999999,\"parent_bot_uid\":\"\","
                     "\"ephemeral\":0,\"retired_ms\":0,\"org_role\":\"foreman\","
                     "\"bindings_json\":\"[]\"}}]}",
                     acForemanUid, acForemanUid, acProj1Uid);
      apply_sync_delta(acDelta);
      ASSERT_EQ(bf_chat_bot_is_foreman_cached(i64Proj1, i64Foreman), DM_TRUE);
    }

    /* 项目复制保留工头 org_role，保持 Tier-1 和临时分身为 worker */
    {
      bf_ws_proj_copy_req_st stCp;
      uint32 u32I = 0u;
      bool_t bSawForeman = DM_FALSE;
      memset(&stCp, 0, sizeof(stCp));
      stCp.i64SrcProjID = i64Proj1;
      stCp.pcName = "HierProjCopy";
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_ws_proj_copy(&stCp, on_proj_create, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      i64Proj2 = stW.stProjCreate.i64ID;
      drain_loop(8u);

      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_chat_bot_list(i64Proj2, DM_TRUE, on_bot_list, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      for (u32I = 0u; u32I < stW.u32BotCount; u32I++)
      {
        if (0 == strcmp(stW.astBots[u32I].acName, "Foreman1"))
        {
          ASSERT_TRUE(0 == strcmp(stW.astBots[u32I].acOrgRole, "foreman"));
          bSawForeman = DM_TRUE;
        }
        if (DM_TRUE == stW.astBots[u32I].bEphemeral)
        {
          ASSERT_TRUE(0 == strcmp(stW.astBots[u32I].acOrgRole, "worker"));
        }
      }
      ASSERT_TRUE(bSawForeman);
    }
  }

  /* ---- TC-HIER-03: 工头任务唤醒路由、批次防自唤回声、故障告警、降级回退与日程跨项目隔离 ---- */
  {
    int64 i64T1 = 0;
    bf_task_create_req_st stTReq;
    bf_task_list_filter_st stFlt;

    reset_wakes();
    memset(&stTReq, 0, sizeof(stTReq));
    stTReq.i64ProjID = i64Proj1;
    stTReq.i64AssigneeBotID = i64Worker;
    stTReq.i64CreatorBotID = i64Foreman;
    stTReq.pcTitle = "ForemanTask1";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_task_create(&stTReq, on_task_create, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    i64T1 = stW.stTaskCreate.i64ID;
    flush_db_hops(5u);

    /* 验证 creator_bot_id 持久化加载 */
    memset(&stFlt, 0, sizeof(stFlt));
    stFlt.i64ProjID = i64Proj1;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_task_list(&stFlt, on_task_list, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_EQ(stW.u32TaskCount, 1);
    ASSERT_EQ(stW.astTasks[0].i64CreatorBotID, i64Foreman);

    /* Worker 提审 -> 精准唤醒工头，绝不打扰 Tier-1 */
    reset_wakes();
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_task_submit(i64T1, "已完成请工头验收", on_rc, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    flush_db_hops(5u);
    ASSERT_EQ(has_wake_for(i64Foreman, "任务提审"), DM_TRUE);
    ASSERT_EQ(has_wake_for(i64Tier1, "任务提审"), DM_FALSE);

    /* 工头驳回 -> 唤醒 Worker（状态回 DOING），随后触发 TURN_FAULT 唤醒工头而非 Tier-1 */
    reset_wakes();
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_task_reject(i64T1, "补单测", on_task_reject, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    flush_db_hops(5u);
    ASSERT_EQ(has_wake_for(i64Worker, "任务驳回"), DM_TRUE);

    reset_wakes();
    ASSERT_EQ(bf_task_on_bot_turn_failed(i64Proj1, i64Worker, 901, "TIMEOUT", "worker stuck"),
              DM_OK);
    flush_db_hops(5u);
    ASSERT_EQ(has_wake_for(i64Foreman, "TURN_FAULT"), DM_TRUE);
    ASSERT_EQ(has_wake_for(i64Tier1, "TURN_FAULT"), DM_FALSE);

    /* 批次回声抑制：工头自验收免自唤；Tier-1 代验收工头批次则唤醒工头 */
    {
      bf_task_batch_sub_req_st stSub;
      bf_task_batch_create_req_st stBReq;
      bf_task_ref_st stRef;
      int64 i64BT1 = 0;
      int64 i64BT2 = 0;

      memset(&stSub, 0, sizeof(stSub));
      stSub.pcTitle = "BatchSubA";
      stSub.i64AssigneeBotID = i64Worker;
      memset(&stBReq, 0, sizeof(stBReq));
      stBReq.i64ProjID = i64Proj1;
      stBReq.pcTitle = "ForemanBatchA";
      stBReq.pcMode = "ALL";
      stBReq.i64WakeupBotID = i64Foreman;
      stBReq.i64CreatorBotID = i64Foreman;
      stBReq.pstTasks = &stSub;
      stBReq.u32TaskCount = 1u;
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_task_batch_create(&stBReq, on_batch_create, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      i64BT1 = stW.stBatchCreate.ai64TaskIDs[0];
      flush_db_hops(5u);

      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_task_submit(i64BT1, "subA done", on_rc, &stW), DM_OK);
      wait_zero(&stW.iPending);
      flush_db_hops(5u);

      /* 工头自己验收 -> i64AcceptorBotID == i64WakeupBotID -> 静音无回声 */
      reset_wakes();
      stRef.i64TaskID = i64BT1;
      stRef.pcTaskUID = NULL;
      stRef.pcProjUIDOpt = NULL;
      stRef.i64ProjIDOpt = i64Proj1;
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_task_accept_by(&stRef, i64Foreman, on_task_accept, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      ASSERT_EQ(stW.stTaskAccept.bBatchDone, DM_TRUE);
      flush_db_hops(5u);
      ASSERT_EQ(has_wake_for(i64Foreman, "并行批次"), DM_FALSE);
      ASSERT_EQ(has_wake_for(i64Tier1, "并行批次"), DM_FALSE);

      /* 第二批次由 Tier-1 验收 -> acceptor(Tier-1) != wakeup(Foreman) -> 唤醒工头 */
      stBReq.pcTitle = "ForemanBatchB";
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_task_batch_create(&stBReq, on_batch_create, &stW), DM_OK);
      wait_zero(&stW.iPending);
      i64BT2 = stW.stBatchCreate.ai64TaskIDs[0];
      flush_db_hops(5u);

      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_task_submit(i64BT2, "subB done", on_rc, &stW), DM_OK);
      wait_zero(&stW.iPending);
      flush_db_hops(5u);

      reset_wakes();
      stRef.i64TaskID = i64BT2;
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_task_accept_by(&stRef, i64Tier1, on_task_accept, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      ASSERT_EQ(stW.stTaskAccept.bBatchDone, DM_TRUE);
      flush_db_hops(5u);
      ASSERT_EQ(has_wake_for(i64Foreman, "并行批次"), DM_TRUE);
    }

    /* 工头被降级为 worker 后，其原派发任务的提审必须安全回退至 Tier-1 */
    {
      bf_chat_bot_update_in_st stU;
      int64 i64T2 = 0;

      memset(&stTReq, 0, sizeof(stTReq));
      stTReq.i64ProjID = i64Proj1;
      stTReq.i64AssigneeBotID = i64Worker;
      stTReq.i64CreatorBotID = i64Foreman;
      stTReq.pcTitle = "FallbackTask";
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_task_create(&stTReq, on_task_create, &stW), DM_OK);
      wait_zero(&stW.iPending);
      i64T2 = stW.stTaskCreate.i64ID;
      flush_db_hops(5u);

      memset(&stU, 0, sizeof(stU));
      stU.i64BotID = i64Foreman;
      stU.u32BotMask = BF_BOT_UPD_ORG_ROLE;
      stU.pcOrgRole = "worker";
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      ASSERT_EQ(bf_chat_bot_is_foreman_cached(i64Proj1, i64Foreman), DM_FALSE);

      reset_wakes();
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_task_submit(i64T2, "降级回退验真", on_rc, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      flush_db_hops(5u);
      ASSERT_EQ(has_wake_for(i64Tier1, "任务提审"), DM_TRUE);
      ASSERT_EQ(has_wake_for(i64Foreman, "任务提审"), DM_FALSE);
    }

    /* P0-2: 同项目日程删除隔离 (bf_task_schedule_delete_scoped) */
    {
      bf_task_schedule_upsert_req_st stSReq;
      int64 i64SchedID = 0;

      memset(&stSReq, 0, sizeof(stSReq));
      stSReq.i64ProjID = i64Proj1;
      stSReq.i64BotID = i64Worker;
      stSReq.pcExpr = "every:300s";
      stSReq.pcPrompt = "scoped ping";
      stSReq.bEnabled = DM_FALSE;
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_task_schedule_upsert(&stSReq, on_sched_upsert, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      i64SchedID = stW.stSchedUpsert.i64ID;
      ASSERT_TRUE(i64SchedID > 0);

      /* 跨项目删日程必须返 DM_PERM，且记录仍在库中 */
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_task_schedule_delete_scoped(i64SchedID, i64Proj2, on_rc, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_PERM);
      ASSERT_EQ(query_i64("SELECT COUNT(*) FROM task_schedule;"), 1);

      /* 同项目删日程成功 */
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ(bf_task_schedule_delete_scoped(i64SchedID, i64Proj1, on_rc, &stW), DM_OK);
      wait_zero(&stW.iPending);
      ASSERT_EQ(stW.iRc, DM_OK);
      ASSERT_EQ(query_i64("SELECT COUNT(*) FROM task_schedule;"), 0);
    }
  }

  /* ---- TC-HIER-04: 常驻 Tier-3 parent_bot_uid 归属二级工头、严格不变式与升降级自动清理 ---- */
  {
    bf_chat_bot_create_in_st stB;
    bf_chat_bot_update_in_st stU;
    int64 i64ForemanA = 0;
    int64 i64ForemanB = 0;
    int64 i64Worker2 = 0;
    int64 i64Proj2Foreman = 0;
    char acForemanAUid[64] = "";
    char acForemanBUid[64] = "";
    char acWorker1Uid[64] = "";
    char acWorker2Uid[64] = "";
    char acTier1Uid[64] = "";
    char acProj2ForemanUid[64] = "";
    char acReq[256];
    int64 i64PrevUpdatedMs = 0;

    /* 查 Tier-1 & Worker1 UID */
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_get(i64Tier1, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    (void)snprintf(acTier1Uid, sizeof(acTier1Uid), "%s", stW.stBot.acBotUID);

    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_get(i64Worker, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    (void)snprintf(acWorker1Uid, sizeof(acWorker1Uid), "%s", stW.stBot.acBotUID);
    i64PrevUpdatedMs = stW.stBot.i64UpdatedMs;

    /* 新建 ForemanA / ForemanB / Worker2 (Proj1) 与 Proj2Foreman (Proj2) */
    memset(&stB, 0, sizeof(stB));
    stB.i64ProjID = i64Proj1;
    stB.pcName = "ForemanA";
    stB.pcOrgRole = "foreman";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_create, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    i64ForemanA = stW.stBotCreate.i64BotID;
    (void)snprintf(acForemanAUid, sizeof(acForemanAUid), "%s", stW.stBotCreate.acBotUID);

    stB.pcName = "ForemanB";
    stB.pcOrgRole = "foreman";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_create, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    i64ForemanB = stW.stBotCreate.i64BotID;
    (void)snprintf(acForemanBUid, sizeof(acForemanBUid), "%s", stW.stBotCreate.acBotUID);

    stB.pcName = "Worker2";
    stB.pcOrgRole = "worker";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_create, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    i64Worker2 = stW.stBotCreate.i64BotID;
    (void)snprintf(acWorker2Uid, sizeof(acWorker2Uid), "%s", stW.stBotCreate.acBotUID);

    stB.i64ProjID = i64Proj2;
    stB.pcName = "Proj2Foreman";
    stB.pcOrgRole = "foreman";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_create(&stB, on_bot_create, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    i64Proj2Foreman = stW.stBotCreate.i64BotID;
    (void)snprintf(acProj2ForemanUid, sizeof(acProj2ForemanUid), "%s", stW.stBotCreate.acBotUID);
    ASSERT_TRUE(i64Proj2Foreman > 0);

    /* 1. 合法归属：Worker1 -> ForemanA (经 RPC JSON /parent_bot_uid) */
    (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"parent_bot_uid\":\"%s\"}",
                   (long long)i64Worker, acForemanAUid);
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_UPDATE, acReq,
                                              strlen(acReq), on_rpc_done, &stW),
              DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_TRUE(NULL != strstr(stW.acRpcResp, acForemanAUid));

    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_get(i64Worker, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_TRUE(0 == strcmp(stW.stBot.acParentBotUID, acForemanAUid));
    ASSERT_EQ(stW.stBot.i64ParentBotID, i64ForemanA);
    ASSERT_TRUE(stW.stBot.i64UpdatedMs >= i64PrevUpdatedMs);

    /* 2. 合法解除：parent_bot_uid="" 回到项目直属 */
    (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"parent_bot_uid\":\"\"}",
                   (long long)i64Worker);
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_UPDATE, acReq,
                                              strlen(acReq), on_rpc_done, &stW),
              DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);

    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_get(i64Worker, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_TRUE('\0' == stW.stBot.acParentBotUID[0]);
    ASSERT_EQ(stW.stBot.i64ParentBotID, 0);

    /* 3. 非法不变式全拒：跨项目 / 自身 / 非工头 / 不存在 / 目标为一级管理 / 一级管理自身 / 临时分身
     * / 工头挂工头 */
    memset(&stU, 0, sizeof(stU));
    stU.i64BotID = i64Worker;
    stU.bSetParentBotUID = DM_TRUE;
    stU.pcParentBotUID = acProj2ForemanUid;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_INVALID);

    stU.pcParentBotUID = acWorker1Uid;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_INVALID);

    stU.pcParentBotUID = acWorker2Uid;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_INVALID);

    stU.pcParentBotUID = "nonexistent-uid-999";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_INVALID);

    stU.pcParentBotUID = acTier1Uid;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_INVALID);

    stU.i64BotID = i64Tier1;
    stU.pcParentBotUID = acForemanAUid;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_INVALID);

    stU.i64BotID = i64EphWorker;
    stU.pcParentBotUID = acForemanAUid;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_INVALID);

    stU.i64BotID = i64ForemanB;
    stU.pcParentBotUID = acForemanAUid;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_INVALID);

    /* 4. 晋升自动清理：Worker2 先归属 ForemanA，晋升 foreman 后自身 parent_bot_uid 自动清零 */
    memset(&stU, 0, sizeof(stU));
    stU.i64BotID = i64Worker2;
    stU.u32BotMask = BF_BOT_UPD_PARENT_BOT_UID;
    stU.pcParentBotUID = acForemanAUid;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_TRUE(0 == strcmp(stW.stBot.acParentBotUID, acForemanAUid));

    memset(&stU, 0, sizeof(stU));
    stU.i64BotID = i64Worker2;
    stU.u32BotMask = BF_BOT_UPD_ORG_ROLE;
    stU.pcOrgRole = "foreman";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_TRUE(0 == strcmp(stW.stBot.acOrgRole, "foreman"));
    ASSERT_TRUE('\0' == stW.stBot.acParentBotUID[0]);
    ASSERT_EQ(stW.stBot.i64ParentBotID, 0);

    /* 5. 降级自动清理：Worker1 归属 ForemanA，ForemanA 降为 worker 后 Worker1.parent_bot_uid 清空
     */
    memset(&stU, 0, sizeof(stU));
    stU.i64BotID = i64Worker;
    stU.u32BotMask = BF_BOT_UPD_PARENT_BOT_UID;
    stU.pcParentBotUID = acForemanAUid;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_TRUE(0 == strcmp(stW.stBot.acParentBotUID, acForemanAUid));

    memset(&stU, 0, sizeof(stU));
    stU.i64BotID = i64ForemanA;
    stU.u32BotMask = BF_BOT_UPD_ORG_ROLE;
    stU.pcOrgRole = "worker";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_update(&stU, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);

    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_get(i64Worker, on_bot_get, &stW), DM_OK);
    wait_zero(&stW.iPending);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_TRUE('\0' == stW.stBot.acParentBotUID[0]);
    ASSERT_EQ(stW.stBot.i64ParentBotID, 0);
    (void)acForemanBUid;
  }

  drain_loop(16u);
  bf_api_local_rpc_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sched_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop(16u);
  (void)dm_fs_rm_rf(acBase);
  printf("[PASS] test_bf_hierarchy_biz (Tier-1 atomic/immutable, org_role/sync/RPC, foreman "
         "wakeup/echo/fallback, scoped sched delete)\n");
}

int main(void)
{
  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  test_hierarchy_all();

  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] test_bf_hierarchy_biz leaked: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("[OK] test_bf_hierarchy_biz all passed (leaked_bytes=0)\n");
  return 0;
}
