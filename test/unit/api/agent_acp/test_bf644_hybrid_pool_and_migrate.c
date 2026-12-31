/**
 ******************************************************************************
 * @file    test_bf644_hybrid_pool_and_migrate.c
 * @brief   BF-644 + BF-646 Layer 3 专项 L1 单元测试：
 *          - TC-644-01: 混合项目分池（3 个 3-Bot 项目进共享拼车池 + 1 个 5-Bot 项目进独享池）
 *          - TC-644-02: 4->5 升级触发无损迁槽（空闲槽立即迁 + 忙碌槽 T3 轮末迁 + session/load
 *                       复用原 session_id + MCP 令牌保留）
 *          - TC-644-03: 5/2 滞回防抖（5->4->3 保持独享，降到 2 才退回拼车且零强制迁出）
 *          - TC-644-04: 最少负载路由 + 0 并发空闲 LRU 优先于溢出派生
 *          - TC-644-05: 独享进程可被空闲回收，拼车首进程常驻保活
 *          - TC-644-06: 同池 LRU proc_hold 引用计数守恒，无提前误杀与 0 泄漏
 *          - TC-644-07: BF-646 Layer 3 共享进程多槽群体静默熔断（>=2 活跃全静默才杀，单槽不误杀）
 *          - TC-644-08: BF-644 v2.1 默认 SOFT_CAP=7u 边界与 12 路活跃裂变 2 分片（每片 <=7）
 *          - TC-644-09: 20m(1200s) 低峰 bDraining 缩容 + 5 死区 + >5 恢复 + 自然排空无损重绑
 *          - TC-644-10: 20m(1200s) 空进程退出 + 全机唯一共享拼车 Primary 常驻（跨 env_fp 唯一）
 *          - TC-644-11: 全机活进程硬顶触顶立收空进程 & 全忙硬吸收（含 0 拼车全独占跨池回退）
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "common/bf_common_util.h"
#include "svc/usage/bf_svc_catalog.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf644_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf644_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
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
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,                          \
              (NULL != _sa) ? _sa : "(null)", (NULL != _sb) ? _sb : "(null)");                     \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static char g_acSelfExe[1024];

/* ========================================================================== */
/* 自举 Mock ACP 服务端（--mock-bf644）                                        */
/* ========================================================================== */

static int run_mock_bf644_server(int argc, char **argv)
{
  const char *pcLogPath = NULL;
  char acLine[16384];
  uint32 u32Seq = 0u;
  int i = 0;

  for (i = 2; i < argc; i++)
  {
    if (0 == strncmp(argv[i], "--log=", 6u))
    {
      pcLogPath = argv[i] + 6u;
    }
  }

  while (NULL != fgets(acLine, sizeof(acLine), stdin))
  {
    dm_json_doc_t *pstDoc = dm_json_read(acLine, strlen(acLine), 65536u, NULL);
    const dm_json_val_t *pstR = NULL;
    const char *pcMethod = NULL;
    uint64 u64Id = 0u;
    if (NULL == pstDoc)
    {
      continue;
    }
    pstR = dm_json_doc_root(pstDoc);
    pcMethod = dm_json_str(pstR, "/method", "");
    u64Id = dm_json_u64(pstR, "/id", 0u);
    if (0 == strcmp(pcMethod, "initialize"))
    {
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"protocolVersion\":1,"
             "\"agentCapabilities\":{\"loadSession\":true,\"extraDirs\":true}}}\n",
             (unsigned long long)u64Id);
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "session/new"))
    {
      u32Seq++;
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"s644_%d_%u\"}}\n",
             (unsigned long long)u64Id, (int)dm_os_getpid(), (unsigned)u32Seq);
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "session/load"))
    {
      const char *pcSid = dm_json_str(pstR, "/params/sessionId", "loaded_sid");
      if (NULL != pcLogPath)
      {
        FILE *pf = fopen(pcLogPath, "a");
        if (NULL != pf)
        {
          fprintf(pf, "load:%s\n", pcSid);
          fclose(pf);
        }
      }
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"%s\"}}\n",
             (unsigned long long)u64Id, pcSid);
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "session/close"))
    {
      const char *pcSid = dm_json_str(pstR, "/params/sessionId", "");
      if (NULL != pcLogPath)
      {
        FILE *pf = fopen(pcLogPath, "a");
        if (NULL != pf)
        {
          fprintf(pf, "close:%s\n", pcSid);
          fclose(pf);
        }
      }
      if (u64Id > 0u)
      {
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{}}\n", (unsigned long long)u64Id);
        fflush(stdout);
      }
    }
    else if (0 == strcmp(pcMethod, "session/prompt"))
    {
      const char *pcSid = dm_json_str(pstR, "/params/sessionId", "");
      const char *pcTxt = dm_json_str(pstR, "/params/prompt/0/text", "");
      if (NULL == strstr(pcTxt, "HOLD_FOREVER"))
      {
        printf(
            "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"%s\","
            "\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
            "\"content\":{\"type\":\"text\",\"text\":\"ok\"}}}}\n",
            pcSid);
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"stopReason\":\"end_turn\"}}\n",
               (unsigned long long)u64Id);
        fflush(stdout);
      }
    }
    dm_json_doc_free(pstDoc);
  }
  return 0;
}

/* ========================================================================== */
/* Test Harness Helpers                                                       */
/* ========================================================================== */

typedef struct path_env
{
  char *pcOldPath;
  bool_t bHadOldPath;
} path_env_st;

static int install_mock_bin(const char *pcBinDir, const char *pcName, const char *pcLogPath)
{
  char acPath[768];
  char acScript[2048];
#ifdef _WIN32
  (void)snprintf(acPath, sizeof(acPath), "%s/%s.cmd", pcBinDir, pcName);
  (void)snprintf(acScript, sizeof(acScript), "@echo off\r\n\"%s\" --mock-bf644 --log=%s %%*\r\n",
                 g_acSelfExe, pcLogPath);
#else
  (void)snprintf(acPath, sizeof(acPath), "%s/%s", pcBinDir, pcName);
  (void)snprintf(acScript, sizeof(acScript),
                 "#!/bin/sh\nexec \"%s\" --mock-bf644 --log=%s \"$@\"\n", g_acSelfExe, pcLogPath);
#endif
  return dm_fs_write_atomic(acPath, acScript, strlen(acScript), 0755);
}

static void setup_path(const char *pcBinDir, path_env_st *pstEnv)
{
  size_t uCap = 32768u;
  size_t uLen = uCap;
  size_t uDirLen = strlen(pcBinDir);
  size_t uOldLen = 0u;
  char *pcNew = NULL;

  memset(pstEnv, 0, sizeof(*pstEnv));
  pstEnv->pcOldPath = (char *)dm_calloc_tag(1u, uCap, DM_MEM_TAG_SCENARIO);
  if ((NULL != pstEnv->pcOldPath) && (0 == dm_os_getenv("PATH", pstEnv->pcOldPath, &uLen)) &&
      ('\0' != pstEnv->pcOldPath[0]))
  {
    pstEnv->bHadOldPath = DM_TRUE;
    uOldLen = strlen(pstEnv->pcOldPath);
  }
  pcNew = (char *)dm_malloc_tag(uDirLen + 2u + uOldLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL != pcNew)
  {
    memcpy(pcNew, pcBinDir, uDirLen);
    if (uOldLen > 0u)
    {
#ifdef _WIN32
      pcNew[uDirLen] = ';';
#else
      pcNew[uDirLen] = ':';
#endif
      memcpy(pcNew + uDirLen + 1u, pstEnv->pcOldPath, uOldLen);
      pcNew[uDirLen + 1u + uOldLen] = '\0';
    }
    else
    {
      pcNew[uDirLen] = '\0';
    }
    (void)dm_os_setenv("PATH", pcNew);
    dm_free_tag(pcNew);
  }
}

static void teardown_path(path_env_st *pstEnv)
{
  if (DM_TRUE == pstEnv->bHadOldPath)
  {
    (void)dm_os_setenv("PATH", pstEnv->pcOldPath);
  }
  else
  {
    (void)dm_os_unsetenv("PATH");
  }
  if (NULL != pstEnv->pcOldPath)
  {
    dm_free_tag(pstEnv->pcOldPath);
    pstEnv->pcOldPath = NULL;
  }
}

static uint16 on_mcp_port(dm_io void *pvUser)
{
  (void)pvUser;
  return 19876u;
}

static void wait_slot_ready(uint32 u32SlotID)
{
  int64 i64Dl = bf_now_utc_ms() + 4000LL;
  while (bf_now_utc_ms() < i64Dl)
  {
    bf_acp_slot_view_st stV;
    if ((DM_OK == bf_acp_slot_get(u32SlotID, &stV)) && (BF_ACP_ST_READY == stV.eState))
    {
      return;
    }
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf644_sleep_ms(5u);
  }
}

static void pump_ms(uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf644_sleep_ms(4u);
  }
}

static uint32 count_live_procs(int64 i64OwnerFilter, bool_t bFilter)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    const bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    if ((DM_TRUE != pstP->bUsed) || (BF_ACP_ST_GONE == pstP->eState) ||
        (BF_ACP_ST_STOPPING == pstP->eState))
    {
      continue;
    }
    if ((DM_TRUE == bFilter) && (pstP->i64OwnerProjID != i64OwnerFilter))
    {
      continue;
    }
    u32Cnt++;
  }
  return u32Cnt;
}

static bool_t file_contains(const char *pcPath, const char *pcSub)
{
  FILE *pf = fopen(pcPath, "rb");
  char acBuf[16384];
  size_t uN = 0u;
  if (NULL == pf)
  {
    return DM_FALSE;
  }
  uN = fread(acBuf, 1u, sizeof(acBuf) - 1u, pf);
  fclose(pf);
  acBuf[uN] = '\0';
  return (NULL != strstr(acBuf, pcSub)) ? DM_TRUE : DM_FALSE;
}

static bool_t trace_has_frame(const char *pcSub1, const char *pcSub2)
{
  bf_acp_trace_item_st astItems[BF_ACP_TRACE_RING_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  memset(astItems, 0, sizeof(astItems));
  if (DM_OK != bf_acp_trace_list(0, astItems, BF_ACP_TRACE_RING_MAX, &u32Cnt))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((NULL != strstr(astItems[u32I].acFrame, pcSub1)) &&
        ((NULL == pcSub2) || (NULL != strstr(astItems[u32I].acFrame, pcSub2))))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int acq_one_env(int64 i64ProjID, int64 i64BotID, uint32 u32ProjBots, const char *pcEnvFp,
                       const char *pcResumeOpt, const char *pcCwd, uint32 *pu32SlotOut)
{
  bf_acp_spawn_req_st stReq;
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcPermMode = "default";
  stReq.pcModel = "default";
  stReq.pcEnvFp = (NULL != pcEnvFp) ? pcEnvFp : "env_bf644";
  stReq.pcCwd = pcCwd;
  stReq.i64ProjID = i64ProjID;
  stReq.i64BotID = i64BotID;
  stReq.i64ConvID = i64BotID * 10;
  stReq.pcDeviceID = "local";
  stReq.pcResumeSessID = pcResumeOpt;
  stReq.u32ProjActiveBotCount = u32ProjBots;
  return bf_acp_acquire_slot(&stReq, pu32SlotOut);
}

static int acq_one(int64 i64ProjID, int64 i64BotID, uint32 u32ProjBots, const char *pcResumeOpt,
                   const char *pcCwd, uint32 *pu32SlotOut)
{
  return acq_one_env(i64ProjID, i64BotID, u32ProjBots, "env_bf644", pcResumeOpt, pcCwd,
                     pu32SlotOut);
}

static void reinit_acp(const char *pcDataDir, uint32 u32SoftCap, uint32 u32MaxSess,
                       uint32 u32StallMs)
{
  bf_api_acp_hooks_st stHooks;
  bf_acp_pool_cfg_st stCfg;
  bf_api_acp_fini();
  pump_ms(60u);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.pfGetMcpPort = on_mcp_port;
  stHooks.pcDataDir = pcDataDir;
  (void)bf_api_acp_init(&stHooks);
  (void)bf_acp_pool_config_get(&stCfg);
  stCfg.u32SoftMuxCap = u32SoftCap;
  stCfg.u32MaxSessions = u32MaxSess;
  stCfg.u32SharedProcStallMs = u32StallMs;
  (void)bf_acp_pool_config_set(&stCfg);
}

/* ========================================================================== */
/* TC-644-01..07                                                              */
/* ========================================================================== */

static int tc_644_01_hybrid_pool_routing(const char *pcDataDir, const char *pcCwd)
{
  uint32 au32CarSlots[8];
  uint32 u32ExclSlot = 0u;
  bf_acp_slot_view_st stV;
  uint32 u32I = 0u;

  reinit_acp(pcDataDir, 0u, 64u, 180000u);

  /* 3 small projects (3 bots each) -> Carpool (i64OwnerProjID==0).
   * Default SOFT_CAP=7u: 7 active stay on 1 shard, 8th overflows into 2nd Carpool shard. */
  for (u32I = 0u; u32I < 7u; u32I++)
  {
    int64 i64Proj = 100 + (int64)(u32I / 3u);
    int64 i64Bot = 1000 + (int64)u32I;
    ASSERT_EQ(DM_OK, acq_one(i64Proj, i64Bot, 3u, NULL, pcCwd, &au32CarSlots[u32I]));
    wait_slot_ready(au32CarSlots[u32I]);
    ASSERT_EQ(DM_OK, bf_acp_slot_get(au32CarSlots[u32I], &stV));
    ASSERT_EQ(stV.i64OwnerProjID, 0);
    g_stAcpMgr.astSlots[au32CarSlots[u32I] - 1u].u32ActiveTurns = 1u;
  }
  ASSERT_EQ(count_live_procs(0, DM_TRUE), 1u);

  /* 8th small-project bot overflows to 2nd Carpool shard */
  ASSERT_EQ(DM_OK, acq_one(102, 1007, 3u, NULL, pcCwd, &au32CarSlots[7]));
  wait_slot_ready(au32CarSlots[7]);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(au32CarSlots[7], &stV));
  ASSERT_EQ(stV.i64OwnerProjID, 0);
  ASSERT_EQ(count_live_procs(0, DM_TRUE), 2u);

  /* 1 large project (5 bots) -> Exclusive (i64OwnerProjID==200), isolated from Carpool */
  ASSERT_EQ(DM_OK, acq_one(200, 2001, 5u, NULL, pcCwd, &u32ExclSlot));
  wait_slot_ready(u32ExclSlot);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32ExclSlot, &stV));
  ASSERT_EQ(stV.i64OwnerProjID, 200);
  ASSERT_EQ(count_live_procs(200, DM_TRUE), 1u);
  ASSERT_EQ(count_live_procs(0, DM_TRUE), 2u);

  for (u32I = 0u; u32I < 7u; u32I++)
  {
    g_stAcpMgr.astSlots[au32CarSlots[u32I] - 1u].u32ActiveTurns = 0u;
  }
  printf(
      "  [PASS] TC-644-01 hybrid carpool(2 shards, soft_cap=7) + exclusive(proj=200) isolation\n");
  return 0;
}

static int tc_644_02_lossless_migration(const char *pcDataDir, const char *pcCwd,
                                        const char *pcLogPath)
{
  uint32 au32Slots[5];
  bf_acp_slot_view_st stV;
  char acBusySess[128];
  char acBusyTok[128];
  char acTokAfter[128];
  char acNeedle[192];
  uint32 u32NewSlot = 0u;
  uint32 u32I = 0u;

  (void)remove(pcLogPath);
  reinit_acp(pcDataDir, 8u, 64u, 180000u);

  /* Proj 300 starts with 4 bots on Carpool */
  for (u32I = 0u; u32I < 4u; u32I++)
  {
    ASSERT_EQ(DM_OK, acq_one(300, 3000 + (int64)u32I, 4u, NULL, pcCwd, &au32Slots[u32I]));
    wait_slot_ready(au32Slots[u32I]);
    ASSERT_EQ(DM_OK, bf_acp_slot_get(au32Slots[u32I], &stV));
    ASSERT_EQ(stV.i64OwnerProjID, 0);
  }
  /* Make bot 3003 busy right before promotion */
  ASSERT_EQ(DM_OK, bf_acp_slot_get(au32Slots[3], &stV));
  (void)snprintf(acBusySess, sizeof(acBusySess), "%s", stV.acNativeSessID);
  ASSERT_TRUE('\0' != acBusySess[0]);
  ASSERT_TRUE(bf_acp__sess_token_lookup(300, 3003, acBusySess, acBusyTok, sizeof(acBusyTok)));
  g_stAcpMgr.astSlots[au32Slots[3] - 1u].u32ActiveTurns = 1u;

  /* 5th bot promotes Proj 300 -> Exclusive! */
  ASSERT_EQ(DM_OK, acq_one(300, 3004, 5u, NULL, pcCwd, &au32Slots[4]));
  wait_slot_ready(au32Slots[4]);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(au32Slots[4], &stV));
  ASSERT_EQ(stV.i64OwnerProjID, 300);

  /* Idle slots 0..2 drained immediately (T1; slot 0's numeric ID may be reused by bot 3004 on
   * Exclusive proc); busy slot 3 stays alive with bPendingMigrate=TRUE on Carpool proc */
  ASSERT_TRUE((au32Slots[4] == au32Slots[0]) ||
              (DM_NOT_FOUND == bf_acp_slot_get(au32Slots[0], &stV)));
  ASSERT_EQ(DM_NOT_FOUND, bf_acp_slot_get(au32Slots[1], &stV));
  ASSERT_EQ(DM_NOT_FOUND, bf_acp_slot_get(au32Slots[2], &stV));
  ASSERT_EQ(DM_OK, bf_acp_slot_get(au32Slots[3], &stV));
  ASSERT_EQ(stV.bPendingMigrate, DM_TRUE);
  ASSERT_EQ(stV.i64OwnerProjID, 0);

  /* Finish busy turn -> T3 drains slot 3 without revoking MCP token */
  g_stAcpMgr.astSlots[au32Slots[3] - 1u].u32ActiveTurns = 0u;
  bf_acp__finish_turn_if_draining(&g_stAcpMgr.astSlots[au32Slots[3] - 1u]);
  ASSERT_EQ(DM_NOT_FOUND, bf_acp_slot_get(au32Slots[3], &stV));
  ASSERT_TRUE(bf_acp__sess_token_lookup(300, 3003, acBusySess, acTokAfter, sizeof(acTokAfter)));
  ASSERT_STR_EQ(acBusyTok, acTokAfter);

  /* Re-acquire bot 3003 with persisted acBusySess -> lands on Exclusive proc via session/load! */
  ASSERT_EQ(DM_OK, acq_one(300, 3003, 5u, acBusySess, pcCwd, &u32NewSlot));
  wait_slot_ready(u32NewSlot);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32NewSlot, &stV));
  ASSERT_EQ(stV.i64OwnerProjID, 300);
  ASSERT_STR_EQ(stV.acNativeSessID, acBusySess);
  pump_ms(50u);
  (void)snprintf(acNeedle, sizeof(acNeedle), "close:%s", acBusySess);
  ASSERT_TRUE(file_contains(pcLogPath, acNeedle));
  (void)snprintf(acNeedle, sizeof(acNeedle), "load:%s", acBusySess);
  ASSERT_TRUE(file_contains(pcLogPath, acNeedle));
  printf("  [PASS] TC-644-02 4->5 lossless migration (T1+T3+session/close+session/load+token)\n");
  return 0;
}

static int tc_644_03_hysteresis_5_2(const char *pcDataDir, const char *pcCwd)
{
  uint32 u32S1 = 0u;
  uint32 u32S2 = 0u;
  uint32 u32S3 = 0u;
  bf_acp_slot_view_st stV;

  reinit_acp(pcDataDir, 8u, 64u, 180000u);
  ASSERT_EQ(DM_OK, acq_one(400, 4001, 5u, NULL, pcCwd, &u32S1));
  wait_slot_ready(u32S1);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S1, &stV));
  ASSERT_EQ(stV.i64OwnerProjID, 400);

  /* Drop to 4 and 3 -> deadband keeps Exclusive! */
  ASSERT_EQ(bf_acp__shard_resolve_owner_proj(400, 4u, NULL), 400);
  ASSERT_EQ(bf_acp__shard_resolve_owner_proj(400, 3u, NULL), 400);
  ASSERT_EQ(DM_OK, acq_one(400, 4002, 3u, NULL, pcCwd, &u32S2));
  wait_slot_ready(u32S2);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S2, &stV));
  ASSERT_EQ(stV.i64OwnerProjID, 400);

  /* Drop to 2 -> demotes to Carpool for NEW slots, ZERO forced migration on existing slot! */
  ASSERT_EQ(bf_acp__shard_resolve_owner_proj(400, 2u, NULL), 0);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S1, &stV));
  ASSERT_EQ(stV.bPendingMigrate, DM_FALSE);
  ASSERT_EQ(stV.i64OwnerProjID, 400);
  ASSERT_EQ(DM_OK, acq_one(400, 4003, 2u, NULL, pcCwd, &u32S3));
  wait_slot_ready(u32S3);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S3, &stV));
  ASSERT_EQ(stV.i64OwnerProjID, 0);
  printf("  [PASS] TC-644-03 5/2 hysteresis deadband + passive demotion\n");
  return 0;
}

static int tc_644_04_least_loaded_and_idle_lru(const char *pcDataDir, const char *pcCwd)
{
  uint32 u32S1 = 0u, u32S2 = 0u, u32S3 = 0u, u32S4 = 0u, u32S5 = 0u;
  bf_acp_slot_view_st stV1, stV2, stV3, stV4, stV5;

  reinit_acp(pcDataDir, 2u, 4u, 180000u);

  /* Two active slots fill softCap=2 on shard 1 */
  ASSERT_EQ(DM_OK, acq_one(500, 5001, 2u, NULL, pcCwd, &u32S1));
  wait_slot_ready(u32S1);
  g_stAcpMgr.astSlots[u32S1 - 1u].u32ActiveTurns = 1u;
  ASSERT_EQ(DM_OK, acq_one(500, 5002, 2u, NULL, pcCwd, &u32S2));
  wait_slot_ready(u32S2);
  g_stAcpMgr.astSlots[u32S2 - 1u].u32ActiveTurns = 1u;
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S1, &stV1));
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S2, &stV2));
  ASSERT_EQ(stV1.u32ProcID, stV2.u32ProcID);

  /* 3rd slot overflows to shard 2 because active_turns > 0 */
  ASSERT_EQ(DM_OK, acq_one(500, 5003, 2u, NULL, pcCwd, &u32S3));
  wait_slot_ready(u32S3);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S3, &stV3));
  ASSERT_TRUE(stV3.u32ProcID != stV1.u32ProcID);

  /* 4th slot routes to least-loaded shard 2 (0 active turns < 2) */
  ASSERT_EQ(DM_OK, acq_one(500, 5004, 2u, NULL, pcCwd, &u32S4));
  wait_slot_ready(u32S4);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S4, &stV4));
  ASSERT_EQ(stV4.u32ProcID, stV3.u32ProcID);

  /* Now make ALL slots idle -> 5th slot reuses via Stage-2 idle LRU (still only 2 shards!) */
  g_stAcpMgr.astSlots[u32S1 - 1u].u32ActiveTurns = 0u;
  g_stAcpMgr.astSlots[u32S2 - 1u].u32ActiveTurns = 0u;
  g_stAcpMgr.astSlots[u32S1 - 1u].u64LastActiveMonoMs = 100u;
  ASSERT_EQ(DM_OK, acq_one(500, 5005, 2u, NULL, pcCwd, &u32S5));
  wait_slot_ready(u32S5);
  ASSERT_EQ(count_live_procs(0, DM_TRUE), 2u);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S5, &stV5));
  ASSERT_EQ(stV5.u32ProcID, stV1.u32ProcID);
  printf("  [PASS] TC-644-04 least-loaded routing + zero-concurrency idle LRU\n");
  return 0;
}

static int tc_644_05_primary_pin_and_excl_sweep(const char *pcDataDir, const char *pcCwd)
{
  uint32 u32CarSlot = 0u;
  uint32 u32ExclSlot = 0u;
  bf_acp_slot_view_st stVCar, stVExcl;
  bf_acp_proc_st *pstCar = NULL;
  bf_acp_proc_st *pstExcl = NULL;
  uint32 u32Swept = 0u;

  reinit_acp(pcDataDir, 8u, 64u, 180000u);
  ASSERT_EQ(DM_OK, acq_one(601, 6001, 2u, NULL, pcCwd, &u32CarSlot));
  wait_slot_ready(u32CarSlot);
  ASSERT_EQ(DM_OK, acq_one(602, 6002, 5u, NULL, pcCwd, &u32ExclSlot));
  wait_slot_ready(u32ExclSlot);

  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32CarSlot, &stVCar));
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32ExclSlot, &stVExcl));
  pstCar = bf_acp__proc_by_id(stVCar.u32ProcID);
  pstExcl = bf_acp__proc_by_id(stVExcl.u32ProcID);
  ASSERT_TRUE(NULL != pstCar);
  ASSERT_TRUE(NULL != pstExcl);
  ASSERT_EQ(bf_acp__proc_is_primary(pstCar), DM_TRUE);
  ASSERT_EQ(bf_acp__proc_is_primary(pstExcl), DM_FALSE);

  u32Swept = bf_acp_pool_sweep_idle((uint64)bf_now_mono_ms() + 3600000ULL);
  pump_ms(80u);
  ASSERT_TRUE(u32Swept >= 1u);
  ASSERT_EQ(count_live_procs(602, DM_TRUE), 0u);
  ASSERT_EQ(count_live_procs(0, DM_TRUE), 1u);
  printf("  [PASS] TC-644-05 exclusive proc swept on idle, carpool primary pinned warm\n");
  return 0;
}

static int tc_644_06_lru_proc_hold_refcount(const char *pcDataDir, const char *pcCwd)
{
  uint32 u32S1 = 0u, u32S2 = 0u, u32S3 = 0u, u32S4 = 0u;
  bf_acp_slot_view_st stV1, stV3, stV4;
  bf_acp_proc_st *pstP = NULL;

  reinit_acp(pcDataDir, 2u, 2u, 180000u);
  ASSERT_EQ(DM_OK, acq_one(700, 7001, 2u, NULL, pcCwd, &u32S1));
  wait_slot_ready(u32S1);
  ASSERT_EQ(DM_OK, acq_one(700, 7002, 2u, NULL, pcCwd, &u32S2));
  wait_slot_ready(u32S2);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S1, &stV1));

  /* Trigger 2 consecutive pool-scoped LRU evictions on same proc */
  g_stAcpMgr.astSlots[u32S1 - 1u].u64LastActiveMonoMs = 10u;
  ASSERT_EQ(DM_OK, acq_one(700, 7003, 2u, NULL, pcCwd, &u32S3));
  wait_slot_ready(u32S3);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S3, &stV3));
  ASSERT_EQ(stV3.u32ProcID, stV1.u32ProcID);

  g_stAcpMgr.astSlots[u32S2 - 1u].u64LastActiveMonoMs = 20u;
  ASSERT_EQ(DM_OK, acq_one(700, 7004, 2u, NULL, pcCwd, &u32S4));
  wait_slot_ready(u32S4);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S4, &stV4));
  ASSERT_EQ(stV4.u32ProcID, stV1.u32ProcID);

  pstP = bf_acp__proc_by_id(stV1.u32ProcID);
  ASSERT_TRUE(NULL != pstP);
  ASSERT_EQ(pstP->u32AttachedSlots, 2u);
  ASSERT_TRUE(bf_acp__proc_handle_is_alive(pstP->hProc));

  /* Detaching both remaining slots must NOT crash or leave stale refcount */
  ASSERT_EQ(DM_OK, bf_acp_stop_slot(u32S3));
  ASSERT_EQ(DM_OK, bf_acp_stop_slot(u32S4));
  ASSERT_EQ(pstP->u32AttachedSlots, 0u);
  printf("  [PASS] TC-644-06 LRU proc_hold refcount parity intact\n");
  return 0;
}

static int tc_644_07_shared_proc_collective_stall(const char *pcDataDir, const char *pcCwd)
{
  uint32 u32S1 = 0u, u32S2 = 0u;
  bf_acp_slot_view_st stV1, stV2;
  uint64 u64Base = 0u;

  reinit_acp(pcDataDir, 8u, 64u, 200u);
  ASSERT_EQ(DM_OK, acq_one(800, 8001, 2u, NULL, pcCwd, &u32S1));
  wait_slot_ready(u32S1);
  ASSERT_EQ(DM_OK, acq_one(800, 8002, 2u, NULL, pcCwd, &u32S2));
  wait_slot_ready(u32S2);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S1, &stV1));
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32S2, &stV2));
  ASSERT_EQ(stV1.u32ProcID, stV2.u32ProcID);

  /* Case A: Only 1 active runner silent >200ms -> collective breaker MUST NOT fire! */
  u64Base = (uint64)bf_now_mono_ms();
  memset(&g_astAcpRunners[0], 0, sizeof(g_astAcpRunners[0]));
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].u32SlotID = u32S1;
  g_astAcpRunners[0].i64BotID = 8001;
  g_astAcpRunners[0].i64TurnID = 9001;
  g_astAcpRunners[0].u64LastProgressMonoMs = u64Base;
  g_stAcpMgr.astSlots[u32S1 - 1u].u64LastRxMonoMs = u64Base;
  g_stAcpMgr.astProcs[stV1.u32ProcID - 1u].u64LastRxMonoMs = u64Base;
  bf_acp__watchdog_tick_shared_procs(u64Base + 500ULL);
  ASSERT_EQ(count_live_procs(0, DM_TRUE), 1u);

  /* Case B: 2 active runners on same shared proc BOTH silent >200ms -> kill & teardown! */
  memset(&g_astAcpRunners[1], 0, sizeof(g_astAcpRunners[1]));
  g_astAcpRunners[1].bUsed = DM_TRUE;
  g_astAcpRunners[1].u32SlotID = u32S2;
  g_astAcpRunners[1].i64BotID = 8002;
  g_astAcpRunners[1].i64TurnID = 9002;
  g_astAcpRunners[1].u64LastProgressMonoMs = u64Base;
  g_stAcpMgr.astSlots[u32S2 - 1u].u64LastRxMonoMs = u64Base;
  bf_acp__watchdog_tick_shared_procs(u64Base + 500ULL);
  pump_ms(80u);
  ASSERT_EQ(count_live_procs(0, DM_TRUE), 0u);

  g_astAcpRunners[0].bUsed = DM_FALSE;
  g_astAcpRunners[1].bUsed = DM_FALSE;
  printf("  [PASS] TC-644-07 shared-proc collective stall breaker (>=2 kills, 1 safe)\n");
  return 0;
}

static int tc_644_08_soft_cap_7_boundary(const char *pcDataDir, const char *pcCwd)
{
  bf_acp_pool_cfg_st stCfg;
  uint32 au32Slots[12];
  bf_acp_slot_view_st stV;
  uint32 u32I = 0u;

  reinit_acp(pcDataDir, 0u, 64u, 180000u);
  ASSERT_EQ(DM_OK, bf_acp_pool_config_get(&stCfg));
  ASSERT_EQ(stCfg.u32SoftMuxCap, 7u);
  ASSERT_EQ(stCfg.u32IdleCloseSec, 1200u);
  ASSERT_EQ(stCfg.u32ScaleDownSec, 1200u);
  ASSERT_EQ(stCfg.u32MaxLiveProcs, 10u);

  /* First 7 active turns stay inside 1 exclusive proc */
  for (u32I = 0u; u32I < 7u; u32I++)
  {
    ASSERT_EQ(DM_OK, acq_one(901, 9100 + (int64)u32I, 12u, NULL, pcCwd, &au32Slots[u32I]));
    wait_slot_ready(au32Slots[u32I]);
    g_stAcpMgr.astSlots[au32Slots[u32I] - 1u].u32ActiveTurns = 1u;
  }
  ASSERT_EQ(count_live_procs(901, DM_TRUE), 1u);

  /* 8th..12th active turns split to 2nd shard; each shard <= 7 active turns */
  for (u32I = 7u; u32I < 12u; u32I++)
  {
    ASSERT_EQ(DM_OK, acq_one(901, 9100 + (int64)u32I, 12u, NULL, pcCwd, &au32Slots[u32I]));
    wait_slot_ready(au32Slots[u32I]);
    g_stAcpMgr.astSlots[au32Slots[u32I] - 1u].u32ActiveTurns = 1u;
  }
  ASSERT_EQ(count_live_procs(901, DM_TRUE), 2u);
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    const bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    if ((DM_TRUE == pstP->bUsed) && (901 == pstP->i64OwnerProjID))
    {
      ASSERT_TRUE(bf_acp__shard_proc_active_turns(pstP) <= 7u);
    }
  }
  ASSERT_EQ(DM_OK, bf_acp_slot_get(au32Slots[0], &stV));
  ASSERT_EQ(stV.i64OwnerProjID, 901);
  for (u32I = 0u; u32I < 12u; u32I++)
  {
    g_stAcpMgr.astSlots[au32Slots[u32I] - 1u].u32ActiveTurns = 0u;
  }
  printf(
      "  [PASS] TC-644-08 default SOFT_CAP=7u boundary & 12 active turns -> 2 shards (<=7 each)\n");
  return 0;
}

static int tc_644_09_scale_down_draining_and_recover(const char *pcDataDir, const char *pcCwd,
                                                     const char *pcLogPath)
{
  bf_acp_pool_cfg_st stCfg;
  uint32 au32Slots[10];
  bf_acp_slot_view_st stV0, stV7, stVNew;
  bf_acp_proc_st *pstP1 = NULL;
  bf_acp_proc_st *pstP2 = NULL;
  uint64 u64T0 = 0u;
  char acOverflowSid[128];
  char acTokBefore[128];
  char acTokAfter[128];
  char acNeedle[192];
  uint32 u32I = 0u;

  (void)remove(pcLogPath);
  reinit_acp(pcDataDir, 0u, 64u, 180000u);
  /* Also verify P2-1: scale-down works even when u32IdleCloseSec == 0 */
  ASSERT_EQ(DM_OK, bf_acp_pool_config_get(&stCfg));
  stCfg.u32IdleCloseSec = 0u;
  stCfg.u32ScaleDownSec = 1200u;
  ASSERT_EQ(DM_OK, bf_acp_pool_config_set(&stCfg));

  for (u32I = 0u; u32I < 8u; u32I++)
  {
    ASSERT_EQ(DM_OK, acq_one(902, 9200 + (int64)u32I, 10u, NULL, pcCwd, &au32Slots[u32I]));
    wait_slot_ready(au32Slots[u32I]);
    g_stAcpMgr.astSlots[au32Slots[u32I] - 1u].u32ActiveTurns = 1u;
  }
  ASSERT_EQ(count_live_procs(902, DM_TRUE), 2u);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(au32Slots[0], &stV0));
  ASSERT_EQ(DM_OK, bf_acp_slot_get(au32Slots[7], &stV7));
  ASSERT_TRUE(stV0.u32ProcID != stV7.u32ProcID);
  pstP1 = bf_acp__proc_by_id(stV0.u32ProcID);
  pstP2 = bf_acp__proc_by_id(stV7.u32ProcID);
  ASSERT_TRUE((NULL != pstP1) && (NULL != pstP2));

  /* Drop pool active turns to 4 (3 on P1, 1 on P2) */
  for (u32I = 3u; u32I < 7u; u32I++)
  {
    g_stAcpMgr.astSlots[au32Slots[u32I] - 1u].u32ActiveTurns = 0u;
  }
  u64T0 = (uint64)bf_now_mono_ms() + 10000ULL;
  (void)bf_acp_pool_sweep_idle(u64T0);
  ASSERT_EQ(pstP2->bDraining, DM_FALSE);
  (void)bf_acp_pool_sweep_idle(u64T0 + 1199000ULL);
  ASSERT_EQ(pstP2->bDraining, DM_FALSE);
  (void)bf_acp_pool_sweep_idle(u64T0 + 1200000ULL);
  ASSERT_EQ(pstP2->bDraining, DM_TRUE);
  ASSERT_EQ(pstP1->bDraining, DM_FALSE);

  /* Active == 5 deadband: new slot skips draining P2 -> lands on P1, P2 remains draining */
  ASSERT_EQ(DM_OK, acq_one(902, 9208, 10u, NULL, pcCwd, &au32Slots[8]));
  wait_slot_ready(au32Slots[8]);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(au32Slots[8], &stVNew));
  ASSERT_EQ(stVNew.u32ProcID, stV0.u32ProcID);
  g_stAcpMgr.astSlots[au32Slots[8] - 1u].u32ActiveTurns = 1u; /* total active now 5 */
  (void)bf_acp_pool_sweep_idle(u64T0 + 1260000ULL);
  ASSERT_EQ(pstP2->bDraining, DM_TRUE);

  /* Scenario A: active surges >5 (5+1>=6) -> 0ms instant recovery clears bDraining */
  ASSERT_EQ(DM_OK, acq_one(902, 9209, 10u, NULL, pcCwd, &au32Slots[9]));
  wait_slot_ready(au32Slots[9]);
  ASSERT_EQ(pstP2->bDraining, DM_FALSE);

  /* Scenario B: drop back to 4 (3 on P1, 1 on P2), wait 1200s, finish P2's last turn -> reap */
  g_stAcpMgr.astSlots[au32Slots[8] - 1u].u32ActiveTurns = 0u;
  g_stAcpMgr.astSlots[au32Slots[9] - 1u].u32ActiveTurns = 0u;
  ASSERT_EQ(DM_OK, bf_acp_slot_get(au32Slots[7], &stV7));
  (void)snprintf(acOverflowSid, sizeof(acOverflowSid), "%s", stV7.acNativeSessID);
  ASSERT_TRUE(
      bf_acp__sess_token_lookup(902, 9207, acOverflowSid, acTokBefore, sizeof(acTokBefore)));

  u64T0 += 2000000ULL;
  (void)bf_acp_pool_sweep_idle(u64T0);
  (void)bf_acp_pool_sweep_idle(u64T0 + 1200000ULL);
  ASSERT_EQ(pstP2->bDraining, DM_TRUE);
  /* Make all slots on P2 idle except slot 7, then finish slot 7 -> immediate graceful reap */
  g_stAcpMgr.astSlots[au32Slots[7] - 1u].u32ActiveTurns = 0u;
  bf_acp__finish_turn_if_draining(&g_stAcpMgr.astSlots[au32Slots[7] - 1u]);
  pump_ms(80u);
  ASSERT_EQ(count_live_procs(902, DM_TRUE), 1u);
  ASSERT_TRUE(bf_acp__sess_token_lookup(902, 9207, acOverflowSid, acTokAfter, sizeof(acTokAfter)));
  ASSERT_STR_EQ(acTokBefore, acTokAfter);

  /* Re-acquire bot 9207 with saved native_sess_id -> lands on P1 via session/load */
  {
    uint32 u32Rebound = 0u;
    ASSERT_EQ(DM_OK, acq_one(902, 9207, 10u, acOverflowSid, pcCwd, &u32Rebound));
    wait_slot_ready(u32Rebound);
    ASSERT_EQ(DM_OK, bf_acp_slot_get(u32Rebound, &stVNew));
    ASSERT_EQ(stVNew.u32ProcID, stV0.u32ProcID);
    ASSERT_STR_EQ(stVNew.acNativeSessID, acOverflowSid);
    pump_ms(50u);
    ASSERT_TRUE(trace_has_frame("\"session/close\"", acOverflowSid));
    (void)snprintf(acNeedle, sizeof(acNeedle), "load:%s", acOverflowSid);
    ASSERT_TRUE(file_contains(pcLogPath, acNeedle));
  }
  for (u32I = 0u; u32I < 3u; u32I++)
  {
    g_stAcpMgr.astSlots[au32Slots[u32I] - 1u].u32ActiveTurns = 0u;
  }
  printf("  [PASS] TC-644-09 1200s low-load bDraining + 5 deadband + >5 recover + lossless reap\n");
  return 0;
}

static int tc_644_10_idle_1200s_and_global_primary(const char *pcDataDir, const char *pcCwd)
{
  uint32 u32Car1 = 0u, u32Car2 = 0u, u32Excl = 0u;
  bf_acp_slot_view_st stV1, stV2, stVEx;
  bf_acp_proc_st *pstC1 = NULL;
  bf_acp_proc_st *pstC2 = NULL;
  bf_acp_proc_st *pstEx = NULL;
  char acExSid[128];
  char acTokBefore[128];
  char acTokAfter[128];
  uint64 u64Base = 0u;

  reinit_acp(pcDataDir, 0u, 64u, 180000u);
  /* Two carpool procs with DIFFERENT env_fp + 1 exclusive proc */
  ASSERT_EQ(DM_OK, acq_one_env(910, 9301, 2u, "env_primary_a", NULL, pcCwd, &u32Car1));
  wait_slot_ready(u32Car1);
  ASSERT_EQ(DM_OK, acq_one_env(911, 9302, 2u, "env_carpool_b", NULL, pcCwd, &u32Car2));
  wait_slot_ready(u32Car2);
  ASSERT_EQ(DM_OK, acq_one_env(912, 9303, 5u, "env_primary_a", NULL, pcCwd, &u32Excl));
  wait_slot_ready(u32Excl);

  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32Car1, &stV1));
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32Car2, &stV2));
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32Excl, &stVEx));
  pstC1 = bf_acp__proc_by_id(stV1.u32ProcID);
  pstC2 = bf_acp__proc_by_id(stV2.u32ProcID);
  pstEx = bf_acp__proc_by_id(stVEx.u32ProcID);
  ASSERT_TRUE((NULL != pstC1) && (NULL != pstC2) && (NULL != pstEx));
  ASSERT_TRUE(stV1.u32ProcID != stV2.u32ProcID);
  ASSERT_EQ(bf_acp__proc_is_primary(pstC1), DM_TRUE);
  ASSERT_EQ(bf_acp__proc_is_primary(pstC2), DM_FALSE);
  ASSERT_EQ(bf_acp__proc_is_primary(pstEx), DM_FALSE);

  (void)snprintf(acExSid, sizeof(acExSid), "%s", stVEx.acNativeSessID);
  ASSERT_TRUE(bf_acp__sess_token_lookup(912, 9303, acExSid, acTokBefore, sizeof(acTokBefore)));

  u64Base = (uint64)bf_now_mono_ms();
  pstC1->u64LastActiveMonoMs = u64Base;
  pstC2->u64LastActiveMonoMs = u64Base;
  pstEx->u64LastActiveMonoMs = u64Base;
  g_stAcpMgr.astSlots[u32Car1 - 1u].u64LastActiveMonoMs = u64Base;
  g_stAcpMgr.astSlots[u32Car2 - 1u].u64LastActiveMonoMs = u64Base;
  g_stAcpMgr.astSlots[u32Excl - 1u].u64LastActiveMonoMs = u64Base;

  /* 1199s -> all 3 procs still live */
  (void)bf_acp_pool_sweep_idle(u64Base + 1199000ULL);
  pump_ms(50u);
  ASSERT_EQ(count_live_procs(0, DM_FALSE), 3u);

  /* 1200s -> exclusive + 2nd carpool proc exit, ONLY global unique carpool primary stays warm */
  (void)bf_acp_pool_sweep_idle(u64Base + 1200000ULL);
  pump_ms(80u);
  ASSERT_EQ(count_live_procs(0, DM_FALSE), 1u);
  ASSERT_EQ(count_live_procs(0, DM_TRUE), 1u);
  ASSERT_EQ(count_live_procs(912, DM_TRUE), 0u);
  ASSERT_TRUE(bf_acp__sess_token_lookup(912, 9303, acExSid, acTokAfter, sizeof(acTokAfter)));
  ASSERT_STR_EQ(acTokBefore, acTokAfter);
  printf("  [PASS] TC-644-10 1200s idle exit + global unique carpool primary warm\n");
  return 0;
}

static int tc_644_11_max_live_procs_hard_cap(const char *pcDataDir, const char *pcCwd)
{
  bf_acp_pool_cfg_st stCfg;
  uint32 u32Car = 0u, u32Ex1 = 0u, u32Ex2 = 0u, u32Ex3 = 0u, u32Ex4 = 0u;
  bf_acp_slot_view_st stV1, stV4;
  char acEx1Sid[128];
  char acTokBefore[128];
  char acTokAfter[128];

  reinit_acp(pcDataDir, 2u, 64u, 180000u);
  ASSERT_EQ(DM_OK, bf_acp_pool_config_get(&stCfg));
  stCfg.u32MaxLiveProcs = 3u;
  ASSERT_EQ(DM_OK, bf_acp_pool_config_set(&stCfg));

  /* Part A: Fill 3 live procs: 1 carpool primary (idle) + Ex1 (idle) + Ex2 (busy) */
  ASSERT_EQ(DM_OK, acq_one(920, 9401, 2u, NULL, pcCwd, &u32Car));
  wait_slot_ready(u32Car);
  ASSERT_EQ(DM_OK, acq_one(921, 9402, 5u, NULL, pcCwd, &u32Ex1));
  wait_slot_ready(u32Ex1);
  ASSERT_EQ(DM_OK, acq_one(922, 9403, 5u, NULL, pcCwd, &u32Ex2));
  wait_slot_ready(u32Ex2);
  g_stAcpMgr.astSlots[u32Ex2 - 1u].u32ActiveTurns = 1u;
  ASSERT_EQ(count_live_procs(0, DM_FALSE), 3u);

  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32Ex1, &stV1));
  (void)snprintf(acEx1Sid, sizeof(acEx1Sid), "%s", stV1.acNativeSessID);
  ASSERT_TRUE(bf_acp__sess_token_lookup(921, 9402, acEx1Sid, acTokBefore, sizeof(acTokBefore)));

  /* New exclusive proj 923 hits cap=3 -> Level 1 immediately reclaims idle Ex1 (not primary) */
  ASSERT_EQ(DM_OK, acq_one(923, 9404, 5u, NULL, pcCwd, &u32Ex3));
  wait_slot_ready(u32Ex3);
  pump_ms(60u);
  ASSERT_EQ(count_live_procs(0, DM_FALSE), 3u);
  ASSERT_EQ(count_live_procs(921, DM_TRUE), 0u);
  ASSERT_EQ(count_live_procs(923, DM_TRUE), 1u);
  ASSERT_TRUE(bf_acp__sess_token_lookup(921, 9402, acEx1Sid, acTokAfter, sizeof(acTokAfter)));
  ASSERT_STR_EQ(acTokBefore, acTokAfter);

  /* Part B: All 3 live procs busy -> new exclusive proj 924 absorbs onto carpool (no kill, cap=3)
   */
  g_stAcpMgr.astSlots[u32Car - 1u].u32ActiveTurns = 1u;
  g_stAcpMgr.astSlots[u32Ex3 - 1u].u32ActiveTurns = 1u;
  ASSERT_EQ(DM_OK, acq_one(924, 9405, 5u, NULL, pcCwd, &u32Ex4));
  wait_slot_ready(u32Ex4);
  ASSERT_EQ(count_live_procs(0, DM_FALSE), 3u);
  ASSERT_EQ(DM_OK, bf_acp_slot_get(u32Ex4, &stV4));
  ASSERT_EQ(stV4.i64OwnerProjID, 0);

  g_stAcpMgr.astSlots[u32Car - 1u].u32ActiveTurns = 0u;
  g_stAcpMgr.astSlots[u32Ex2 - 1u].u32ActiveTurns = 0u;
  g_stAcpMgr.astSlots[u32Ex3 - 1u].u32ActiveTurns = 0u;

  /* Part C (P2-2): 0 carpool procs + 3 busy exclusive procs -> 4th exclusive cross-pool absorbs */
  reinit_acp(pcDataDir, 2u, 64u, 180000u);
  ASSERT_EQ(DM_OK, bf_acp_pool_config_get(&stCfg));
  stCfg.u32MaxLiveProcs = 3u;
  ASSERT_EQ(DM_OK, bf_acp_pool_config_set(&stCfg));
  ASSERT_EQ(DM_OK, acq_one(931, 9501, 5u, NULL, pcCwd, &u32Ex1));
  wait_slot_ready(u32Ex1);
  g_stAcpMgr.astSlots[u32Ex1 - 1u].u32ActiveTurns = 1u;
  ASSERT_EQ(DM_OK, acq_one(932, 9502, 5u, NULL, pcCwd, &u32Ex2));
  wait_slot_ready(u32Ex2);
  g_stAcpMgr.astSlots[u32Ex2 - 1u].u32ActiveTurns = 1u;
  ASSERT_EQ(DM_OK, acq_one(933, 9503, 5u, NULL, pcCwd, &u32Ex3));
  wait_slot_ready(u32Ex3);
  g_stAcpMgr.astSlots[u32Ex3 - 1u].u32ActiveTurns = 1u;
  ASSERT_EQ(count_live_procs(0, DM_FALSE), 3u);
  ASSERT_EQ(count_live_procs(0, DM_TRUE), 0u);

  ASSERT_EQ(DM_OK, acq_one(934, 9504, 5u, NULL, pcCwd, &u32Ex4));
  wait_slot_ready(u32Ex4);
  ASSERT_EQ(count_live_procs(0, DM_FALSE), 3u);

  g_stAcpMgr.astSlots[u32Ex1 - 1u].u32ActiveTurns = 0u;
  g_stAcpMgr.astSlots[u32Ex2 - 1u].u32ActiveTurns = 0u;
  g_stAcpMgr.astSlots[u32Ex3 - 1u].u32ActiveTurns = 0u;
  printf(
      "  [PASS] TC-644-11 max_live_procs hard cap (Level 1 reclaim + Level 2 cross-pool absorb)\n");
  return 0;
}

int main(int argc, char **argv)
{
  char acDir[256];
  char acBinDir[320];
  char acLogPath[320];
  size_t uExeCap = sizeof(g_acSelfExe);
  path_env_st stPath;
  int iRc = 0;

  if ((argc >= 2) && (0 == strcmp(argv[1], "--mock-bf644")))
  {
    return run_mock_bf644_server(argc, argv);
  }
  memset(g_acSelfExe, 0, sizeof(g_acSelfExe));
  if (DM_OK != dm_exepath(g_acSelfExe, &uExeCap))
  {
    (void)snprintf(g_acSelfExe, sizeof(g_acSelfExe), "%s", (argc > 0) ? argv[0] : "");
  }

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  dm_set_init_phase(DM_TRUE);

  ASSERT_EQ(DM_OK, bf_test_db_fixture_make_dir("bf644_shard", acDir, sizeof(acDir)));
  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/bin", acDir);
  (void)snprintf(acLogPath, sizeof(acLogPath), "%s/wire.log", acDir);
  (void)dm_fs_mkdir_p(acBinDir, 0755);
  ASSERT_EQ(DM_OK, install_mock_bin(acBinDir, "agy", acLogPath));
  setup_path(acBinDir, &stPath);

  ASSERT_EQ(DM_OK, bf_svc_push_init(NULL));
  ASSERT_EQ(DM_OK, bf_svc_sched_init(DM_TRUE, 1u));
  ASSERT_EQ(DM_OK, bf_svc_sec_init(NULL));
  ASSERT_EQ(DM_OK, bf_svc_proc_init(NULL));
  dm_set_init_phase(DM_FALSE);

  iRc |= tc_644_01_hybrid_pool_routing(acDir, acDir);
  iRc |= tc_644_02_lossless_migration(acDir, acDir, acLogPath);
  iRc |= tc_644_03_hysteresis_5_2(acDir, acDir);
  iRc |= tc_644_04_least_loaded_and_idle_lru(acDir, acDir);
  iRc |= tc_644_05_primary_pin_and_excl_sweep(acDir, acDir);
  iRc |= tc_644_06_lru_proc_hold_refcount(acDir, acDir);
  iRc |= tc_644_07_shared_proc_collective_stall(acDir, acDir);
  iRc |= tc_644_08_soft_cap_7_boundary(acDir, acDir);
  iRc |= tc_644_09_scale_down_draining_and_recover(acDir, acDir, acLogPath);
  iRc |= tc_644_10_idle_1200s_and_global_primary(acDir, acDir);
  iRc |= tc_644_11_max_live_procs_hard_cap(acDir, acDir);

  bf_api_acp_fini();
  pump_ms(80u);
  bf_svc_proc_fini();
  pump_ms(50u);
  bf_svc_sec_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  pump_ms(40u);
  (void)dm_loop_close(dm_default_loop());

  teardown_path(&stPath);
  (void)dm_fs_rm_rf(acDir);
  if (0 == iRc)
  {
    ASSERT_EQ(dm_mem_leaked_bytes(), 0);
    printf("ALL test_bf644_hybrid_pool_and_migrate PASSED (0B leaked)\n");
  }
  return iRc;
}
