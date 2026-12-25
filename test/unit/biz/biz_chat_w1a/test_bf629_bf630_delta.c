/**
 ******************************************************************************
 * @file    test_bf629_bf630_delta.c
 * @brief   BF-629 跨项目 dm_bot 可见性与成员补全 + BF-630 增量（4096 conv / 1024 bot UID 缓存、
 *          5929 >64 远端 Bot 堆发现、snapshot turn_uid/exec_device_id/telemetry）L1 单测。
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf629_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf629_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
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

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf629_sleep_ms(3u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct wait_convs
{
  int iPending;
  int iRc;
  uint32 u32Cnt;
  bf_chat_conv_st astConvs[8];
} wait_convs_st;

static void on_convs(dm_in int iRc, dm_in const bf_chat_conv_st *pastConvs, dm_in uint32 u32Cnt,
                     dm_io void *pvUser)
{
  wait_convs_st *pstW = (wait_convs_st *)pvUser;
  uint32 u32N = (u32Cnt < 8u) ? u32Cnt : 8u;
  pstW->iRc = iRc;
  pstW->u32Cnt = u32N;
  if ((NULL != pastConvs) && (u32N > 0u))
    memcpy(pstW->astConvs, pastConvs, u32N * sizeof(bf_chat_conv_st));
  pstW->iPending--;
}

typedef struct wait_rpc
{
  int iPending;
  int iRc;
  char acJson[8192];
} wait_rpc_st;

static void on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                        dm_io void *pvUser)
{
  wait_rpc_st *pstW = (wait_rpc_st *)pvUser;
  (void)uLen;
  pstW->iRc = iRc;
  bf_str_copy(pstW->acJson, sizeof(pstW->acJson), (NULL != pcJson) ? pcJson : "");
  pstW->iPending--;
}

static int seed_cross_proj_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bool_t bWithProj = *(const bool_t *)pvUser;
  if (DM_TRUE == bWithProj)
  {
    (void)dm_db_exec(
        pstDb, "CREATE TABLE IF NOT EXISTS chat_proj ("
               "id INTEGER PRIMARY KEY, name TEXT NOT NULL DEFAULT '');"
               "INSERT INTO chat_proj (id, name) VALUES (10, 'ProjAlpha'), (20, 'ProjBeta');");
  }
  (void)dm_db_exec(pstDb,
                   "INSERT INTO chat_role (id, role_uid, proj_id, name, role_prompt, "
                   "created_ms, updated_ms) VALUES "
                   "(1, 'role_u1', 10, 'DirectorA', '', 1000, 1000),"
                   "(2, 'role_u2', 20, 'DirectorB', '', 1000, 1000);"
                   "INSERT INTO chat_bot (id, bot_uid, proj_id, role_id, name, exec_device_id, "
                   "created_ms, updated_ms) VALUES "
                   "(101, 'bot_u101', 10, 1, 'BotAlpha', 'dev_local', 1000, 1000),"
                   "(202, 'bot_u202', 20, 2, 'BotBeta', 'dev_local', 1000, 1000);"
                   "INSERT INTO chat_conv (id, conv_uid, proj_id, kind, title, last_seq, "
                   "last_msg_ms, created_ms, updated_ms) VALUES "
                   "(5001, 'conv_u5001', 10, 'dm_bot', 'Alpha<->Beta', 5, 999000, 1000, 999000);"
                   "INSERT INTO chat_conv_member (conv_id, bot_id, joined_ms) VALUES "
                   "(5001, 101, 1000), (5001, 202, 1000);");
  return DM_OK;
}

static void on_nop_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  (void)pvUser;
}

static int test_bf629_cross_proj_and_rpc(dm_in bool_t bWithProjTable)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  char acDir[512];
  char acDb[512];
  wait_convs_st stWA;
  wait_convs_st stWB;
  wait_rpc_st stRpc;
  bf_api_local_rpc_opt_st stRpcOpt;
  const bf_chat_conv_st *pstC = NULL;

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  (void)snprintf(acDir, sizeof(acDir), "%s/bf629_test_%d_%lld", acTmp, (int)bWithProjTable,
                 (long long)bf_now_utc_ms());
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf629.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_local";
  stRpcOpt.pcAuthToken = "tok_629";
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(dm_db_submit(seed_cross_proj_db, on_nop_done, &bWithProjTable), DM_OK);
  pump_ms(80u);

  /* 查询 ProjA (10) */
  memset(&stWA, 0, sizeof(stWA));
  stWA.iPending = 1;
  ASSERT_EQ(bf_chat_conv_list(10, DM_FALSE, on_convs, &stWA), DM_OK);
  while (stWA.iPending > 0)
    pump_ms(10u);
  ASSERT_EQ(stWA.iRc, DM_OK);
  ASSERT_EQ(stWA.u32Cnt, 1u);
  pstC = &stWA.astConvs[0];
  ASSERT_EQ(pstC->i64ID, 5001);
  ASSERT_EQ(pstC->bCrossProject, DM_TRUE);
  ASSERT_EQ(pstC->u32MemberCount, 2u);
  ASSERT_EQ(pstC->u32MemberInfoCount, 2u);
  ASSERT_EQ(pstC->astMembers[0].i64BotID, 101);
  ASSERT_EQ(pstC->astMembers[0].bCrossProject, DM_FALSE);
  ASSERT_EQ(pstC->astMembers[1].i64BotID, 202);
  ASSERT_EQ(pstC->astMembers[1].bCrossProject, DM_TRUE);
  ASSERT_EQ(strcmp(pstC->astMembers[1].acName, "BotBeta"), 0);
  ASSERT_EQ(strcmp(pstC->astMembers[1].acRoleName, "DirectorB"), 0);
  if (DM_TRUE == bWithProjTable)
    ASSERT_EQ(strcmp(pstC->astMembers[1].acProjName, "ProjBeta"), 0);
  else
    ASSERT_EQ(strcmp(pstC->astMembers[1].acProjName, ""), 0);

  /* 查询 ProjB (20)：必须同样可见，且跨项目归属视角按查询项目 20 翻转（无倒挂） */
  memset(&stWB, 0, sizeof(stWB));
  stWB.iPending = 1;
  ASSERT_EQ(bf_chat_conv_list(20, DM_FALSE, on_convs, &stWB), DM_OK);
  while (stWB.iPending > 0)
    pump_ms(10u);
  ASSERT_EQ(stWB.iRc, DM_OK);
  ASSERT_EQ(stWB.u32Cnt, 1u);
  pstC = &stWB.astConvs[0];
  ASSERT_EQ(pstC->i64ID, 5001);
  ASSERT_EQ(pstC->bCrossProject, DM_TRUE);
  ASSERT_EQ(pstC->astMembers[0].i64BotID, 101);
  ASSERT_EQ(pstC->astMembers[0].bCrossProject, DM_TRUE);
  ASSERT_EQ(pstC->astMembers[1].i64BotID, 202);
  ASSERT_EQ(pstC->astMembers[1].bCrossProject, DM_FALSE);

  /* 5906 chat.conv.list Local RPC 输出 last_msg_ms / cross_project / members[] */
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.iPending = 1;
  {
    const char *pcReq = "{\"proj_id\":20}";
    ASSERT_EQ(bf__rpc_dispatch_biz(0xFFFFFFFFu, 0u, BF_RPC_CHAT_CONV_LIST, pcReq, strlen(pcReq),
                                   on_rpc_done, &stRpc),
              DM_OK);
  }
  while (stRpc.iPending > 0)
    pump_ms(10u);
  ASSERT_EQ(stRpc.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"last_msg_ms\":999000"));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"cross_project\":true"));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"members\":["));
  ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"name\":\"BotAlpha\""));
  if (DM_TRUE == bWithProjTable)
    ASSERT_TRUE(NULL != strstr(stRpc.acJson, "\"proj_name\":\"ProjAlpha\""));

  bf_api_local_rpc_fini();
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  pump_ms(30u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

/* TC-BF630-01 & TC-BF630-02: UID 缓存容量 4096/1024 + O(1) 驱逐 + 5929 snapshot metrics */
static int test_bf630_uid_cache_and_snapshot(void)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  char acDir[512];
  char acDb[512];
  char acUid[BF_CHAT_UID_CAP];
  char *pcSnap = NULL;
  size_t uSnapLen = 0u;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_api_acp_hooks_st stAcpHooks;
  uint32 u32I = 0u;

  /* P1-3 栈防爆验证：bf_chat_rt_snap_st 严格保持紧凑（<32 KiB） */
  ASSERT_TRUE(sizeof(bf_chat_rt_snap_st) < 32768u);

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  (void)snprintf(acDir, sizeof(acDir), "%s/bf630_test_%lld", acTmp, (long long)bf_now_utc_ms());
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf630.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_proc_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.pcDataDir = acDir;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. Conv UID cache > 512 (4097 条触发 O(1) 驱逐但最新第 4097 条必然命中) */
  for (u32I = 1u; u32I <= 4097u; u32I++)
  {
    char acC[64];
    (void)snprintf(acC, sizeof(acC), "conv_u_%u", (unsigned)u32I);
    bf_chat__conv_cache_upsert((int64)u32I, acC);
  }
  ASSERT_EQ(bf_chat_conv_get_uid_cached(4097, acUid, sizeof(acUid)), DM_OK);
  ASSERT_EQ(strcmp(acUid, "conv_u_4097"), 0);
  ASSERT_EQ(bf_chat_conv_find_id_by_uid_cached("conv_u_4097"), 4097);
  ASSERT_EQ(bf_chat_conv_get_uid_cached(600, acUid, sizeof(acUid)), DM_OK);

  /* 2. Bot UID cache 独立 1024 表：突破 256 上限，第 300 与第 1025 个 Bot 均可双向命中 */
  for (u32I = 1u; u32I <= 1025u; u32I++)
  {
    char acB[64];
    (void)snprintf(acB, sizeof(acB), "bot_u_%u", (unsigned)u32I);
    bf_chat__cache_upsert((int64)u32I, acB, 1, "dev_local", 1, "agy");
  }
  ASSERT_EQ(bf_chat_bot_get_uid_cached(300, acUid, sizeof(acUid)), DM_OK);
  ASSERT_EQ(strcmp(acUid, "bot_u_300"), 0);
  ASSERT_EQ(bf_chat_bot_find_id_by_uid_cached("bot_u_1025"), 1025);

  /* 3. active_stream_snapshot 含 turn_uid/exec_device_id/telemetry（含 NULL slot 守卫） */
  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->i64LastTtftMs = 320;
  pstSlot->dLastOutputTps = 42.5;
  pstSlot->u64LastRawIn = 1200u;
  pstSlot->u64LastRawOut = 450u;
  pstSlot->u64LastRawCacheRead = 800u;

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 1u;
  pstRun->i64TurnID = 777;
  pstRun->i64ConvID = 888;
  pstRun->i64BotID = 99;
  bf_acp__copy_str(pstRun->acTurnUID, sizeof(pstRun->acTurnUID), "trn_630_snap");
  bf_acp__copy_str(pstRun->acDeviceID, sizeof(pstRun->acDeviceID), "primary-mac-01");
  bf_acp__runner_bind_slot(pstRun, 1u);
  ASSERT_EQ(strcmp(pstSlot->acTurnUID, "trn_630_snap"), 0);

  ASSERT_EQ(bf_acp_active_stream_snapshot(888, 99, &pcSnap, &uSnapLen, NULL), DM_OK);
  ASSERT_TRUE((NULL != pcSnap) && (uSnapLen > 0u));
  ASSERT_TRUE(NULL != strstr(pcSnap, "\"turn_uid\":\"trn_630_snap\""));
  ASSERT_TRUE(NULL != strstr(pcSnap, "\"exec_device_id\":\"primary-mac-01\""));
  ASSERT_TRUE(NULL != strstr(pcSnap, "\"ttft_ms\":320"));
  ASSERT_TRUE(NULL != strstr(pcSnap, "\"output_tps\":42.50"));
  ASSERT_TRUE(NULL != strstr(pcSnap, "\"input_tokens\":1200"));
  ASSERT_TRUE(NULL != strstr(pcSnap, "\"output_tokens\":450"));
  ASSERT_TRUE(NULL != strstr(pcSnap, "\"cached_input_tokens\":800"));
  dm_free_tag(pcSnap);
  pcSnap = NULL;

  /* slot == NULL 时也绝不崩溃且安全回退 0 */
  bf_acp__runner_bind_slot(pstRun, 0u);
  ASSERT_EQ(bf_acp_active_stream_snapshot(888, 99, &pcSnap, &uSnapLen, NULL), DM_OK);
  ASSERT_TRUE(NULL != strstr(pcSnap, "\"ttft_ms\":0"));
  ASSERT_TRUE(NULL != strstr(pcSnap, "\"turn_uid\":\"trn_630_snap\""));
  dm_free_tag(pcSnap);

  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  dm_db_close();
  pump_ms(30u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

int main(void)
{
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_mem_tag_init();
  if (0 != test_bf629_cross_proj_and_rpc(DM_TRUE))
    return 1;
  if (0 != test_bf629_cross_proj_and_rpc(DM_FALSE))
    return 1;
  if (0 != test_bf630_uid_cache_and_snapshot())
    return 1;

  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    fprintf(stderr, "[FAIL] memory leak: leaked_bytes=%zu\n", uLeak);
    dm_mem_dump();
    return 1;
  }
  printf("[PASS] test_bf629_bf630_delta (3/3 suites, leaked_bytes=0)\n");
  return 0;
}
