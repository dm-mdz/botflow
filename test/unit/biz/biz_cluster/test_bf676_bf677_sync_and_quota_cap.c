/**
 ******************************************************************************
 * @file    test_bf676_bf677_sync_and_quota_cap.c
 * @brief   Slice C real-core zero-mock CTest (P0 BF-676 + P1 BF-677):
 *          - TC-BF676-01: bf_chat_bot_create emits M3 sync "bot" -> "conv" (dm_human).
 *          - TC-BF676-02: bf_chat_worker_spawn emits M3 sync "bot" -> "conv" (dm_human).
 *          - TC-BF676-03: bf_chat_copy_project_team_db + reload emits
 * "role"->"group"->"bot"->"conv".
 *          - TC-BF676-04: Primary conv.list self-heals active non-hidden bot (skips hidden=1);
 *                         Follower conv.list creates 0 local dm_human rows.
 *          - TC-BF676-05: 5910 human -> dm_bot returns DM_PERM + DFX; bot->dm_bot & human->dm_human
 * OK.
 *          - TC-BF677-01..03: dev.node.list({}) bot_id=0 "bot_cap":"harness_ready" (CLI bin!=""),
 *                             "managed_only" (api_key bin=""), "control_only" (mobile), + bot_id>0
 * parity.
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);
extern void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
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
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, \
                    #b, _vb);                                                                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define SYNC_CAP_MAX 128u

typedef struct sync_ev
{
  char acType[24];
  char acUid[BF_CHAT_UID_CAP];
} sync_ev_st;

typedef struct sync_cap
{
  uint32 u32Count;
  sync_ev_st astEvs[SYNC_CAP_MAX];
} sync_cap_st;

typedef struct dfx_cap
{
  uint32 u32Count;
  char aacLines[32][512];
} dfx_cap_st;

typedef struct sql_job
{
  int iPending;
  int iRc;
  char acSql[2048];
  int64 i64Val;
  char acText[128];
} sql_job_st;

typedef struct copy_job
{
  int iPending;
  int iRc;
  int64 i64SrcProj;
  int64 i64DstProj;
  int64 i64SrcMgr;
} copy_job_st;

typedef struct wait_bot_create
{
  int iPending;
  int iRc;
  bf_chat_bot_create_out_st stOut;
} wait_bot_create_st;

typedef struct wait_spawn
{
  int iPending;
  int iRc;
  bf_chat_worker_spawn_out_st stOut;
} wait_spawn_st;

typedef struct wait_conv_list
{
  int iPending;
  int iRc;
  uint32 u32Count;
} wait_conv_list_st;

typedef struct wait_rpc
{
  int iPending;
  int iRc;
  char acJson[8192];
} wait_rpc_st;

static sync_cap_st g_stSyncCap;
static dfx_cap_st g_stDfxCap;

static void pump_until(dm_in const int *piPending, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while (((NULL == piPending) || (0 != *piPending)) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void pump_ms(dm_in uint32 u32Ms)
{
  pump_until(NULL, u32Ms);
}

static int on_sync_change(dm_in const char *pcType, dm_in const char *pcUid,
                          dm_in const char *pcJsonOpt, dm_io void *pvU)
{
  (void)pcJsonOpt;
  (void)pvU;
  if (g_stSyncCap.u32Count < SYNC_CAP_MAX)
  {
    sync_ev_st *pstE = &g_stSyncCap.astEvs[g_stSyncCap.u32Count++];
    bf_str_copy(pstE->acType, sizeof(pstE->acType), (NULL != pcType) ? pcType : "");
    bf_str_copy(pstE->acUid, sizeof(pstE->acUid), (NULL != pcUid) ? pcUid : "");
  }
  return DM_OK;
}

static void on_dfx_line(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvU)
{
  (void)eLevel;
  (void)pvU;
  if ((NULL != pcLine) && (g_stDfxCap.u32Count < 32u))
  {
    bf_str_copy(g_stDfxCap.aacLines[g_stDfxCap.u32Count++], sizeof(g_stDfxCap.aacLines[0]), pcLine);
  }
}

static int sync_find_idx(dm_in const char *pcType, dm_in const char *pcUidOpt)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < g_stSyncCap.u32Count; u32I++)
  {
    if (0 != strcmp(g_stSyncCap.astEvs[u32I].acType, pcType))
      continue;
    if ((NULL != pcUidOpt) && ('\0' != pcUidOpt[0]) &&
        (0 != strcmp(g_stSyncCap.astEvs[u32I].acUid, pcUidOpt)))
      continue;
    return (int)u32I;
  }
  return -1;
}

static int db_exec_sql(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  return dm_db_exec(pstDb, ((sql_job_st *)pvU)->acSql);
}

static int db_query_i64(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->acSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    pstJ->i64Val = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}

static int db_query_str(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->acSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    bf_str_copy(pstJ->acText, sizeof(pstJ->acText), dm_db_col_text(pstS, 0));
  dm_db_finalize(pstS);
  return DM_OK;
}

static void on_sql_done(dm_in int iRc, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int exec_sql_sync(dm_in const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK != dm_db_submit(db_exec_sql, on_sql_done, &stJ))
    return DM_INVALID;
  pump_until(&stJ.iPending, 2000u);
  return stJ.iRc;
}

static int64 query_i64_sync(dm_in const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK != dm_db_submit(db_query_i64, on_sql_done, &stJ))
    return -1;
  pump_until(&stJ.iPending, 2000u);
  return stJ.i64Val;
}

static int query_str_sync(dm_in const char *pcSql, dm_out char *pcOut, dm_in size_t uCap)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK != dm_db_submit(db_query_str, on_sql_done, &stJ))
    return DM_INVALID;
  pump_until(&stJ.iPending, 2000u);
  bf_str_copy(pcOut, uCap, stJ.acText);
  return stJ.iRc;
}

static void on_bot_create_done(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                               dm_io void *pvU)
{
  wait_bot_create_st *pstW = (wait_bot_create_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

static void on_spawn_done(dm_in int iRc, dm_in const bf_chat_worker_spawn_out_st *pstOut,
                          dm_io void *pvU)
{
  wait_spawn_st *pstW = (wait_spawn_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

static void on_conv_list_done(dm_in int iRc, dm_in const bf_chat_conv_st *pastConvs,
                              dm_in uint32 u32Count, dm_io void *pvU)
{
  wait_conv_list_st *pstW = (wait_conv_list_st *)pvU;
  (void)pastConvs;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  pstW->iPending = 0;
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen, dm_io void *pvU)
{
  wait_rpc_st *pstW = (wait_rpc_st *)pvU;
  (void)uLen;
  pstW->iRc = iRc;
  bf_str_copy(pstW->acJson, sizeof(pstW->acJson), (NULL != pcResp) ? pcResp : "");
  pstW->iPending = 0;
}

static int db_copy_team_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  copy_job_st *pstJ = (copy_job_st *)pvU;
  int64 i64NewMgr = 0;
  int64 i64DmConv = 0;
  int iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
    return iRc;
  iRc = bf_chat_copy_project_team_db(pstDb, pstJ->i64SrcProj, pstJ->i64DstProj, "proj-dst-uid",
                                     pstJ->i64SrcMgr, DM_FALSE, DM_FALSE, DM_TRUE, &i64NewMgr,
                                     &i64DmConv, NULL, 0u, NULL);
  if (DM_OK == iRc)
    return dm_db_commit(pstDb);
  dm_db_rollback(pstDb);
  return iRc;
}

static void on_copy_team_done(dm_in int iRc, dm_io void *pvU)
{
  copy_job_st *pstJ = (copy_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int rpc_call_sync(dm_in uint32 u32LinkID, dm_in const char *pcReq, dm_out wait_rpc_st *pstW)
{
  memset(pstW, 0, sizeof(*pstW));
  pstW->iPending = 1;
  if (DM_OK != bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, u32LinkID, pcReq, strlen(pcReq),
                                               on_rpc_done, pstW))
    return DM_INVALID;
  pump_until(&pstW->iPending, 2000u);
  return pstW->iRc;
}

static int init_cluster_with_role(dm_in bf_cluster_role_et eRole)
{
  bf_biz_cluster_opt_st stOpt;
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev-desktop-win-01";
  stOpt.pcLocalName = "desktop-win-01";
  stOpt.pcLocalOs = "windows";
  stOpt.pcLocalFormFactor = "desktop";
  stOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stOpt.pcLocalHarnessesJson =
      "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\",\"version\":\"1.6.1\","
      "\"bin\":\"C:/agy.exe\"}]";
  stOpt.eInitialRole = eRole;
  bf_cluster_wire_default_opt(&stOpt);
  return bf_biz_cluster_init(&stOpt);
}

static int tc_bf676_01_02_03_sync_notify_order(dm_out int64 *pi64Bot1Out)
{
  bf_chat_bot_create_in_st stBIn;
  wait_bot_create_st stBC;
  bf_chat_worker_spawn_in_st stSIn;
  wait_spawn_st stSW;
  copy_job_st stCJ;
  char acConvUid[BF_CHAT_UID_CAP] = "";
  char acSql[256];
  int iBotIdx = -1;
  int iConvIdx = -1;
  int iRoleIdx = -1;
  int iGrpIdx = -1;

  /* TC-BF676-01: bf_chat_bot_create emits "bot" strictly before "conv" */
  memset(&g_stSyncCap, 0, sizeof(g_stSyncCap));
  memset(&stBIn, 0, sizeof(stBIn));
  memset(&stBC, 0, sizeof(stBC));
  stBIn.i64ProjID = 1;
  stBIn.pcName = "YiweiDirector";
  stBIn.pcRole = "Director";
  stBIn.pcVendor = "agy";
  stBIn.pcExecDeviceID = "dev-desktop-win-01";
  stBC.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, on_bot_create_done, &stBC), DM_OK);
  pump_until(&stBC.iPending, 2000u);
  ASSERT_EQ(stBC.iRc, DM_OK);
  ASSERT_TRUE(stBC.stOut.i64BotID > 0);
  ASSERT_TRUE(stBC.stOut.i64DmConvID > 0);
  *pi64Bot1Out = stBC.stOut.i64BotID;
  (void)snprintf(acSql, sizeof(acSql), "SELECT conv_uid FROM chat_conv WHERE id=%lld;",
                 (long long)stBC.stOut.i64DmConvID);
  ASSERT_EQ(query_str_sync(acSql, acConvUid, sizeof(acConvUid)), DM_OK);
  ASSERT_TRUE('\0' != acConvUid[0]);
  iBotIdx = sync_find_idx("bot", stBC.stOut.acBotUID);
  iConvIdx = sync_find_idx("conv", acConvUid);
  ASSERT_TRUE(iBotIdx >= 0);
  ASSERT_TRUE(iConvIdx > iBotIdx);

  /* TC-BF676-02: bf_chat_worker_spawn emits "bot" strictly before "conv" */
  memset(&g_stSyncCap, 0, sizeof(g_stSyncCap));
  memset(&stSIn, 0, sizeof(stSIn));
  memset(&stSW, 0, sizeof(stSW));
  stSIn.i64ParentBotID = stBC.stOut.i64BotID;
  stSIn.pcLabel = "ElasticC1";
  stSIn.pcExecDeviceID = "dev-desktop-win-01";
  stSIn.pcVendor = "agy";
  stSW.iPending = 1;
  ASSERT_EQ(bf_chat_worker_spawn(&stSIn, on_spawn_done, &stSW), DM_OK);
  pump_until(&stSW.iPending, 2000u);
  ASSERT_EQ(stSW.iRc, DM_OK);
  ASSERT_TRUE(stSW.stOut.stBot.i64DmConvID > 0);
  acConvUid[0] = '\0';
  (void)snprintf(acSql, sizeof(acSql), "SELECT conv_uid FROM chat_conv WHERE id=%lld;",
                 (long long)stSW.stOut.stBot.i64DmConvID);
  ASSERT_EQ(query_str_sync(acSql, acConvUid, sizeof(acConvUid)), DM_OK);
  ASSERT_TRUE('\0' != acConvUid[0]);
  iBotIdx = sync_find_idx("bot", stSW.stOut.stBot.acBotUID);
  iConvIdx = sync_find_idx("conv", acConvUid);
  ASSERT_TRUE(iBotIdx >= 0);
  ASSERT_TRUE(iConvIdx > iBotIdx);

  /* TC-BF676-03: proj copy + reload emits role -> group -> bot -> conv */
  memset(&g_stSyncCap, 0, sizeof(g_stSyncCap));
  memset(&stCJ, 0, sizeof(stCJ));
  stCJ.iPending = 1;
  stCJ.i64SrcProj = 1;
  stCJ.i64DstProj = 2;
  stCJ.i64SrcMgr = stBC.stOut.i64BotID;
  ASSERT_EQ(dm_db_submit(db_copy_team_job, on_copy_team_done, &stCJ), DM_OK);
  pump_until(&stCJ.iPending, 2000u);
  ASSERT_EQ(stCJ.iRc, DM_OK);
  bf_chat_reload_proj_cache_async(2);
  pump_ms(120u);
  iRoleIdx = sync_find_idx("role", NULL);
  iGrpIdx = sync_find_idx("group", NULL);
  iBotIdx = sync_find_idx("bot", NULL);
  iConvIdx = sync_find_idx("conv", NULL);
  ASSERT_TRUE(iRoleIdx >= 0);
  ASSERT_TRUE(iGrpIdx > iRoleIdx);
  ASSERT_TRUE(iBotIdx > iGrpIdx);
  ASSERT_TRUE(iConvIdx > iBotIdx);

  printf("  [PASS] TC-BF676-01..03 bot_create/worker_spawn/proj_copy M3 sync order verified\n");
  return 0;
}

static int tc_bf676_04_05_self_heal_and_human_dm_bot_block(dm_in int64 i64Bot1)
{
  wait_conv_list_st stCL;
  wait_rpc_st stRpc;
  char acSql[512];
  char acReq[256];
  int64 i64Now = bf_now_utc_ms();
  int64 i64DmBotConvID = 0;
  int64 i64DmHumanConvID = 0;
  uint32 u32I = 0u;
  bool_t bSawDfx = DM_FALSE;

  /* TC-BF676-04a: Primary conv.list self-heals active non-hidden bot & skips hidden=1 bot */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,hidden,exec_device_id,created_ms,updated_ms) "
      "VALUES(501,'bot-heal-501',1,'NeedHeal',0,'dev-desktop-win-01',%lld,%lld),"
      "(502,'bot-hidden-502',1,'HiddenSkip',1,'dev-desktop-win-01',%lld,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  memset(&g_stSyncCap, 0, sizeof(g_stSyncCap));
  memset(&stCL, 0, sizeof(stCL));
  stCL.iPending = 1;
  ASSERT_EQ(bf_chat_conv_list(1, DM_FALSE, on_conv_list_done, &stCL), DM_OK);
  pump_until(&stCL.iPending, 2000u);
  ASSERT_EQ(stCL.iRc, DM_OK);
  pump_ms(120u);
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_conv c JOIN chat_conv_member m "
                           "ON m.conv_id=c.id WHERE c.proj_id=1 AND c.kind='dm_human' "
                           "AND c.dissolved=0 AND m.bot_id=501;"),
            1);
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_conv c JOIN chat_conv_member m "
                           "ON m.conv_id=c.id WHERE c.proj_id=1 AND c.kind='dm_human' "
                           "AND c.dissolved=0 AND m.bot_id=502;"),
            0);
  ASSERT_TRUE(sync_find_idx("conv", NULL) >= 0);

  /* TC-BF676-04b: Follower conv.list creates 0 local dm_human rows */
  bf_biz_cluster_fini();
  pump_ms(30u);
  ASSERT_EQ(init_cluster_with_role(BF_CROLE_FOLLOWER_SYNCED), DM_OK);
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,hidden,exec_device_id,created_ms,updated_ms) "
      "VALUES(503,'bot-fol-503',1,'FollowerNoCreate',0,'dev-desktop-win-01',%lld,%lld);",
      (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  memset(&stCL, 0, sizeof(stCL));
  stCL.iPending = 1;
  ASSERT_EQ(bf_chat_conv_list(1, DM_FALSE, on_conv_list_done, &stCL), DM_OK);
  pump_until(&stCL.iPending, 2000u);
  ASSERT_EQ(stCL.iRc, DM_OK);
  pump_ms(100u);
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_conv c JOIN chat_conv_member m "
                           "ON m.conv_id=c.id WHERE c.proj_id=1 AND c.kind='dm_human' "
                           "AND m.bot_id=503;"),
            0);
  bf_biz_cluster_fini();
  pump_ms(30u);
  ASSERT_EQ(init_cluster_with_role(BF_CROLE_PRIMARY), DM_OK);

  /* TC-BF676-05: 5910 human->dm_bot returns DM_PERM + DFX; bot->dm_bot & human->dm_human OK */
  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
                 "VALUES(910,'conv-dm-bot-910',1,'dm_bot','BotPeer',%lld,%lld);"
                 "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) "
                 "VALUES(910,%lld,%lld),(910,501,%lld);",
                 (long long)i64Now, (long long)i64Now, (long long)i64Bot1, (long long)i64Now,
                 (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  i64DmBotConvID = 910;
  memset(&g_stDfxCap, 0, sizeof(g_stDfxCap));
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":%lld,\"sender_type\":\"human\",\"text\":\"forbid human dm_bot\"}",
                 (long long)i64DmBotConvID);
  ASSERT_EQ(rpc_call_sync(BF_RPC_CHAT_MSG_SEND, acReq, &stRpc), DM_PERM);
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=910;"), 0);
  for (u32I = 0u; u32I < g_stDfxCap.u32Count; u32I++)
  {
    if (NULL != strstr(g_stDfxCap.aacLines[u32I], "CHAT_HUMAN_DM_BOT_REJECTED"))
    {
      bSawDfx = DM_TRUE;
      break;
    }
  }
  ASSERT_EQ(bSawDfx, DM_TRUE);

  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"conv_id\":%lld,\"sender_type\":\"bot\",\"sender_bot_id\":%lld,\"text\":\"bot ok\"}",
      (long long)i64DmBotConvID, (long long)i64Bot1);
  ASSERT_EQ(rpc_call_sync(BF_RPC_CHAT_MSG_SEND, acReq, &stRpc), DM_OK);
  ASSERT_EQ(query_i64_sync("SELECT COUNT(1) FROM chat_msg WHERE conv_id=910;"), 1);

  i64DmHumanConvID =
      query_i64_sync("SELECT c.id FROM chat_conv c JOIN chat_conv_member m ON m.conv_id=c.id "
                     "WHERE c.kind='dm_human' AND m.bot_id=501 LIMIT 1;");
  ASSERT_TRUE(i64DmHumanConvID > 0);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":%lld,\"sender_type\":\"human\",\"text\":\"human dm_human ok\"}",
                 (long long)i64DmHumanConvID);
  ASSERT_EQ(rpc_call_sync(BF_RPC_CHAT_MSG_SEND, acReq, &stRpc), DM_OK);

  printf(
      "  [PASS] TC-BF676-04..05 Primary self-heal (hidden=0), Follower 0-create, 5910 DM_PERM\n");
  return 0;
}

static int find_node_bot_cap(dm_in const char *pcJson, dm_in const char *pcDevID,
                             dm_out char *pcCapOut, dm_in size_t uCap)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 16384u, &iErr);
  const dm_json_val_t *pstRoot = NULL;
  uint32 u32I = 0u;
  int iFound = 0;

  pcCapOut[0] = '\0';
  if (NULL == pstDoc)
    return 0;
  pstRoot = dm_json_doc_root(pstDoc);
  for (u32I = 0u; u32I < 16u; u32I++)
  {
    char acPtrId[48];
    char acPtrCap[48];
    const char *pcId = NULL;
    (void)snprintf(acPtrId, sizeof(acPtrId), "/nodes/%u/device_id", u32I);
    pcId = dm_json_str(pstRoot, acPtrId, NULL);
    if (NULL == pcId)
      break;
    if (0 == strcmp(pcId, pcDevID))
    {
      (void)snprintf(acPtrCap, sizeof(acPtrCap), "/nodes/%u/bot_cap", u32I);
      bf_str_copy(pcCapOut, uCap, dm_json_str(pstRoot, acPtrCap, ""));
      iFound = 1;
      break;
    }
  }
  dm_json_doc_free(pstDoc);
  return iFound;
}

static int tc_bf677_01_03_dev_node_list_bot_cap(void)
{
  bf_cluster_node_st stMac;
  bf_cluster_node_st stPower;
  bf_cluster_node_st stPhone;
  wait_rpc_st stRpc;
  char acCap[32];
  int64 i64Now = bf_now_utc_ms();
  char acSql[512];

  memset(&stMac, 0, sizeof(stMac));
  bf_str_copy(stMac.acDeviceID, sizeof(stMac.acDeviceID), "dev-mac");
  bf_str_copy(stMac.acName, sizeof(stMac.acName), "MacMini");
  bf_str_copy(stMac.acOs, sizeof(stMac.acOs), "macos");
  bf_str_copy(stMac.acFormFactor, sizeof(stMac.acFormFactor), "desktop");
  stMac.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stMac.bOnline = DM_TRUE;
  bf_str_copy(stMac.acHarnessesJson, sizeof(stMac.acHarnessesJson),
              "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\",\"version\":\"1.6.1\","
              "\"bin\":\"/usr/local/bin/agy\"}]");
  ASSERT_EQ(bf_cluster_node_upsert(&stMac), DM_OK);

  memset(&stPower, 0, sizeof(stPower));
  bf_str_copy(stPower.acDeviceID, sizeof(stPower.acDeviceID), "dev-linux-host-01");
  bf_str_copy(stPower.acName, sizeof(stPower.acName), "linux-host-01");
  bf_str_copy(stPower.acOs, sizeof(stPower.acOs), "windows");
  bf_str_copy(stPower.acFormFactor, sizeof(stPower.acFormFactor), "desktop");
  stPower.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stPower.bOnline = DM_TRUE;
  bf_str_copy(stPower.acHarnessesJson, sizeof(stPower.acHarnessesJson),
              "[{\"vendor\":\"deepseek\",\"enabled\":true,\"status\":\"ok\","
              "\"version\":\"api_key\",\"bin\":\"\"}]");
  ASSERT_EQ(bf_cluster_node_upsert(&stPower), DM_OK);

  memset(&stPhone, 0, sizeof(stPhone));
  bf_str_copy(stPhone.acDeviceID, sizeof(stPhone.acDeviceID), "dev-iphone");
  bf_str_copy(stPhone.acName, sizeof(stPhone.acName), "iPhone");
  bf_str_copy(stPhone.acOs, sizeof(stPhone.acOs), "ios");
  bf_str_copy(stPhone.acFormFactor, sizeof(stPhone.acFormFactor), "phone");
  stPhone.u32RoleTier = BF_ROLE_TIER_CONTROL_ONLY;
  stPhone.bOnline = DM_TRUE;
  bf_str_copy(stPhone.acHarnessesJson, sizeof(stPhone.acHarnessesJson), "[]");
  ASSERT_EQ(bf_cluster_node_upsert(&stPhone), DM_OK);
  pump_ms(40u);

  /* TC-BF677-01 & 02 & 03a: dev.node.list({}) with bot_id=0 */
  ASSERT_EQ(rpc_call_sync(BF_RPC_DEV_NODE_LIST, "{}", &stRpc), DM_OK);
  ASSERT_EQ(find_node_bot_cap(stRpc.acJson, "dev-desktop-win-01", acCap, sizeof(acCap)), 1);
  ASSERT_EQ(strcmp(acCap, "harness_ready"), 0);
  ASSERT_EQ(find_node_bot_cap(stRpc.acJson, "dev-mac", acCap, sizeof(acCap)), 1);
  ASSERT_EQ(strcmp(acCap, "harness_ready"), 0);
  ASSERT_EQ(find_node_bot_cap(stRpc.acJson, "dev-linux-host-01", acCap, sizeof(acCap)), 1);
  ASSERT_EQ(strcmp(acCap, "managed_only"), 0);
  ASSERT_EQ(find_node_bot_cap(stRpc.acJson, "dev-iphone", acCap, sizeof(acCap)), 1);
  ASSERT_EQ(strcmp(acCap, "control_only"), 0);

  /* TC-BF677-03b: explicit bot_id>0 parity (deepseek -> harness_ready, agy -> managed_only) */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
      "VALUES(601,'bot-ds-601',1,'DeepSeekBot','dev-linux-host-01',%lld,%lld),"
      "(602,'bot-agy-602',1,'AgyBot','dev-desktop-win-01',%lld,%lld);"
      "INSERT INTO chat_bot_device_binding(bot_id,device_id,vendor,model,enabled,updated_ms) "
      "VALUES(601,'dev-linux-host-01','deepseek','deepseek-chat',1,%lld),"
      "(602,'dev-desktop-win-01','agy','gemini',1,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  bf_chat__cache_upsert(601, "bot-ds-601", 1, "dev-linux-host-01", 1, "deepseek");
  bf_chat__cache_upsert(602, "bot-agy-602", 1, "dev-desktop-win-01", 1, "agy");

  ASSERT_EQ(rpc_call_sync(BF_RPC_DEV_NODE_LIST, "{\"bot_id\":601}", &stRpc), DM_OK);
  ASSERT_EQ(find_node_bot_cap(stRpc.acJson, "dev-linux-host-01", acCap, sizeof(acCap)), 1);
  ASSERT_EQ(strcmp(acCap, "harness_ready"), 0);

  ASSERT_EQ(rpc_call_sync(BF_RPC_DEV_NODE_LIST, "{\"bot_id\":602}", &stRpc), DM_OK);
  ASSERT_EQ(find_node_bot_cap(stRpc.acJson, "dev-linux-host-01", acCap, sizeof(acCap)), 1);
  ASSERT_EQ(strcmp(acCap, "managed_only"), 0);
  ASSERT_EQ(find_node_bot_cap(stRpc.acJson, "dev-mac", acCap, sizeof(acCap)), 1);
  ASSERT_EQ(strcmp(acCap, "harness_ready"), 0);

  printf("  [PASS] TC-BF677-01..03 dev.node.list bot_id=0 & bot_id>0 bot_cap verified\n");
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[BF_TEST_DB_PATH_CAP + 64u];
  char acSeed[512];
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_local_rpc_opt_st stRpcOpt;
  int64 i64Now = 0;
  int64 i64Bot1 = 0;
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf676", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/cluster_chat.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-desktop-win-01",
                                                   .u32DebounceMs = 50u}),
            DM_OK);
  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev-desktop-win-01";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acDir;
  bf_ws_wire_default_hooks(&stWs);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev-desktop-win-01";
  bf_chat_wire_default_hooks(&stChatHooks);
  stChatHooks.pfSyncChange = on_sync_change;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);

  ASSERT_EQ(init_cluster_with_role(BF_CROLE_PRIMARY), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev-desktop-win-01";
  stRpcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);
  bf_dfx_log_set_sink(on_dfx_line, NULL);

  i64Now = bf_now_utc_ms();
  (void)snprintf(
      acSeed, sizeof(acSeed),
      "INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
      "VALUES(1,'proj-src','SrcProj',%lld,%lld),(2,'proj-dst-uid','DstProj',%lld,%lld);"
      "INSERT INTO chat_role(id,role_uid,proj_id,name,role_prompt,created_ms,updated_ms) "
      "VALUES(1,'role-dir-1',1,'Director','lead',%lld,%lld);"
      "INSERT INTO chat_group(id,group_uid,proj_id,name,created_ms,updated_ms) "
      "VALUES(1,'grp-def-1',1,'Default',%lld,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSeed), DM_OK);

  ASSERT_EQ(tc_bf676_01_02_03_sync_notify_order(&i64Bot1), 0);
  ASSERT_EQ(tc_bf676_04_05_self_heal_and_human_dm_bot_block(i64Bot1), 0);
  ASSERT_EQ(tc_bf677_01_03_dev_node_list_bot_cap(), 0);

  bf_dfx_log_set_sink(NULL, NULL);
  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  pump_ms(30u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
    dm_mem_dump();
  ASSERT_EQ(uLeaked, 0u);
  printf("ALL BF-676 & BF-677 REAL ZERO-MOCK TESTS PASSED (leaked=0B)\n");
  return 0;
}
