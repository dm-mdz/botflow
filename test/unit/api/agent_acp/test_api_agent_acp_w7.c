/**
 ******************************************************************************
 * @file    test_api_agent_acp_w7.c
 * @brief   W7 BF-575 核心引擎专项 L1 单元测试全集（覆盖 TC-W7-575-L1-01..07,
 *          09..13, 15..18, 20 C 侧全部验收判据与 0 字节泄漏）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>

#include "api/agent_acp/bf_api_acp.h"
#include "common/bf_common_util.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* ========================================================================== */
/* 自举 Mock ACP 服务端（--mock-w7）                                           */
/* ========================================================================== */

static int run_mock_w7_server(int argc, char **argv)
{
  const char *pcTag = "w7";
  bool_t bFailLoad = DM_FALSE;
  bool_t bFailNew = DM_FALSE;
  const char *pcTokLogPath = NULL;
  char acLine[16384];
  uint32 u32Seq = 0u;
  int i = 0;

  for (i = 2; i < argc; i++)
  {
    if (0 == strncmp(argv[i], "--tag=", 6u))
    {
      pcTag = argv[i] + 6u;
    }
    else if (0 == strcmp(argv[i], "--fail-load"))
    {
      bFailLoad = DM_TRUE;
    }
    else if (0 == strcmp(argv[i], "--fail-new"))
    {
      bFailNew = DM_TRUE;
    }
    else if (0 == strncmp(argv[i], "--tok-log=", 10u))
    {
      pcTokLogPath = argv[i] + 10u;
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
      if (NULL != pcTokLogPath)
      {
        const char *pcAuth = dm_json_str(pstR, "/params/mcpServers/0/headers/0/value", "");
        FILE *pf = fopen(pcTokLogPath, "a");
        if (NULL != pf)
        {
          fprintf(pf, "new:%s\n", pcAuth);
          fclose(pf);
        }
      }
      if (DM_TRUE == bFailNew)
      {
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"error\":{\"code\":-32000,\"message\":\"mock "
               "session/new fail\"}}\n",
               (unsigned long long)u64Id);
      }
      else
      {
        u32Seq++;
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"%s_sid_%u\"}}\n",
               (unsigned long long)u64Id, pcTag, (unsigned)u32Seq);
      }
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "session/load"))
    {
      const char *pcSid = dm_json_str(pstR, "/params/sessionId", "loaded_sid");
      if (NULL != pcTokLogPath)
      {
        const char *pcAuth = dm_json_str(pstR, "/params/mcpServers/0/headers/0/value", "");
        FILE *pf = fopen(pcTokLogPath, "a");
        if (NULL != pf)
        {
          fprintf(pf, "load:%s:%s\n", pcSid, pcAuth);
          fclose(pf);
        }
      }
      if (DM_TRUE == bFailLoad)
      {
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"error\":{\"code\":-32001,\"message\":\"mock "
               "session/load fail\"}}\n",
               (unsigned long long)u64Id);
      }
      else
      {
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"%s\"}}\n",
               (unsigned long long)u64Id, pcSid);
      }
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "session/close"))
    {
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{}}\n", (unsigned long long)u64Id);
      fflush(stdout);
    }
    dm_json_doc_free(pstDoc);
  }
  return 0;
}

/* ========================================================================== */
/* 测试公共辅助                                                                */
/* ========================================================================== */

static char g_acSelfExe[512];

static void run_loop_ms(uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
}

static void w7_tmpdir(char *pcBuf, size_t uCap)
{
  size_t uEnvCap = uCap;
  pcBuf[0] = '\0';
  if ((0 != dm_os_tmpdir(pcBuf, &uEnvCap)) || ('\0' == pcBuf[0]))
  {
    (void)snprintf(pcBuf, uCap, ".");
  }
  {
    size_t uLen = strlen(pcBuf);
    while ((uLen > 1u) && (('/' == pcBuf[uLen - 1u]) || ('\\' == pcBuf[uLen - 1u])) &&
           !((3u == uLen) && (':' == pcBuf[1])))
    {
      pcBuf[--uLen] = '\0';
    }
  }
}

typedef struct w7_path_env
{
  char *pcOldPath;
  bool_t bHadOldPath;
} w7_path_env_st;

static int w7_install_mock(const char *pcBinDir, const char *pcName, const char *pcExtraArgs)
{
  char acPath[768];
  char acScript[2048];
#ifdef _WIN32
  (void)snprintf(acPath, sizeof(acPath), "%s/%s.cmd", pcBinDir, pcName);
  (void)snprintf(acScript, sizeof(acScript), "@echo off\r\n\"%s\" --mock-w7 %s %%*\r\n",
                 g_acSelfExe, (NULL != pcExtraArgs) ? pcExtraArgs : "");
#else
  (void)snprintf(acPath, sizeof(acPath), "%s/%s", pcBinDir, pcName);
  (void)snprintf(acScript, sizeof(acScript), "#!/bin/sh\nexec \"%s\" --mock-w7 %s \"$@\"\n",
                 g_acSelfExe, (NULL != pcExtraArgs) ? pcExtraArgs : "");
#endif
  return dm_fs_write_atomic(acPath, acScript, strlen(acScript), 0755);
}

static void w7_setup_path(const char *pcBinDir, w7_path_env_st *pstEnv)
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

static void w7_teardown_path(w7_path_env_st *pstEnv)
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

typedef struct w7_rec
{
  uint32 u32ReadyOk;
  uint32 u32ReadyErr;
  uint32 u32LastSlot;
  char acLastSid[128];
} w7_rec_st;

static void on_w7_ready(dm_in uint32 u32SlotID, dm_in int iRc, dm_in const bf_acp_caps_st *pstCaps,
                        dm_in const char *pcNativeSessID, dm_io void *pvUser)
{
  w7_rec_st *pstR = (w7_rec_st *)pvUser;
  (void)pstCaps;
  if (NULL == pstR)
  {
    return;
  }
  if (DM_OK == iRc)
  {
    pstR->u32ReadyOk++;
    pstR->u32LastSlot = u32SlotID;
    bf_str_copy(pstR->acLastSid, sizeof(pstR->acLastSid),
                (NULL != pcNativeSessID) ? pcNativeSessID : "");
  }
  else
  {
    pstR->u32ReadyErr++;
  }
}

static uint16 on_w7_mcp_port(dm_io void *pvUser)
{
  (void)pvUser;
  return 18499u;
}

static uint32 count_live_procs_by_vendor(const char *pcVendor)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    const bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    if ((DM_TRUE == pstP->bUsed) && (BF_ACP_ST_STOPPING != pstP->eState) &&
        (BF_ACP_ST_GONE != pstP->eState) && (0 == strcmp(pstP->acVendor, pcVendor)))
    {
      u32Cnt++;
    }
  }
  return u32Cnt;
}

static bool_t trace_contains(const char *pcNeedle1, const char *pcNeedle2)
{
  bf_acp_trace_item_st astT[BF_ACP_TRACE_RING_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  if (DM_OK != bf_acp_trace_list(0, astT, BF_ACP_TRACE_RING_MAX, &u32Cnt))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((NULL != strstr(astT[u32I].acFrame, pcNeedle1)) &&
        ((NULL == pcNeedle2) || (NULL != strstr(astT[u32I].acFrame, pcNeedle2))))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int wait_ready_count(const w7_rec_st *pstR, uint32 u32Want)
{
  int iW = 0;
  for (iW = 0; (iW < 100) && (pstR->u32ReadyOk < u32Want); iW++)
  {
    run_loop_ms(25u);
  }
  return (pstR->u32ReadyOk >= u32Want) ? 0 : 1;
}

/* ========================================================================== */
/* TC-W7-575-L1-01 / 02 / 03 / 05 / 06 / 07 / 09: 进程保活、双级 LRU 与按需表   */
/* ========================================================================== */

static int test_w7_part_a_residency_lru_and_sweep(void)
{
  char acTmp[256];
  char acDir[512];
  char acBin[640];
  char acDb[640];
  w7_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_svc_sec_hooks_st stSecHooks;
  bf_api_acp_hooks_st stHooks;
  bf_acp_pool_cfg_st stCfg;
  bf_acp_spawn_req_st stReq;
  bf_acp_slot_view_st stV1;
  bf_acp_slot_view_st stV2;
  w7_rec_st stRec;
  uint32 u32A1 = 0u;
  uint32 u32A2 = 0u;
  uint32 u32C1 = 0u;
  uint32 u32C2 = 0u;
  uint32 u32G1 = 0u;
  uint32 u32A3 = 0u;
  uint32 u32A4 = 0u;
  uint32 u32A5 = 0u;
  uint32 u32A6 = 0u;
  uint32 u32Swept = 0u;
  uint64 u64Now = 0u;
  char acTokA1[128];
  char acTokG1[128];
  char acTokOvf[128];
  char acSidA1[128];

  w7_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_w7_part_a_%d", acTmp, (int)dm_os_getpid());
  (void)snprintf(acBin, sizeof(acBin), "%s/bin", acDir);
  (void)snprintf(acDb, sizeof(acDb), "%s/w7a.db", acDir);
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acBin, 0755), DM_OK);
  ASSERT_EQ(w7_install_mock(acBin, "agy", "--tag=agy"), DM_OK);
  ASSERT_EQ(w7_install_mock(acBin, "claude-agent-acp", "--tag=claude"), DM_OK);
  ASSERT_EQ(w7_install_mock(acBin, "gemini", "--tag=gemini"), DM_OK);
  w7_setup_path(acBin, &stEnv);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_w7_ready;
  stHooks.pfGetMcpPort = on_w7_mcp_port;
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* TC-W7-575-L1-06: init 后 sweep 定时任务必为 0 */
  ASSERT_EQ(g_stAcpMgr.u32IdleSweepJobID, 0u);

  /* BF-622 F-1a + F-6: 同 Bot 跨窗复用单热槽；不同 Bot 共享同厂商复用进程；空闲回收按 600s/900s
   * 生效 */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcPermMode = "default";
  stReq.pcEnvFp = "fp_a";
  stReq.pcCwd = acDir;
  stReq.i64ProjID = 1;
  stReq.i64BotID = 10;
  stReq.i64ConvID = 100;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32A1), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 1u), 0);
  /* F-6: 存在活跃进程/槽位时空闲扫描定时任务自动启用 */
  ASSERT_TRUE(g_stAcpMgr.u32IdleSweepJobID > 0u);

  /* 同 Bot 10 切到 Conv 200 -> 100% 复用原热槽 u32A1 */
  {
    uint32 u32SameBot = 0u;
    stReq.i64ConvID = 200;
    ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32SameBot), DM_OK);
    ASSERT_EQ(u32SameBot, u32A1);
  }
  /* 不同 Bot 11 -> 同进程内分配第 2 个槽 u32A2 */
  stReq.i64BotID = 11;
  stReq.i64ConvID = 200;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32A2), DM_OK);
  ASSERT_TRUE(u32A2 != u32A1);
  ASSERT_EQ(wait_ready_count(&stRec, 2u), 0);
  /* 切回 Bot 10 Conv 100 热命中原 u32A1 */
  {
    uint32 u32Hit = 0u;
    stReq.i64BotID = 10;
    stReq.i64ConvID = 100;
    ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Hit), DM_OK);
    ASSERT_EQ(u32Hit, u32A1);
  }
  ASSERT_EQ(trace_contains("\"session/close\"", NULL), DM_FALSE);

  stReq.pcVendor = "claude";
  stReq.i64BotID = 20;
  stReq.i64ConvID = 300;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32C1), DM_OK);
  stReq.i64BotID = 21;
  stReq.i64ConvID = 400;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32C2), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 4u), 0);

  ASSERT_EQ(bf_acp_slot_get(u32A1, &stV1), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32C1, &stV2), DM_OK);
  u64Now = (uint64)bf_now_mono_ms();
  g_stAcpMgr.astSlots[u32A1 - 1u].u64LastActiveMonoMs = u64Now;
  g_stAcpMgr.astSlots[u32A2 - 1u].u64LastActiveMonoMs = u64Now;
  g_stAcpMgr.astSlots[u32C1 - 1u].u64LastActiveMonoMs = u64Now;
  g_stAcpMgr.astSlots[u32C2 - 1u].u64LastActiveMonoMs = u64Now;
  g_stAcpMgr.astProcs[stV1.u32ProcID - 1u].u64LastActiveMonoMs = u64Now;
  g_stAcpMgr.astProcs[stV2.u32ProcID - 1u].u64LastActiveMonoMs = u64Now;
  /* F-6: 600s 内不误回收 */
  ASSERT_EQ(bf_acp_pool_sweep_idle(u64Now + 300000ull), 0u);
  ASSERT_EQ(bf_acp_slot_get(u32A1, &stV1), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32A2, &stV2), DM_OK);
  ASSERT_EQ(stV1.eState, BF_ACP_ST_READY);
  ASSERT_EQ(stV2.eState, BF_ACP_ST_READY);
  ASSERT_EQ(trace_contains("\"session/close\"", NULL), DM_FALSE);
  printf("  [PASS] TC-W7-575-L1-01 & L1-05: single-slot per bot + <600s hot retention\n");

  /* TC-W7-575-L1-03: 进程级 LRU 优先于溢出拉新（设 u32MaxSessions=4） */
  ASSERT_EQ(bf_acp_pool_config_get(&stCfg), DM_OK);
  stCfg.u32MaxSessions = 4u;
  stCfg.u32IdleCloseSec = 2u;
  ASSERT_EQ(bf_acp_pool_config_set(&stCfg), DM_OK);

  stReq.pcVendor = "agy";
  stReq.i64BotID = 12;
  stReq.i64ConvID = 103;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32A3), DM_OK);
  stReq.i64BotID = 13;
  stReq.i64ConvID = 104;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32A4), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 6u), 0);
  ASSERT_EQ(count_live_procs_by_vendor("agy"), 1u);

  bf_str_copy(acTokA1, sizeof(acTokA1), g_stAcpMgr.astSlots[u32A1 - 1u].acMcpToken);
  bf_str_copy(acSidA1, sizeof(acSidA1), g_stAcpMgr.astSlots[u32A1 - 1u].acNativeSessID);
  g_stAcpMgr.astSlots[u32A1 - 1u].u64LastActiveMonoMs = 1000ull;
  g_stAcpMgr.astSlots[u32A2 - 1u].u64LastActiveMonoMs = 2000ull;
  g_stAcpMgr.astSlots[u32A3 - 1u].u64LastActiveMonoMs = 3000ull;
  g_stAcpMgr.astSlots[u32A4 - 1u].u64LastActiveMonoMs = 4000ull;

  /* 第 5 个 Bot 命中进程级 LRU，淘汰最老空闲槽 u32A1，不派生第 2 个 OS 进程，且保留 u32A1 令牌 */
  stReq.i64BotID = 14;
  stReq.i64ConvID = 105;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32A5), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 7u), 0);
  ASSERT_EQ(count_live_procs_by_vendor("agy"), 1u);
  ASSERT_EQ(bf_acp_slot_get(u32A1, &stV1), DM_NOT_FOUND);
  ASSERT_EQ(bf_acp_slot_get(u32A5, &stV2), DM_OK);
  ASSERT_EQ(stV2.eState, BF_ACP_ST_READY);
  ASSERT_EQ(gate_token_is_active(acTokA1, 1, 10), DM_TRUE);
  ASSERT_TRUE(0u != g_stAcpMgr.u32IdleSweepJobID);

  /* 将 4 个槽全标忙，第 6 个 Bot 溢出派生第 2 个副进程并保持 sweep 挂载 */
  g_stAcpMgr.astSlots[u32A2 - 1u].u32ActiveTurns = 1u;
  g_stAcpMgr.astSlots[u32A3 - 1u].u32ActiveTurns = 1u;
  g_stAcpMgr.astSlots[u32A4 - 1u].u32ActiveTurns = 1u;
  g_stAcpMgr.astSlots[u32A5 - 1u].u32ActiveTurns = 1u;
  stReq.i64BotID = 15;
  stReq.i64ConvID = 106;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32A6), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 8u), 0);
  ASSERT_EQ(count_live_procs_by_vendor("agy"), 2u);
  ASSERT_TRUE(0u != g_stAcpMgr.u32IdleSweepJobID);
  g_stAcpMgr.astSlots[u32A2 - 1u].u32ActiveTurns = 0u;
  g_stAcpMgr.astSlots[u32A3 - 1u].u32ActiveTurns = 0u;
  g_stAcpMgr.astSlots[u32A4 - 1u].u32ActiveTurns = 0u;
  g_stAcpMgr.astSlots[u32A5 - 1u].u32ActiveTurns = 0u;
  bf_str_copy(acTokOvf, sizeof(acTokOvf), g_stAcpMgr.astSlots[u32A6 - 1u].acMcpToken);
  printf("  [PASS] TC-W7-575-L1-03: proc-level LRU beats overflow spawn\n");

  /* TC-W7-575-L1-02 + L1-06: 拉起 gemini 非复用进程，超时扫除溢出副进程与
   * gemini，主进程存活，令牌保留 */
  stReq.pcVendor = "gemini";
  stReq.i64BotID = 30;
  stReq.i64ConvID = 500;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32G1), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 9u), 0);
  ASSERT_TRUE(0u != g_stAcpMgr.u32IdleSweepJobID);
  bf_str_copy(acTokG1, sizeof(acTokG1), g_stAcpMgr.astSlots[u32G1 - 1u].acMcpToken);

  u64Now = (uint64)bf_now_mono_ms();
  /* 刷新主复用进程内活跃槽位时间戳，避免上面 LRU 用例人工回拨的 2000..4000ms 触发 F-6 600s 槽位回收
   */
  g_stAcpMgr.astSlots[u32A2 - 1u].u64LastActiveMonoMs = u64Now;
  g_stAcpMgr.astSlots[u32A3 - 1u].u64LastActiveMonoMs = u64Now;
  g_stAcpMgr.astSlots[u32A4 - 1u].u64LastActiveMonoMs = u64Now;
  g_stAcpMgr.astSlots[u32A5 - 1u].u64LastActiveMonoMs = u64Now;
  u32Swept = bf_acp_pool_sweep_idle(u64Now + 3000ull);
  /* BF-644 v2.1 §1.3（架构师+总监核准方案A）：全机跨厂商仅留 1 个最低代际共享拼车 primary
   * (agy)，空闲 claude 拼车进程与 agy 溢出片、gemini 独享进程一并优雅回收 -> 3 */
  ASSERT_EQ(u32Swept, 3u);
  run_loop_ms(120u);
  ASSERT_EQ(count_live_procs_by_vendor("agy"), 1u);
  ASSERT_EQ(count_live_procs_by_vendor("gemini"), 0u);
  ASSERT_TRUE(0u != g_stAcpMgr.u32IdleSweepJobID);
  ASSERT_EQ(gate_token_is_active(acTokOvf, 1, 15), DM_TRUE);
  ASSERT_EQ(gate_token_is_active(acTokG1, 1, 30), DM_TRUE);
  printf("  [PASS] TC-W7-575-L1-02 & L1-06: overflow+dedicated sweep, on-demand timer sync\n");

  /* TC-W7-575-L1-09: 主进程崩溃时溢出副进程自动晋升为主进程 */
  g_stAcpMgr.astSlots[u32A2 - 1u].u32ActiveTurns = 1u;
  g_stAcpMgr.astSlots[u32A3 - 1u].u32ActiveTurns = 1u;
  g_stAcpMgr.astSlots[u32A4 - 1u].u32ActiveTurns = 1u;
  g_stAcpMgr.astSlots[u32A5 - 1u].u32ActiveTurns = 1u;
  stReq.pcVendor = "agy";
  stReq.i64BotID = 16;
  stReq.i64ConvID = 107;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32A6), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 10u), 0);
  ASSERT_TRUE(0u != g_stAcpMgr.u32IdleSweepJobID);
  {
    bf_acp_slot_view_st stVP1;
    bf_acp_slot_view_st stVP2;
    bf_acp_proc_st *pstP1 = NULL;
    bf_acp_proc_st *pstP2 = NULL;
    ASSERT_EQ(bf_acp_slot_get(u32A2, &stVP1), DM_OK);
    ASSERT_EQ(bf_acp_slot_get(u32A6, &stVP2), DM_OK);
    ASSERT_TRUE(stVP1.u32ProcID != stVP2.u32ProcID);
    pstP1 = bf_acp__proc_by_id(stVP1.u32ProcID);
    pstP2 = bf_acp__proc_by_id(stVP2.u32ProcID);
    ASSERT_EQ(bf_acp__proc_is_primary(pstP1), DM_TRUE);
    ASSERT_EQ(bf_acp__proc_is_primary(pstP2), DM_FALSE);
    ASSERT_EQ(proc_kill(pstP1->hProc), DM_OK);
    run_loop_ms(120u);
    ASSERT_EQ(bf_acp__proc_is_primary(pstP2), DM_TRUE);
    ASSERT_TRUE(0u != g_stAcpMgr.u32IdleSweepJobID);
  }
  printf("  [PASS] TC-W7-575-L1-09: secondary auto-promotion on primary crash\n");

  /* TC-W7-575-L1-07: bf_acp_stop_slot 保护主进程不被最后 1 槽带死；env 变更才排空停主进程 */
  {
    bf_acp_slot_view_st stVS;
    bf_acp_proc_st *pstP = NULL;
    char acTokSole[128];
    ASSERT_EQ(bf_acp_slot_get(u32A6, &stVS), DM_OK);
    pstP = bf_acp__proc_by_id(stVS.u32ProcID);
    ASSERT_EQ(pstP->u32AttachedSlots, 1u);
    bf_str_copy(acTokSole, sizeof(acTokSole), g_stAcpMgr.astSlots[u32A6 - 1u].acMcpToken);
    ASSERT_EQ(bf_acp_stop_slot(u32A6), DM_OK);
    ASSERT_EQ(bf_acp_slot_get(u32A6, &stVS), DM_NOT_FOUND);
    ASSERT_EQ(pstP->bUsed, DM_TRUE);
    ASSERT_EQ(pstP->eState, BF_ACP_ST_READY);
    ASSERT_EQ(pstP->u32AttachedSlots, 0u);
    ASSERT_EQ(gate_token_is_active(acTokSole, 1, 16), DM_FALSE);

    /* 再挂新槽后调 env_changed 排空主进程，进程优雅停而新会话令牌保留 */
    stReq.i64ConvID = 108;
    ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32A6), DM_OK);
    ASSERT_EQ(wait_ready_count(&stRec, 11u), 0);
    bf_str_copy(acTokSole, sizeof(acTokSole), g_stAcpMgr.astSlots[u32A6 - 1u].acMcpToken);
    ASSERT_EQ(bf_acp_pool_on_env_changed("agy", "fp_b"), DM_OK);
    run_loop_ms(120u);
    ASSERT_EQ(count_live_procs_by_vendor("agy"), 0u);
    ASSERT_EQ(gate_token_is_active(acTokSole, 1, 16), DM_TRUE);
  }
  printf("  [PASS] TC-W7-575-L1-07: stop_slot primary protection vs env_changed drain\n");

  (void)acSidA1;
  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_svc_push_fini();
  bf_svc_proc_fini();
  bf_svc_sched_fini();
  bf_svc_sec_fini();
  dm_db_close();
  w7_teardown_path(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

/* ========================================================================== */
/* TC-W7-575-L1-04 & L1-10: 256 槽全池 LRU / FULL / pool.list 896KiB 护栏      */
/* ========================================================================== */

typedef struct rpc_cap
{
  int iRc;
  char *pcJson;
  size_t uLen;
} rpc_cap_st;

static void on_rpc_cap(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                       dm_io void *pvUser)
{
  rpc_cap_st *pstC = (rpc_cap_st *)pvUser;
  pstC->iRc = iRc;
  pstC->uLen = uRespLen;
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    pstC->pcJson = (char *)dm_malloc_tag(uRespLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pstC->pcJson)
    {
      memcpy(pstC->pcJson, pcRespJson, uRespLen);
      pstC->pcJson[uRespLen] = '\0';
    }
  }
}

static int test_w7_256_slots_lru_and_pool_list_guard(void)
{
  char acTmp[256];
  char acDir[512];
  char acBin[640];
  char acDb[640];
  w7_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_svc_sec_hooks_st stSecHooks;
  bf_api_acp_hooks_st stHooks;
  bf_acp_spawn_req_st stReq;
  w7_rec_st stRec;
  uint32 u32I = 0u;
  uint32 u32Acquired = 0u;
  char acTok17[128];
  rpc_cap_st stCap;
  dm_json_doc_t *pstDoc = NULL;

  w7_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_w7_256_%d", acTmp, (int)dm_os_getpid());
  (void)snprintf(acBin, sizeof(acBin), "%s/bin", acDir);
  (void)snprintf(acDb, sizeof(acDb), "%s/w7_256.db", acDir);
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acBin, 0755), DM_OK);
  ASSERT_EQ(w7_install_mock(acBin, "agy", "--tag=agy256"), DM_OK);
  w7_setup_path(acBin, &stEnv);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_w7_ready;
  stHooks.pfGetMcpPort = on_w7_mcp_port;
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 先拉起 1 个真实 agy 主进程（槽 1） */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcPermMode = "default";
  stReq.pcEnvFp = "fp_256";
  stReq.pcCwd = acDir;
  stReq.i64ProjID = 1;
  stReq.i64BotID = 1;
  stReq.i64ConvID = 1;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Acquired), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 1u), 0);

  /* 预填满全部 256 个槽位（带 510B 长 cwd 以同时测试 L1-10 与 L1-04） */
  ASSERT_EQ(gate_token_issue(1, 17, acTok17, sizeof(acTok17)), DM_OK);
  for (u32I = 1u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    memset(pstS, 0, sizeof(*pstS));
    pstS->bUsed = DM_TRUE;
    pstS->u32SlotID = u32I + 1u;
    pstS->u32Gen = u32I + 10u;
    pstS->u32ProcID = g_stAcpMgr.astSlots[0].u32ProcID;
    pstS->u32ProcGen = g_stAcpMgr.astSlots[0].u32ProcGen;
    pstS->eState = BF_ACP_ST_READY;
    pstS->i64ProjID = 1;
    pstS->i64BotID = (int64)(u32I + 1u);
    pstS->i64ConvID = (int64)(u32I + 1000u);
    pstS->u32ActiveTurns = 1u;
    pstS->u64LastActiveMonoMs = 50000ull + (uint64)u32I;
    bf_str_copy(pstS->acVendor, sizeof(pstS->acVendor), "agy");
    memset(pstS->acCwd, 'x', 500u);
    pstS->acCwd[0] = '/';
    pstS->acCwd[500] = '\0';
  }
  /* 槽 #17（下标 16）设为空闲且最老 */
  g_stAcpMgr.astSlots[0].u32ActiveTurns = 1u;
  g_stAcpMgr.astSlots[16].u32ActiveTurns = 0u;
  g_stAcpMgr.astSlots[16].u64LastActiveMonoMs = 100ull;
  bf_str_copy(g_stAcpMgr.astSlots[16].acNativeSessID,
              sizeof(g_stAcpMgr.astSlots[16].acNativeSessID), "sid_slot_17");
  bf_str_copy(g_stAcpMgr.astSlots[16].acMcpToken, sizeof(g_stAcpMgr.astSlots[16].acMcpToken),
              acTok17);
  bf_acp__sess_token_upsert(1, 17, 1016, "sid_slot_17", acTok17);

  /* TC-W7-575-L1-10 (正常): pool.list 256 槽常规 500B cwd 必 < 1MB 且 truncated=false */
  memset(&stCap, 0, sizeof(stCap));
  ASSERT_EQ(bf_acp_rpc_dispatch(0u, 0u, BF_RPC_AGENT_POOL_LIST, "{}", 2u, on_rpc_cap, &stCap, NULL),
            DM_OK);
  ASSERT_EQ(stCap.iRc, DM_OK);
  ASSERT_TRUE(NULL != stCap.pcJson);
  ASSERT_TRUE(stCap.uLen < 1048576u);
  pstDoc = dm_json_read(stCap.pcJson, stCap.uLen, 1048576u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  ASSERT_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/total_slots", 0), 256);
  ASSERT_EQ(dm_json_bool(dm_json_doc_root(pstDoc), "/truncated", DM_TRUE), DM_FALSE);
  dm_json_doc_free(pstDoc);
  dm_free_tag(stCap.pcJson);

  /* TC-W7-575-L1-10 (超 896KiB 预算触发截断护栏): JSON 转义膨胀触发 truncated=true 且严格 < 1MB */
  for (u32I = 1u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    memset(g_stAcpMgr.astSlots[u32I].acCwd, 0x01, 510u);
    g_stAcpMgr.astSlots[u32I].acCwd[510] = '\0';
    memset(g_stAcpMgr.astSlots[u32I].acModel, 0x01, 126u);
    g_stAcpMgr.astSlots[u32I].acModel[126] = '\0';
  }
  memset(&stCap, 0, sizeof(stCap));
  ASSERT_EQ(bf_acp_rpc_dispatch(0u, 0u, BF_RPC_AGENT_POOL_LIST, "{}", 2u, on_rpc_cap, &stCap, NULL),
            DM_OK);
  ASSERT_EQ(stCap.iRc, DM_OK);
  ASSERT_TRUE(NULL != stCap.pcJson);
  ASSERT_TRUE(stCap.uLen < 1048576u);
  pstDoc = dm_json_read(stCap.pcJson, stCap.uLen, 1048576u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  ASSERT_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/total_slots", 0), 256);
  ASSERT_EQ(dm_json_bool(dm_json_doc_root(pstDoc), "/truncated", DM_FALSE), DM_TRUE);
  dm_json_doc_free(pstDoc);
  dm_free_tag(stCap.pcJson);
  for (u32I = 1u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_str_copy(g_stAcpMgr.astSlots[u32I].acCwd, sizeof(g_stAcpMgr.astSlots[u32I].acCwd), acDir);
    g_stAcpMgr.astSlots[u32I].acModel[0] = '\0';
  }

  /* TC-W7-575-L1-04 场景1: 全池 256 槽满时 LRU 精准淘汰 #17 并复用槽位 17，保留 #17 令牌 */
  stReq.i64BotID = 900;
  stReq.i64ConvID = 9000;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Acquired), DM_OK);
  ASSERT_EQ(u32Acquired, 17u);
  ASSERT_EQ(gate_token_is_active(acTok17, 1, 17), DM_TRUE);
  ASSERT_EQ(wait_ready_count(&stRec, 2u), 0);

  /* TC-W7-575-L1-04 场景2: 256 槽全活跃时返回 BF_PROC_E_FULL */
  g_stAcpMgr.astSlots[16].u32ActiveTurns = 1u;
  stReq.i64BotID = 901;
  stReq.i64ConvID = 9001;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Acquired), BF_PROC_E_FULL);

  /* 场景3: 强杀承载 256 槽的主进程 -> 堆分配 pastSnap 0 栈溢、0 泄漏 */
  ASSERT_EQ(proc_kill(g_stAcpMgr.astProcs[0].hProc), DM_OK);
  run_loop_ms(120u);
  printf("  [PASS] TC-W7-575-L1-04 & L1-10: 256-slot pool LRU, FULL & pool.list guard\n");

  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_svc_push_fini();
  bf_svc_proc_fini();
  bf_svc_sched_fini();
  bf_svc_sec_fini();
  dm_db_close();
  w7_teardown_path(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

/* ========================================================================== */
/* TC-W7-575-L1-11 / 12 / 13: extraDirs 子集 + acReq* 解耦 + cwd 归一化        */
/* ========================================================================== */

static int test_w7_part_b_slot_matching(void)
{
  char acTmp[256];
  char acDir[512];
  char acBin[640];
  char acDb[640];
  char acCwd[640];
  char acCwdSlash[640];
  char acCwdOther[640];
  char acAttachSub[640];
  char acFilesSub[640];
  char acTraversal[640];
  char aacExt[12][256];
  const char *apcExt12[12];
  w7_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_api_acp_hooks_st stHooks;
  bf_acp_spawn_req_st stReq;
  bf_acp_update_ev_st stEv;
  bf_acp_turn_runner_st stRun;
  w7_rec_st stRec;
  uint32 u32S1 = 0u;
  uint32 u32Hit = 0u;
  uint32 u32I = 0u;
  bool_t bFoundAttach = DM_FALSE;
  bool_t bFoundFiles = DM_FALSE;

  w7_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_w7_part_b_%d", acTmp, (int)dm_os_getpid());
  (void)snprintf(acBin, sizeof(acBin), "%s/bin", acDir);
  (void)snprintf(acDb, sizeof(acDb), "%s/w7b.db", acDir);
  (void)snprintf(acCwd, sizeof(acCwd), "%s/proj_w7", acDir);
  (void)snprintf(acCwdSlash, sizeof(acCwdSlash), "%s/proj_w7/", acDir);
  (void)snprintf(acCwdOther, sizeof(acCwdOther), "%s/proj_w7_other", acDir);
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acBin, 0755), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acCwd, 0755), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acCwdOther, 0755), DM_OK);
  ASSERT_EQ(w7_install_mock(acBin, "agy", "--tag=agyb"), DM_OK);
  w7_setup_path(acBin, &stEnv);

  /* 纯字符跨平台路径边界（含 Windows 盘符根与 .. 穿越） */
  ASSERT_EQ(bf_acp__path_has_dotdot_segment("/data/attachments/../secret"), DM_TRUE);
  ASSERT_EQ(bf_acp__path_has_dotdot_segment("..\\secret"), DM_TRUE);
  ASSERT_EQ(bf_acp__path_has_dotdot_segment("/data/files/foo..bar"), DM_FALSE);
  ASSERT_EQ(bf_acp__path_is_same_or_under("/data/files", "/data/files/blobs/ab"), DM_TRUE);
  ASSERT_EQ(bf_acp__path_is_same_or_under("/data/files", "/data/files2"), DM_FALSE);
  ASSERT_EQ(bf_acp__path_is_same_or_under("/data/attachments", "/data/attachments/../secret"),
            DM_FALSE);
  ASSERT_EQ(bf_acp__path_is_same_or_under("C:/", "C:\\proj\\sub"), DM_TRUE);
  ASSERT_EQ(bf_acp__cwd_matches("C:\\proj\\", "C:/proj"), DM_TRUE);
  ASSERT_EQ(bf_acp__cwd_matches("C:\\", "C:/"), DM_TRUE);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_w7_ready;
  stHooks.pfGetMcpPort = on_w7_mcp_port;
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* TC-W7-575-L1-11: 带 12 个外部目录建槽，2 个托管根目录先占位绝不被挤掉 */
  for (u32I = 0u; u32I < 12u; u32I++)
  {
    (void)snprintf(aacExt[u32I], sizeof(aacExt[0]), "/tmp/w7_ext_%u", (unsigned)u32I);
    apcExt12[u32I] = aacExt[u32I];
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcPermMode = "default";
  stReq.pcModel = "gemini-4-neon-high";
  stReq.pcEffort = "high";
  stReq.pcEnvFp = "fp_b";
  stReq.pcCwd = acCwdSlash;
  stReq.ppcExtraDirs = apcExt12;
  stReq.u32ExtraDirCount = 12u;
  stReq.i64ProjID = 1;
  stReq.i64BotID = 50;
  stReq.i64ConvID = 500;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32S1), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 1u), 0);

  for (u32I = 0u; u32I < g_stAcpMgr.astSlots[u32S1 - 1u].u32ExtraDirCount; u32I++)
  {
    if (NULL != strstr(g_stAcpMgr.astSlots[u32S1 - 1u].aacExtraDirs[u32I], "/attachments"))
    {
      bFoundAttach = DM_TRUE;
    }
    if (NULL != strstr(g_stAcpMgr.astSlots[u32S1 - 1u].aacExtraDirs[u32I], "/files"))
    {
      bFoundFiles = DM_TRUE;
    }
  }
  ASSERT_EQ(bFoundAttach, DM_TRUE);
  ASSERT_EQ(bFoundFiles, DM_TRUE);

  /* 无附件、托管根子目录、cwd 子目录均 100% 复用原槽 */
  stReq.ppcExtraDirs = NULL;
  stReq.u32ExtraDirCount = 0u;
  stReq.pcCwd = acCwd; /* TC-W7-575-L1-13: 尾斜杠归一化复用 */
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Hit), DM_OK);
  ASSERT_EQ(u32Hit, u32S1);

  (void)snprintf(acAttachSub, sizeof(acAttachSub), "%s/attachments/sub", acDir);
  (void)snprintf(acFilesSub, sizeof(acFilesSub), "%s/files/blobs/ab", acDir);
  {
    const char *apcSub[2];
    apcSub[0] = acAttachSub;
    apcSub[1] = acFilesSub;
    stReq.ppcExtraDirs = apcSub;
    stReq.u32ExtraDirCount = 2u;
    ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Hit), DM_OK);
    ASSERT_EQ(u32Hit, u32S1);
  }
  /* 前缀伪路径 /tmp/w7_ext_02、.. 穿越路径与外部新目录拒绝复用 */
  (void)snprintf(acTraversal, sizeof(acTraversal), "%s/attachments/../secret", acDir);
  {
    const char *pcFake = "/tmp/w7_ext_02";
    const char *pcTrav = acTraversal;
    const char *pcNewExt = "/tmp/w7_brand_new_ext";
    bf_acp_cmd_req_st stCR;
    bf_acp_cmd_spec_st stCS;
    char acLFp[65];
    memset(&stCR, 0, sizeof(stCR));
    stCR.pcVendor = "agy";
    stCR.pcPermMode = "default";
    stCR.pcModel = "gemini-4-neon-high";
    ASSERT_EQ(bf_acp_build_cmd(&stCR, &stCS), DM_OK);
    bf_str_copy(acLFp, sizeof(acLFp), g_stAcpMgr.astSlots[u32S1 - 1u].acLaunchFp);

    stReq.ppcExtraDirs = &pcFake;
    stReq.u32ExtraDirCount = 1u;
    ASSERT_EQ(bf_acp__slot_matches_key(&g_stAcpMgr.astSlots[u32S1 - 1u], &stCS, &stReq, acLFp),
              DM_FALSE);
    stReq.ppcExtraDirs = &pcTrav;
    ASSERT_EQ(bf_acp__slot_matches_key(&g_stAcpMgr.astSlots[u32S1 - 1u], &stCS, &stReq, acLFp),
              DM_FALSE);
    stReq.ppcExtraDirs = &pcNewExt;
    ASSERT_EQ(bf_acp__slot_matches_key(&g_stAcpMgr.astSlots[u32S1 - 1u], &stCS, &stReq, acLFp),
              DM_FALSE);
  }
  /* bf_acp__has_live_conv_slot 满 12 目录无栈溢 */
  memset(&stRun, 0, sizeof(stRun));
  stRun.i64ProjID = 1;
  stRun.i64BotID = 50;
  stRun.i64ConvID = 500;
  bf_str_copy(stRun.acVendor, sizeof(stRun.acVendor), "agy");
  bf_str_copy(stRun.acPermMode, sizeof(stRun.acPermMode), "default");
  bf_str_copy(stRun.acModel, sizeof(stRun.acModel), "gemini-4-neon-high");
  bf_str_copy(stRun.acEffort, sizeof(stRun.acEffort), "high");
  bf_str_copy(stRun.acCwd, sizeof(stRun.acCwd), acCwd);
  (void)bf_acp__has_live_bot_slot(&stRun);
  printf("  [PASS] TC-W7-575-L1-11: managed roots priority, subset match & dotdot block\n");

  /* TC-W7-575-L1-12: acReq* 与 CLI 运行时回推隔离 */
  {
    const char *pcModeEv =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"update\":{"
        "\"sessionUpdate\":\"current_mode_update\",\"currentModeId\":\"acceptEdits\"}}}";
    const char *pcCfgEv =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"update\":{"
        "\"sessionUpdate\":\"config_option_update\",\"model\":\"Gemini 4 Neon (High)\","
        "\"effort\":\"HIGH\"}}}";
    ASSERT_EQ(bf_acp_decode_update_line(u32S1, pcModeEv, strlen(pcModeEv), &stEv), DM_OK);
    ASSERT_EQ(bf_acp_decode_update_line(u32S1, pcCfgEv, strlen(pcCfgEv), &stEv), DM_OK);
    ASSERT_STR_EQ(g_stAcpMgr.astSlots[u32S1 - 1u].acReqModel, "gemini-4-neon-high");
    ASSERT_STR_EQ(g_stAcpMgr.astSlots[u32S1 - 1u].acModel, "Gemini 4 Neon (High)");

    /* 原请求值复用 */
    stReq.ppcExtraDirs = NULL;
    stReq.u32ExtraDirCount = 0u;
    stReq.pcPermMode = "default";
    stReq.pcModel = "gemini-4-neon-high";
    stReq.pcEffort = "high";
    ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Hit), DM_OK);
    ASSERT_EQ(u32Hit, u32S1);

    /* CLI 回推值同样复用 */
    stReq.pcModel = "Gemini 4 Neon (High)";
    stReq.pcEffort = "HIGH";
    ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Hit), DM_OK);
    ASSERT_EQ(u32Hit, u32S1);

    /* 真正切换新模型精确拆槽 */
    stReq.pcModel = "claude-opus-4-6";
    ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Hit), DM_OK);
    ASSERT_TRUE(u32Hit != u32S1);
    ASSERT_EQ(wait_ready_count(&stRec, 2u), 0);

    /* TC-W7-575-L1-13: 真正切换目录拆槽 */
    stReq.pcModel = "gemini-4-neon-high";
    stReq.pcEffort = "high";
    stReq.pcCwd = acCwdOther;
    ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Hit), DM_OK);
    ASSERT_TRUE(u32Hit != u32S1);
    ASSERT_EQ(wait_ready_count(&stRec, 3u), 0);
  }
  printf("  [PASS] TC-W7-575-L1-12 & L1-13: acReq* isolation & acCwd normalization\n");

  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_biz_tool_fini();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  bf_svc_sched_fini();
  bf_svc_sec_fini();
  dm_db_close();
  w7_teardown_path(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

/* ========================================================================== */
/* TC-W7-575-L1-15 / 16 / 17: 独立令牌表复用、孤立清理、6 条显式吊销与 512 LRU */
/* ========================================================================== */

static int test_w7_session_tokens_lifecycle(void)
{
  char acTmp[256];
  char acDir[512];
  char acBin[640];
  char acDb[640];
  char acTokLog[640];
  char acMockArgs[768];
  w7_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_svc_sec_hooks_st stSecHooks;
  bf_api_acp_hooks_st stHooks;
  bf_acp_spawn_req_st stReq;
  w7_rec_st stRec;
  uint32 u32S1 = 0u;
  uint32 u32S2 = 0u;
  char acT1[128];
  char acSid1[128];
  char *pcLogRaw = NULL;
  size_t uLogLen = 0u;
  char acExpectLoad[320];

  w7_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_w7_tok_%d", acTmp, (int)dm_os_getpid());
  (void)snprintf(acBin, sizeof(acBin), "%s/bin", acDir);
  (void)snprintf(acDb, sizeof(acDb), "%s/w7_tok.db", acDir);
  (void)snprintf(acTokLog, sizeof(acTokLog), "%s/tok.log", acDir);
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acBin, 0755), DM_OK);
  (void)snprintf(acMockArgs, sizeof(acMockArgs), "--tag=agyt --tok-log=%s", acTokLog);
  ASSERT_EQ(w7_install_mock(acBin, "agy", acMockArgs), DM_OK);
  (void)snprintf(acMockArgs, sizeof(acMockArgs), "--tag=cfail --fail-new --tok-log=%s", acTokLog);
  ASSERT_EQ(w7_install_mock(acBin, "claude-agent-acp", acMockArgs), DM_OK);
  w7_setup_path(acBin, &stEnv);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_w7_ready;
  stHooks.pfGetMcpPort = on_w7_mcp_port;
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* TC-W7-575-L1-15: 建槽 S1 -> 获 sid_1 + T1 -> LRU 淘汰 S1 -> session/load 传字节一致 T1 */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcPermMode = "default";
  stReq.pcEnvFp = "fp_tok";
  stReq.pcCwd = acDir;
  stReq.i64ProjID = 1;
  stReq.i64BotID = 70;
  stReq.i64ConvID = 700;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32S1), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 1u), 0);
  bf_str_copy(acT1, sizeof(acT1), g_stAcpMgr.astSlots[u32S1 - 1u].acMcpToken);
  bf_str_copy(acSid1, sizeof(acSid1), g_stAcpMgr.astSlots[u32S1 - 1u].acNativeSessID);
  ASSERT_TRUE('\0' != acT1[0]);
  ASSERT_EQ(gate_token_is_active(acT1, 1, 70), DM_TRUE);

  /* 模拟 LRU 释放 S1（bRevokeSessToken=DM_FALSE） */
  bf_acp__proc_detach_slot(&g_stAcpMgr.astSlots[u32S1 - 1u], DM_TRUE);
  bf_acp__slot_release_resources_ex(&g_stAcpMgr.astSlots[u32S1 - 1u], DM_FALSE);
  ASSERT_EQ(gate_token_is_active(acT1, 1, 70), DM_TRUE);

  /* 带 pcResumeSessID 重建槽 S2，核验 session/load 帧携带与 T1 字节完全一致的 Bearer Token */
  stReq.pcResumeSessID = acSid1;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32S2), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 2u), 0);
  ASSERT_STR_EQ(g_stAcpMgr.astSlots[u32S2 - 1u].acMcpToken, acT1);
  ASSERT_EQ(dm_fs_read_file(acTokLog, 65536u, &pcLogRaw, &uLogLen), DM_OK);
  (void)snprintf(acExpectLoad, sizeof(acExpectLoad), "load:%s:Bearer %s", acSid1, acT1);
  ASSERT_TRUE(NULL != strstr(pcLogRaw, acExpectLoad));
  dm_free(pcLogRaw);

  /* session/new 失败自动回收孤立未入表临时令牌（核验其确已吊销，零泄漏） */
  {
    uint32 u32FailSlot = 0u;
    uint32 u32ErrBefore = stRec.u32ReadyErr;
    bf_acp_spawn_req_st stFailReq = stReq;
    char *pcFailLog = NULL;
    size_t uFailLogLen = 0u;
    const char *pcLastNew = NULL;
    const char *pcCur = NULL;
    char acOrphanTok[128];
    stFailReq.pcVendor = "claude";
    stFailReq.pcResumeSessID = NULL;
    stFailReq.i64BotID = 71;
    stFailReq.i64ConvID = 710;
    ASSERT_EQ(bf_acp_acquire_slot(&stFailReq, &u32FailSlot), DM_OK);
    {
      int iW = 0;
      for (iW = 0; (iW < 80) && (stRec.u32ReadyErr <= u32ErrBefore); iW++)
      {
        run_loop_ms(25u);
      }
    }
    ASSERT_TRUE(stRec.u32ReadyErr > u32ErrBefore);
    ASSERT_EQ(bf_acp_slot_get(u32FailSlot, NULL), DM_INVALID);
    ASSERT_EQ(dm_fs_read_file(acTokLog, 65536u, &pcFailLog, &uFailLogLen), DM_OK);
    pcCur = pcFailLog;
    while (NULL != (pcCur = strstr(pcCur, "new:Bearer ")))
    {
      pcLastNew = pcCur + 11u;
      pcCur += 11u;
    }
    ASSERT_TRUE(NULL != pcLastNew);
    memset(acOrphanTok, 0, sizeof(acOrphanTok));
    {
      size_t uK = 0u;
      while ((uK + 1u < sizeof(acOrphanTok)) && ('\0' != pcLastNew[uK]) &&
             ('\n' != pcLastNew[uK]) && ('\r' != pcLastNew[uK]))
      {
        acOrphanTok[uK] = pcLastNew[uK];
        uK++;
      }
    }
    ASSERT_TRUE('\0' != acOrphanTok[0]);
    ASSERT_EQ(gate_token_is_active(acOrphanTok, 1, 71), DM_FALSE);
    dm_free(pcFailLog);
  }
  printf("  [PASS] TC-W7-575-L1-15: session token reuse on load & orphan cleanup on new fail\n");

  /* TC-W7-575-L1-16: 6 条显式吊销路径 */
  /* 路径①: 先 LRU 淘汰出 astSlots[]，再按 (bot, conv) 调 bf_acp_reset_conv_context 必吊销 */
  bf_acp__proc_detach_slot(&g_stAcpMgr.astSlots[u32S2 - 1u], DM_TRUE);
  bf_acp__slot_release_resources_ex(&g_stAcpMgr.astSlots[u32S2 - 1u], DM_FALSE);
  ASSERT_EQ(gate_token_is_active(acT1, 1, 70), DM_TRUE);
  bf_acp_reset_conv_context(70, 700, 0u, NULL);
  ASSERT_EQ(gate_token_is_active(acT1, 1, 70), DM_FALSE);

  /* 路径②: 同会话切不同 pcResumeSessID 走 reopen 吊销旧令牌 */
  stReq.pcResumeSessID = NULL;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32S1), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 3u), 0);
  bf_str_copy(acT1, sizeof(acT1), g_stAcpMgr.astSlots[u32S1 - 1u].acMcpToken);
  ASSERT_EQ(gate_token_is_active(acT1, 1, 70), DM_TRUE);
  stReq.pcResumeSessID = "other_sid_reopen";
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32S2), DM_OK);
  ASSERT_EQ(u32S2, u32S1);
  ASSERT_EQ(gate_token_is_active(acT1, 1, 70), DM_FALSE);
  ASSERT_EQ(wait_ready_count(&stRec, 4u), 0);

  /* 路径③: cwd 变更排空吊销（含不在槽池的已淘汰令牌） */
  bf_str_copy(acT1, sizeof(acT1), g_stAcpMgr.astSlots[u32S2 - 1u].acMcpToken);
  ASSERT_EQ(gate_token_is_active(acT1, 1, 70), DM_TRUE);
  ASSERT_EQ(bf_acp_pool_drain_bot_cwd_mismatch(70, "/tmp/w7_new_cwd"), 1u);
  ASSERT_EQ(gate_token_is_active(acT1, 1, 70), DM_FALSE);

  /* 路径④: Bot 删除（bf_acp_reset_conv_context(bot, 0, 0)）吊销该 Bot 全会话令牌 */
  {
    char acTBotA[128];
    char acTBotB[128];
    ASSERT_EQ(gate_token_issue(1, 88, acTBotA, sizeof(acTBotA)), DM_OK);
    ASSERT_EQ(gate_token_issue(1, 88, acTBotB, sizeof(acTBotB)), DM_OK);
    bf_acp__sess_token_upsert(1, 88, 8801, "bot88_s1", acTBotA);
    bf_acp__sess_token_upsert(1, 88, 8802, "bot88_s2", acTBotB);
    bf_acp_reset_conv_context(88, 0, 0u, NULL);
    ASSERT_EQ(gate_token_is_active(acTBotA, 1, 88), DM_FALSE);
    ASSERT_EQ(gate_token_is_active(acTBotB, 1, 88), DM_FALSE);
  }

  /* 路径⑤: 水位退场换班结束吊销旧会话令牌 */
  {
    char acTRet[128];
    bf_acp_slot_st *pstRet = &g_stAcpMgr.astSlots[10];
    memset(pstRet, 0, sizeof(*pstRet));
    pstRet->bUsed = DM_TRUE;
    pstRet->u32SlotID = 11u;
    pstRet->i64ProjID = 1;
    pstRet->i64BotID = 89;
    pstRet->i64ConvID = 8901;
    pstRet->bSilentRetireTurn = DM_TRUE;
    bf_str_copy(pstRet->acNativeSessID, sizeof(pstRet->acNativeSessID), "retire_sid_89");
    ASSERT_EQ(gate_token_issue(1, 89, acTRet, sizeof(acTRet)), DM_OK);
    bf_str_copy(pstRet->acMcpToken, sizeof(pstRet->acMcpToken), acTRet);
    bf_acp__sess_token_upsert(1, 89, 8901, "retire_sid_89", acTRet);
    bf_acp_handoff_on_retire_done(pstRet, DM_TRUE);
    ASSERT_EQ(gate_token_is_active(acTRet, 1, 89), DM_FALSE);
    pstRet->bUsed = DM_FALSE;
  }

  /* TC-W7-575-L1-17: g_astSessTokens 512 满表 LRU 淘汰最老未占用条目 */
  {
    char acOldest[128];
    char acNewest[128];
    uint32 u32K = 0u;
    bf_acp__sess_tokens_fini();
    bf_svc_sec_fini();
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
    dm_set_init_phase(DM_FALSE);
    for (u32K = 0u; u32K < 512u; u32K++)
    {
      char acSid[64];
      char acTk[128];
      (void)snprintf(acSid, sizeof(acSid), "lru512_%u", (unsigned)u32K);
      ASSERT_EQ(gate_token_issue(1, 900, acTk, sizeof(acTk)), DM_OK);
      bf_acp__sess_token_upsert(1, 900, (int64)(u32K + 1u), acSid, acTk);
      if (0u == u32K)
      {
        bf_str_copy(acOldest, sizeof(acOldest), acTk);
      }
    }
    /* 先释放 1 个 gate 令牌名额或直接插入第 513 条（第 513 条复用任意已签发字符串校验表 LRU） */
    bf_acp__sess_token_upsert(1, 900, 9999, "lru512_513", "tok_placeholder_513_test");
    ASSERT_EQ(gate_token_is_active(acOldest, 1, 900), DM_FALSE);
    ASSERT_EQ(bf_acp__sess_token_lookup(1, 900, "lru512_513", acNewest, sizeof(acNewest)), DM_TRUE);
    ASSERT_STR_EQ(acNewest, "tok_placeholder_513_test");
  }

  /* 路径⑥: bf_api_acp_fini 全表吊销清零 */
  {
    char acLookup[128];
    bf_api_acp_fini();
    ASSERT_EQ(bf_acp__sess_token_lookup(1, 900, "lru512_513", acLookup, sizeof(acLookup)),
              DM_FALSE);
  }
  printf("  [PASS] TC-W7-575-L1-16 & L1-17: 6 explicit revocations & 512-entry token LRU\n");

  run_loop_ms(80u);
  bf_svc_push_fini();
  bf_svc_proc_fini();
  bf_svc_sched_fini();
  bf_svc_sec_fini();
  dm_db_close();
  w7_teardown_path(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

/* ========================================================================== */
/* TC-W7-575-L1-18 & L1-20 (C 侧): usage_json Schema v2 与 v1/v2 兼容解析      */
/* ========================================================================== */

typedef struct w7_tel_db_ctx
{
  int iPending;
  const char *pcV2Json;
  const char *pcV1Json;
  bf_chat_conv_telemetry_st stV2Out;
  bf_chat_conv_telemetry_st stV1Out;
} w7_tel_db_ctx_st;

static int test__w7_tel_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  w7_tel_db_ctx_st *pstC = (w7_tel_db_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;

  (void)dm_db_exec(pstDb,
                   "CREATE TABLE IF NOT EXISTS chat_turn ("
                   "id INTEGER PRIMARY KEY AUTOINCREMENT, conv_id INTEGER, bot_id INTEGER, "
                   "status TEXT, usage_json TEXT, finished_ms INTEGER);"
                   "CREATE TABLE IF NOT EXISTS chat_msg ("
                   "id INTEGER PRIMARY KEY AUTOINCREMENT, conv_id INTEGER, sender_type TEXT, "
                   "sender_bot_id INTEGER, card_json TEXT, created_ms INTEGER);");
  if (DM_OK == dm_db_prep(pstDb,
                          "INSERT INTO chat_turn(conv_id,bot_id,status,usage_json,finished_ms) "
                          "VALUES(9001,1,'done',?1,1000);",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pstC->pcV2Json, -1);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "INSERT INTO chat_turn(conv_id,bot_id,status,usage_json,finished_ms) "
                          "VALUES(9002,1,'done',?1,1000);",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pstC->pcV1Json, -1);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  bf_chat__db_load_conv_telemetry(pstDb, 9001, &pstC->stV2Out);
  bf_chat__db_load_conv_telemetry(pstDb, 9002, &pstC->stV1Out);
  return DM_OK;
}

static void test__w7_tel_db_done(dm_in int iRc, dm_io void *pvUser)
{
  w7_tel_db_ctx_st *pstC = (w7_tel_db_ctx_st *)pvUser;
  (void)iRc;
  pstC->iPending--;
}

static int test_w7_part_c_usage_schema_v2(void)
{
  char acTmp[256];
  char acDir[512];
  char acDb[640];
  bf_acp_slot_st stSlot;
  bf_acp_update_ev_st stEv;
  char acJson[768];
  char acCodexJson[768];
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  w7_tel_db_ctx_st stDbCtx;
  const char *pcV1 =
      "{\"used_tokens\":459000,\"context_window\":1000000,\"context_source\":\"authoritative\","
      "\"input_tokens\":5000,\"output_tokens\":1200,\"cached_input_tokens\":454000,"
      "\"cache_read_tokens\":454000,\"cache_hit_rate\":0.9891}";

  /* 1. codex (bInputIncludesCache=TRUE): rawIn=459000, cacheRead=454000 -> uncached=5000 */
  memset(&stSlot, 0, sizeof(stSlot));
  memset(&stEv, 0, sizeof(stEv));
  bf_str_copy(stSlot.acVendor, sizeof(stSlot.acVendor), "codex");
  stSlot.u64LastUsedTokens = 459000u;
  stSlot.u64LastContextWindow = 1000000u;
  bf_str_copy(stSlot.acLastContextSource, sizeof(stSlot.acLastContextSource), "authoritative");
  stSlot.u64LastRawIn = 459000u;
  stSlot.u64LastRawCacheRead = 454000u;
  stSlot.u64LastRawOut = 1200u;
  stSlot.dLastCacheHitRate = 0.9891;
  bf_acp__telemetry_format_usage_json(&stSlot, &stEv, acCodexJson, sizeof(acCodexJson));

  pstDoc = dm_json_read(acCodexJson, strlen(acCodexJson), 4096u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_int(pstR, "/usage_schema_v", 0), 2);
  ASSERT_EQ(dm_json_u64(pstR, "/input_tokens", 0u), 459000u);
  ASSERT_EQ(dm_json_u64(pstR, "/uncached_input_tokens", 0u), 5000u);
  ASSERT_EQ(dm_json_u64(pstR, "/cache_read_tokens", 0u), 454000u);
  ASSERT_EQ(dm_json_u64(pstR, "/output_tokens", 0u), 1200u);
  dm_json_doc_free(pstDoc);

  /* 2. claude (bInputIncludesCache=FALSE): rawIn=5000, cacheRead=454000 -> uncached=5000 */
  bf_str_copy(stSlot.acVendor, sizeof(stSlot.acVendor), "claude");
  stSlot.u64LastRawIn = 5000u;
  bf_acp__telemetry_format_usage_json(&stSlot, &stEv, acJson, sizeof(acJson));
  pstDoc = dm_json_read(acJson, strlen(acJson), 4096u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_int(pstR, "/usage_schema_v", 0), 2);
  ASSERT_EQ(dm_json_u64(pstR, "/input_tokens", 0u), 5000u);
  ASSERT_EQ(dm_json_u64(pstR, "/uncached_input_tokens", 0u), 5000u);
  ASSERT_EQ(dm_json_u64(pstR, "/cache_read_tokens", 0u), 454000u);
  ASSERT_EQ(dm_json_u64(pstR, "/output_tokens", 0u), 1200u);
  dm_json_doc_free(pstDoc);

  /* 3. TC-W7-575-L1-20 (C 侧): 真实 SQLite chat_turn 读取 v2 与 v1 双兼容解析 */
  w7_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_w7_tel_%d", acTmp, (int)dm_os_getpid());
  (void)snprintf(acDb, sizeof(acDb), "%s/tel.db", acDir);
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stDbCtx, 0, sizeof(stDbCtx));
  stDbCtx.iPending = 1;
  stDbCtx.pcV2Json = acCodexJson;
  stDbCtx.pcV1Json = pcV1;
  ASSERT_EQ(dm_db_submit(test__w7_tel_db_job, test__w7_tel_db_done, &stDbCtx), DM_OK);
  {
    int iW = 0;
    for (iW = 0; (iW < 80) && (stDbCtx.iPending > 0); iW++)
    {
      run_loop_ms(15u);
    }
  }
  ASSERT_EQ(stDbCtx.iPending, 0);
  ASSERT_EQ(stDbCtx.stV2Out.u64InputTokens, 5000u);
  ASSERT_EQ(stDbCtx.stV2Out.u64CachedInputTokens, 454000u);
  ASSERT_EQ(stDbCtx.stV2Out.u64OutputTokens, 1200u);
  ASSERT_EQ(stDbCtx.stV2Out.u64UsedTokens, 459000u);
  ASSERT_EQ(stDbCtx.stV1Out.u64InputTokens, 5000u);
  ASSERT_EQ(stDbCtx.stV1Out.u64CachedInputTokens, 454000u);
  ASSERT_EQ(stDbCtx.stV1Out.u64OutputTokens, 1200u);
  ASSERT_EQ(stDbCtx.stV1Out.u64UsedTokens, 459000u);

  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] TC-W7-575-L1-18 & L1-20(C): usage_json v2 format & v1/v2 compat parse\n");
  return 0;
}

static int test_w75_bf576_bf578_p2_and_handoff(void)
{
  char acTmp[256];
  char acDataDir[512];
  char acProf[24];
  char acFpCode1[65];
  char acFpCode2[65];
  char acFpCreative[65];
  bf_acp_cmd_spec_st stCmd;
  bf_acp_slot_st stSlot;
  bf_api_acp_hooks_st stHooks;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char aacArgBuf[BF_ACP_CMD_ARGS_MAX][256];
  uint32 u32ArgCnt = 0u;
  bf_acct_asset_item_st stAssetGlobal;
  bf_acct_asset_item_st stAssetExplicit;

  w7_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDataDir, sizeof(acDataDir), "%s/bf_w75_acp_%d", acTmp, (int)dm_os_getpid());
  (void)dm_fs_rm_rf(acDataDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDataDir, 0755), DM_OK);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcDataDir = acDataDir;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 1. BF-578/BF-601: 4-level explicit profile priority (no free-text guessing) & Layer A */
  bf_acp__mcp_profile_reset_cache();
  bf_acp__mcp_profile_resolve(1, "核心C研发（只读 dao/SKILL.md 全员+岗位）", NULL, acProf,
                              sizeof(acProf));
  ASSERT_STR_EQ(acProf, "code");
  bf_acp__mcp_profile_resolve(1, "视频特效 DaVinci Resolve 剪辑", NULL, acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "code");
  bf_acp__mcp_profile_resolve(1, "冷盲质检 QA", NULL, acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "code");
  bf_acp__mcp_profile_cache_set(1, "proj_w7", "minimal");
  bf_acp__mcp_profile_resolve(1, "核心C研发", NULL, acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "minimal");
  bf_acp__mcp_profile_resolve(1, "视频特效 <mcp_profile:creative>", NULL, acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "creative");
  bf_acp__mcp_profile_resolve(1, "冷盲质检 <mcp_profile: MINIMAL >", NULL, acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "minimal");
  bf_acp__mcp_profile_resolve(1, "核心C研发 <mcp_profile:minimal>", "all", acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "all");
  bf_acp__mcp_profile_reset_cache();

  memset(&stSlot, 0, sizeof(stSlot));
  memset(&stAssetGlobal, 0, sizeof(stAssetGlobal));
  memset(&stAssetExplicit, 0, sizeof(stAssetExplicit));
  stSlot.i64ProjID = 1;
  stSlot.i64BotID = 11;
  stAssetGlobal.u32AssignCount = 0u;
  stAssetExplicit.u32AssignCount = 1u;

  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "code");
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "botflow"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "after-effects"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "davinci-resolve"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetExplicit, "after-effects"), DM_TRUE);
  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "creative");
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "after-effects"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "davinci-resolve"), DM_TRUE);
  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "minimal");
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "botflow"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "chrome-devtools"), DM_FALSE);
  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "all");
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "after-effects"), DM_TRUE);

  /* 2. BF-578 Layer B: launch_fp separates code vs creative, shares code+code, builds argv */
  memset(&stCmd, 0, sizeof(stCmd));
  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "agy");
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/agy", "", DM_FALSE, "code", acFpCode1);
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/agy", "", DM_FALSE, "code", acFpCode2);
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/agy", "", DM_FALSE, "creative", acFpCreative);
  ASSERT_STR_EQ(acFpCode1, acFpCode2);
  ASSERT_TRUE(0 != strcmp(acFpCode1, acFpCreative));

  memset(aacArgBuf, 0, sizeof(aacArgBuf));
  u32ArgCnt = bf_acp__mcp_profile_append_launch_args("claude", "code", acDataDir, aacArgBuf, 0u);
  ASSERT_TRUE((u32ArgCnt >= 1u) && (0 == strcmp(aacArgBuf[0], "--strict-mcp-config")));

  {
    char acFakeHome[560];
    char acGemCfgDir[600];
    char acGemMcp[640];
    char acOldHome[512];
    const char *pcOldHome = getenv("HOME");
    bool_t bHadOldHome = DM_FALSE;
    const char *pcSampleMcp = "{\"mcpServers\":{\"botflow\":{\"command\":\"node\"},"
                              "\"davinci-resolve\":{\"command\":\"node\"}}}\n";

    acOldHome[0] = '\0';
    if (NULL != pcOldHome)
    {
      bHadOldHome = DM_TRUE;
      bf_str_copy(acOldHome, sizeof(acOldHome), pcOldHome);
    }
    (void)snprintf(acFakeHome, sizeof(acFakeHome), "%s/fake_home", acDataDir);
    (void)snprintf(acGemCfgDir, sizeof(acGemCfgDir), "%s/.gemini/config", acFakeHome);
    (void)snprintf(acGemMcp, sizeof(acGemMcp), "%s/mcp_config.json", acGemCfgDir);
    ASSERT_EQ(dm_fs_mkdir_p(acGemCfgDir, 0755), DM_OK);
    ASSERT_EQ(dm_fs_write_atomic(acGemMcp, pcSampleMcp, strlen(pcSampleMcp), 0600), DM_OK);
#ifdef _WIN32
    (void)_putenv_s("HOME", acFakeHome);
#else
    (void)dm_os_setenv("HOME", acFakeHome);
#endif
    memset(aacArgBuf, 0, sizeof(aacArgBuf));
    u32ArgCnt = bf_acp__mcp_profile_append_launch_args("agy", "code", acDataDir, aacArgBuf, 0u);
    if (DM_TRUE == bHadOldHome)
    {
#ifdef _WIN32
      (void)_putenv_s("HOME", acOldHome);
#else
      (void)dm_os_setenv("HOME", acOldHome);
#endif
    }
    else
    {
#ifdef _WIN32
      (void)_putenv_s("HOME", "");
#else
      (void)dm_os_unsetenv("HOME");
#endif
    }
    ASSERT_EQ(u32ArgCnt, 0u);
    ASSERT_EQ(aacArgBuf[0][0], '\0');
    {
      char acAgyProfDir[576];
      dm_fs_st stProfFs;
      (void)snprintf(acAgyProfDir, sizeof(acAgyProfDir), "%s/agy_profiles", acDataDir);
      memset(&stProfFs, 0, sizeof(stProfFs));
      ASSERT_TRUE(0 != dm_fs_stat(NULL, &stProfFs, acAgyProfDir, NULL));
      dm_fs_req_cleanup(&stProfFs);
    }
  }

  {
    char acCodexHome[560];
    char acCodexToml[600];
    const char *pcSampleToml = "[mcp_servers.after-effects]\ncommand = \"node\"\n";
    (void)snprintf(acCodexHome, sizeof(acCodexHome), "%s/codex_home", acDataDir);
    (void)snprintf(acCodexToml, sizeof(acCodexToml), "%s/config.toml", acCodexHome);
    ASSERT_EQ(dm_fs_mkdir_p(acCodexHome, 0755), DM_OK);
    ASSERT_EQ(dm_fs_write_atomic(acCodexToml, pcSampleToml, strlen(pcSampleToml), 0600), DM_OK);
#ifdef _WIN32
    (void)_putenv_s("CODEX_HOME", acCodexHome);
#else
    (void)dm_os_setenv("CODEX_HOME", acCodexHome);
#endif
    memset(aacArgBuf, 0, sizeof(aacArgBuf));
    u32ArgCnt = bf_acp__mcp_profile_append_launch_args("codex", "code", acDataDir, aacArgBuf, 0u);
#ifdef _WIN32
    (void)_putenv_s("CODEX_HOME", "");
#else
    (void)dm_os_unsetenv("CODEX_HOME");
#endif
    ASSERT_TRUE((u32ArgCnt >= 2u) && (0 == strcmp(aacArgBuf[0], "-c")) &&
                (NULL != strstr(aacArgBuf[1], "enabled=false")));
  }

  /* 3. W7 P2-02: active cwd mismatch sets bForceRevokeTokenOnStop */
  memset(&g_stAcpMgr.astSlots[0], 0, sizeof(g_stAcpMgr.astSlots[0]));
  g_stAcpMgr.astSlots[0].bUsed = DM_TRUE;
  g_stAcpMgr.astSlots[0].u32SlotID = 1u;
  g_stAcpMgr.astSlots[0].eState = BF_ACP_ST_READY;
  g_stAcpMgr.astSlots[0].i64BotID = 777;
  g_stAcpMgr.astSlots[0].u32ActiveTurns = 1u;
  bf_str_copy(g_stAcpMgr.astSlots[0].acCwd, sizeof(g_stAcpMgr.astSlots[0].acCwd), "/old/cwd");
  ASSERT_EQ(bf_acp_pool_drain_bot_cwd_mismatch(777, "/new/cwd"), 0u);
  ASSERT_EQ(g_stAcpMgr.astSlots[0].eState, BF_ACP_ST_DRAINING);
  ASSERT_EQ(g_stAcpMgr.astSlots[0].bForceRevokeTokenOnStop, DM_TRUE);
  g_stAcpMgr.astSlots[0].bUsed = DM_FALSE;

  /* 4. BF-665: 废除 180K 抢跑强杀，恢复 dao 0.2.1 真实窗口 92% 与未知窗口 520K 兜底 + 五岗退场分类
   */
  ASSERT_EQ(bf_acp__mode_b_token_threshold(200000ULL), 184000ULL);
  ASSERT_EQ(bf_acp__mode_b_token_threshold(1000000ULL), 920000ULL);
  ASSERT_EQ(bf_acp__mode_b_token_threshold(0ULL), 520000ULL);

  memset(&stSlot, 0, sizeof(stSlot));
  stSlot.bIsManager = DM_TRUE;
  ASSERT_EQ(bf_acp__retire_classify_role(&stSlot), BF_ACP_RETIRE_ROLE_MANAGER);
  ASSERT_TRUE(NULL != strstr(bf_acp__retire_pick_prompt(BF_ACP_RETIRE_ROLE_MANAGER), "Manager"));

  memset(&stSlot, 0, sizeof(stSlot));
  bf_str_copy(stSlot.acRoleName, sizeof(stSlot.acRoleName), "架构师");
  ASSERT_EQ(bf_acp__retire_classify_role(&stSlot), BF_ACP_RETIRE_ROLE_ARCHITECT);
  ASSERT_TRUE(NULL !=
              strstr(bf_acp__retire_pick_prompt(BF_ACP_RETIRE_ROLE_ARCHITECT), "Architect"));

  bf_str_copy(stSlot.acRoleName, sizeof(stSlot.acRoleName), "核心C研发");
  ASSERT_EQ(bf_acp__retire_classify_role(&stSlot), BF_ACP_RETIRE_ROLE_DEV);
  ASSERT_TRUE(NULL != strstr(bf_acp__retire_pick_prompt(BF_ACP_RETIRE_ROLE_DEV), "Developer"));

  bf_str_copy(stSlot.acRoleName, sizeof(stSlot.acRoleName), "独立测试官 QC");
  ASSERT_EQ(bf_acp__retire_classify_role(&stSlot), BF_ACP_RETIRE_ROLE_QC);
  ASSERT_TRUE(NULL != strstr(bf_acp__retire_pick_prompt(BF_ACP_RETIRE_ROLE_QC), "Role=QC"));

  bf_str_copy(stSlot.acRoleName, sizeof(stSlot.acRoleName), "冷盲质检官 QA");
  ASSERT_EQ(bf_acp__retire_classify_role(&stSlot), BF_ACP_RETIRE_ROLE_QA);

  /* L0 <botflow_host_tool_map> injected on claude/agy/codex */
  memset(&stSlot, 0, sizeof(stSlot));
  bf_str_copy(stSlot.acVendor, sizeof(stSlot.acVendor), "agy");
  ASSERT_EQ(bf_acp__guard_append_session_meta(&pcBuf, &uLen, &uCap, &stSlot), DM_OK);
  ASSERT_TRUE(NULL != pcBuf);
  ASSERT_TRUE(NULL != strstr(pcBuf, "<botflow_host_tool_map>"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "botflow_chat_handoff_trigger(defer_after_turn=true)"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "botflow_task_batch_create"));
  dm_free_tag(pcBuf);
  pcBuf = NULL;
  uLen = 0u;
  uCap = 0u;

  bf_str_copy(stSlot.acVendor, sizeof(stSlot.acVendor), "codex");
  ASSERT_EQ(bf_acp__guard_append_codex_dev_instructions(&pcBuf, &uLen, &uCap, &stSlot), DM_OK);
  ASSERT_TRUE(NULL != pcBuf);
  ASSERT_TRUE(NULL != strstr(pcBuf, "<botflow_host_tool_map>"));
  dm_free_tag(pcBuf);
  pcBuf = NULL;

  /* 5. BF-576 Layer 2: working_silent >120s without killing alive proc */
  memset(&g_astAcpRunners[0], 0, sizeof(g_astAcpRunners[0]));
  memset(&g_stAcpMgr.astSlots[0], 0, sizeof(g_stAcpMgr.astSlots[0]));
  memset(&g_stAcpMgr.astProcs[0], 0, sizeof(g_stAcpMgr.astProcs[0]));
  g_stAcpMgr.astProcs[0].bUsed = DM_TRUE;
  g_stAcpMgr.astProcs[0].u32ProcID = 1u;
  g_stAcpMgr.astProcs[0].u32Gen = 1u;
  g_stAcpMgr.astProcs[0].eState = BF_ACP_ST_READY;
  g_stAcpMgr.astProcs[0].hProc = BF_PROC_H_INVALID;
  g_stAcpMgr.astSlots[0].bUsed = DM_TRUE;
  g_stAcpMgr.astSlots[0].u32SlotID = 1u;
  g_stAcpMgr.astSlots[0].u32ProcID = 1u;
  g_stAcpMgr.astSlots[0].u32ProcGen = 1u;
  g_stAcpMgr.astSlots[0].eState = BF_ACP_ST_READY;
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].u32SlotID = 1u;
  g_astAcpRunners[0].i64BotID = 901;
  g_astAcpRunners[0].i64ConvID = 902;
  g_astAcpRunners[0].i64TurnID = 903;
  {
    uint64 u64Now = (uint64)bf_now_mono_ms();
    g_astAcpRunners[0].u64LastProgressMonoMs = (u64Now > 125000ULL) ? (u64Now - 125000ULL) : 1ULL;
    ASSERT_EQ(bf_acp__runner_tick_liveness(&g_astAcpRunners[0], u64Now), 1u);
    ASSERT_EQ(g_astAcpRunners[0].bFinished, DM_FALSE);
    ASSERT_TRUE(g_astAcpRunners[0].u64LastLivenessEmitMonoMs == u64Now);
    ASSERT_EQ(bf_acp_is_bot_making_progress(901), DM_FALSE);
    g_astAcpRunners[0].u64LastProgressMonoMs = u64Now;
    ASSERT_EQ(bf_acp_is_bot_making_progress(901), DM_TRUE);
  }
  g_astAcpRunners[0].bUsed = DM_FALSE;
  g_stAcpMgr.astSlots[0].bUsed = DM_FALSE;
  g_stAcpMgr.astProcs[0].bUsed = DM_FALSE;

  bf_api_acp_fini();
  (void)dm_fs_rm_rf(acDataDir);
  printf("  [PASS] W7.5 BF-576/578/P2-02/ModeB/5-role/L0-tool-map ACP unit suite\n");
  return 0;
}

/* ========================================================================== */
/* W8.1 BF-591 三道防线回归：TC-W81-591-01 / 02 / 03                           */
/* ========================================================================== */

typedef struct w81_bf591_cap
{
  uint32 u32FinCount;
  char acStatus[32];
  size_t uReplyLen;
  char acUsageJson[768];
  uint32 u32BoundaryCount;
  char acLastReason[48];
} w81_bf591_cap_st;

static int on_w81_turn_finish(dm_in const bf_acp_turn_finish_req_st *pstReq,
                              dm_in bf_chat_id_cb pfDone, dm_io void *pvDoneUser,
                              dm_io void *pvUser)
{
  w81_bf591_cap_st *pstCap = (w81_bf591_cap_st *)pvUser;
  if ((NULL != pstCap) && (NULL != pstReq))
  {
    pstCap->u32FinCount++;
    bf_str_copy(pstCap->acStatus, sizeof(pstCap->acStatus),
                (NULL != pstReq->pcStatus) ? pstReq->pcStatus : "");
    pstCap->uReplyLen = (NULL != pstReq->pcReplyText) ? strlen(pstReq->pcReplyText) : 0u;
    bf_str_copy(pstCap->acUsageJson, sizeof(pstCap->acUsageJson),
                (NULL != pstReq->pcUsageJson) ? pstReq->pcUsageJson : "");
  }
  if (NULL != pfDone)
  {
    pfDone(DM_OK, 59101, "msg_w81_fin", pvDoneUser);
  }
  return DM_OK;
}

static void on_w81_handoff_boundary(dm_in const bf_acp_handoff_ev_st *pstEv, dm_io void *pvUser)
{
  w81_bf591_cap_st *pstCap = (w81_bf591_cap_st *)pvUser;
  if ((NULL != pstCap) && (NULL != pstEv))
  {
    pstCap->u32BoundaryCount++;
    bf_str_copy(pstCap->acLastReason, sizeof(pstCap->acLastReason), pstEv->acReason);
  }
}

static int test_w81_bf591_handoff_no_aborted_defenses(void)
{
  char acTmp[256];
  char acDir[384];
  char acBin[448];
  char acDbPath[448];
  w7_path_env_st stPath;
  bf_svc_proc_opt_st stProcOpt;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stAcpHooks;
  w7_rec_st stRec;
  w81_bf591_cap_st stCap;
  bf_acp_spawn_req_st stReq;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_acp_update_ev_st stOut;
  dm_json_doc_t *pstDoc = NULL;
  uint32 u32Slot = 0u;
  uint32 u32Slot2 = 0u;
  char acTok[128];
  static const char s_acTurnDoneJson[] =
      "{\"jsonrpc\":\"2.0\",\"id\":777,\"result\":{\"stopReason\":\"end_turn\","
      "\"usage\":{\"inputTokens\":380000,\"outputTokens\":5000}}}";
  static const char s_acSteerOkJson[] =
      "{\"jsonrpc\":\"2.0\",\"id\":888,\"result\":{\"outcome\":\"steered\"}}";

  w7_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_w81_591_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 10000000ull));
  (void)snprintf(acBin, sizeof(acBin), "%s/bin", acDir);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/w81_591.db", acDir);
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acBin, 0755), DM_OK);
  ASSERT_EQ(w7_install_mock(acBin, "agy", "--tag=agy"), DM_OK);
  w7_setup_path(acBin, &stPath);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "local";
  stChatHooks.pfOnSessionReset = bf_acp_reset_conv_context;
  stChatHooks.pfOnHandoffReset = bf_acp_drain_conv_for_handoff;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stCap, 0, sizeof(stCap));
  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.pfOnReady = on_w7_ready;
  stAcpHooks.pfGetMcpPort = on_w7_mcp_port;
  stAcpHooks.pfTurnFinish = on_w81_turn_finish;
  stAcpHooks.pfOnHandoffBoundary = on_w81_handoff_boundary;
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  stAcpHooks.pvUser = &stCap;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);

  /* TC-W81-591-01: 精确复现 proto.c:994/999 竞态 + Mode B 45s 静默退场完整闭环 */
  stAcpHooks.pvUser = &stRec;
  g_stAcpMgr.stHooks.pvUser = &stRec;
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcPermMode = "default";
  stReq.pcEnvFp = "fp_w81_01";
  stReq.pcCwd = acDir;
  stReq.i64ProjID = 591;
  stReq.i64BotID = 59101;
  stReq.i64ConvID = 59111;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Slot), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 1u), 0);
  g_stAcpMgr.stHooks.pvUser = &stCap;

  bf_chat__handoff_on_turn_finished(59101, 59111, 100000ULL, 1000000ULL);
  bf_chat__handoff_on_turn_finished(59101, 59111, 200000ULL, 1000000ULL);

  pstSlot = bf_acp__slot_by_id(u32Slot);
  ASSERT_TRUE(NULL != pstSlot);
  bf_str_copy(pstSlot->acRoleName, sizeof(pstSlot->acRoleName), "核心C研发");
  pstSlot->u64LastUsedTokens = 385000ULL;
  pstSlot->u64LastContextWindow = 1000000ULL;
  pstSlot->u32WatermarkPct = 38u;
  /* BF-665: 1M 窗口 385K (compact=0) 绝不抢跑触发；累计折叠 >=5 (compact_red) 才进入 Mode B
   * 静默退场 */
  bf_acp__watermark_on_turn_done(pstSlot, 1000u, 200u);
  ASSERT_EQ(pstSlot->bHandoffPendingIdle, DM_FALSE);
  ASSERT_EQ(pstSlot->bSilentRetireTurn, DM_FALSE);
  pstSlot->u32CompactCount = 5u;
  pstSlot->u32ActiveTurns = 1u;
  pstSlot->i64ActiveTurnID = 591001;
  pstSlot->u64PromptReqID = 777u;
  (void)bf_acp__slot_push_prompt_route(pstSlot, 777u, 59111, 591001, 0, 0);
  pstSlot->i64TurnStartMs = bf_now_utc_ms() - 500;
  pstSlot->i64PromptStartMs = (int64)(uint64)bf_now_mono_ms() - 500;
  pstSlot->i64FirstChunkMonoMs = (int64)(uint64)bf_now_mono_ms() - 400;
  pstSlot->i64LastTtftMs = 100;
  pstSlot->u64StreamOutBytes = 1013u;
  pstSlot->bHasUsageThisTurn = DM_TRUE;

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->bFinished = DM_FALSE;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u32SlotID = u32Slot;
  pstRun->i64ProjID = 591;
  pstRun->i64BotID = 59101;
  pstRun->i64ConvID = 59111;
  pstRun->i64TurnID = 591001;
  pstRun->pcReplyBuf = (char *)dm_malloc_tag(1014u, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstRun->pcReplyBuf);
  memset(pstRun->pcReplyBuf, 'A', 1013u);
  pstRun->pcReplyBuf[1013u] = '\0';
  pstRun->uReplyLen = 1013u;
  pstRun->uReplyCap = 1014u;

  pstDoc = dm_json_read(s_acTurnDoneJson, strlen(s_acTurnDoneJson), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  memset(&stOut, 0, sizeof(stOut));
  bf_acp__handle_prompt_resp_id(pstSlot, 777u, dm_json_doc_root(pstDoc), DM_FALSE, NULL, &stOut);
  ASSERT_EQ(stCap.u32FinCount, 1u);
  ASSERT_STR_EQ(stCap.acStatus, "done");
  ASSERT_EQ(stCap.uReplyLen, 1013u);
  ASSERT_TRUE(NULL != strstr(stCap.acUsageJson, "\"used_tokens\":"));
  ASSERT_TRUE(NULL != strstr(stCap.acUsageJson, "\"output_tps\":"));
  ASSERT_TRUE(NULL != strstr(stCap.acUsageJson, "\"elapsed_ms\":"));
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  ASSERT_EQ(pstSlot->bSilentRetireTurn, DM_TRUE);

  /* 注入退场摘要并完成静默退场 -> 不重复结案、不覆盖 done、槽位排空 */
  bf_acp__runner_on_text_chunk(pstSlot, "Mode B handoff summary for W8.1");
  {
    uint64 u64RetireReqID = pstSlot->u64PromptReqID;
    memset(&stOut, 0, sizeof(stOut));
    bf_acp__handle_prompt_resp_id(pstSlot, u64RetireReqID, dm_json_doc_root(pstDoc), DM_FALSE, NULL,
                                  &stOut);
  }
  dm_json_doc_free(pstDoc);
  pstDoc = NULL;
  run_loop_ms(80u);
  ASSERT_EQ(stCap.u32FinCount, 1u);
  ASSERT_STR_EQ(stCap.acStatus, "done");
  ASSERT_EQ(pstSlot->bSilentRetireTurn, DM_FALSE);
  ASSERT_TRUE((DM_FALSE == pstSlot->bUsed) || (BF_ACP_ST_DRAINING == pstSlot->eState));
  printf("  [PASS] TC-W81-591-01: proto turn_done + Mode B silent retire (status=done, 1013B)\n");

  /* TC-W81-591-02: bf_api_acp_steer.c 延迟插队收口命中 380K 同源路径验证 */
  g_stAcpMgr.stHooks.pvUser = &stRec;
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcPermMode = "default";
  stReq.pcEnvFp = "fp_w81_02";
  stReq.pcCwd = acDir;
  stReq.i64ProjID = 591;
  stReq.i64BotID = 59102;
  stReq.i64ConvID = 59112;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32Slot2), DM_OK);
  ASSERT_EQ(wait_ready_count(&stRec, 2u), 0);
  g_stAcpMgr.stHooks.pvUser = &stCap;
  memset(&stCap, 0, sizeof(stCap));

  bf_chat__handoff_on_turn_finished(59102, 59112, 100000ULL, 1000000ULL);
  bf_chat__handoff_on_turn_finished(59102, 59112, 200000ULL, 1000000ULL);

  pstSlot = bf_acp__slot_by_id(u32Slot2);
  ASSERT_TRUE(NULL != pstSlot);
  bf_str_copy(pstSlot->acRoleName, sizeof(pstSlot->acRoleName), "核心C研发");
  pstSlot->u64LastUsedTokens = 385000ULL;
  pstSlot->u64LastContextWindow = 1000000ULL;
  pstSlot->u32WatermarkPct = 38u;
  pstSlot->u32CompactCount = 5u;
  pstSlot->u32ActiveTurns = 0u;
  pstSlot->i64ActiveTurnID = 591002;
  pstSlot->i64TurnStartMs = bf_now_utc_ms() - 400;
  pstSlot->i64PromptStartMs = (int64)(uint64)bf_now_mono_ms() - 400;
  pstSlot->i64FirstChunkMonoMs = (int64)(uint64)bf_now_mono_ms() - 300;
  pstSlot->i64LastTtftMs = 100;
  pstSlot->u64StreamOutBytes = 512u;
  pstSlot->u64LastRawIn = 380000ULL;
  pstSlot->u64LastRawOut = 1200ULL;
  pstSlot->bHasUsageThisTurn = DM_TRUE;
  pstSlot->u8SteerPendingKind = 2u;
  pstSlot->bSteerDeferredTurnDone = DM_TRUE;
  pstSlot->bSteerDeferredErr = DM_FALSE;
  bf_str_copy(pstSlot->acSteerDeferredStopReason, sizeof(pstSlot->acSteerDeferredStopReason),
              "end_turn");

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->bFinished = DM_FALSE;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u32SlotID = u32Slot2;
  pstRun->i64ProjID = 591;
  pstRun->i64BotID = 59102;
  pstRun->i64ConvID = 59112;
  pstRun->i64TurnID = 591002;
  pstRun->pcReplyBuf = (char *)dm_malloc_tag(64u, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstRun->pcReplyBuf);
  (void)snprintf(pstRun->pcReplyBuf, 64u, "deferred steer final reply");
  pstRun->uReplyLen = strlen(pstRun->pcReplyBuf);
  pstRun->uReplyCap = 64u;

  pstDoc = dm_json_read(s_acSteerOkJson, strlen(s_acSteerOkJson), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  memset(&stOut, 0, sizeof(stOut));
  bf_acp__handle_steer_resp(pstSlot, dm_json_doc_root(pstDoc), DM_FALSE, NULL, &stOut);
  dm_json_doc_free(pstDoc);
  pstDoc = NULL;
  ASSERT_EQ(stCap.u32FinCount, 1u);
  ASSERT_STR_EQ(stCap.acStatus, "done");
  ASSERT_TRUE(NULL != strstr(stCap.acUsageJson, "\"used_tokens\":"));
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  ASSERT_EQ(pstSlot->bSilentRetireTurn, DM_TRUE);
  bf_acp_handoff_slot_cleanup(pstSlot);
  ASSERT_EQ(bf_acp_stop_slot(u32Slot2), DM_OK);
  run_loop_ms(50u);
  printf("  [PASS] TC-W81-591-02: steer deferred turn_done + Mode B (status=done, usage intact)\n");

  /* TC-W81-591-03: 防线 2 活跃 runner 守卫 + 防线 3 drain_conv_for_handoff vs reset_conv_context */
  memset(&stCap, 0, sizeof(stCap));
  memset(&g_stAcpMgr.astSlots[0], 0, sizeof(g_stAcpMgr.astSlots[0]));
  pstSlot = &g_stAcpMgr.astSlots[0];
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 7u;
  pstSlot->u32ProcID = 0u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64ProjID = 591;
  pstSlot->i64BotID = 59103;
  pstSlot->i64ConvID = 59113;
  pstSlot->u64LastUsedTokens = 385000ULL;
  pstSlot->u64LastContextWindow = 1000000ULL;
  pstSlot->u32WatermarkPct = 38u;
  pstSlot->u32CompactCount = 5u;
  pstSlot->u32ActiveTurns = 0u;

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->bFinished = DM_FALSE;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u32SlotID = 1u;
  pstRun->i64ProjID = 591;
  pstRun->i64BotID = 59103;
  pstRun->i64ConvID = 59113;
  pstRun->i64TurnID = 591003;

  /* Case A: u32ActiveTurns==0 但活跃 runner 存在 -> 必须滞留 bHandoffPendingIdle 不触发热切 */
  bf_acp__watermark_on_turn_done(pstSlot, 1000u, 200u);
  ASSERT_EQ(pstSlot->bHandoffPendingIdle, DM_TRUE);
  ASSERT_EQ(pstSlot->bSilentRetireTurn, DM_FALSE);
  ASSERT_EQ(stCap.u32BoundaryCount, 0u);

  /* Case B: bf_acp_drain_conv_for_handoff 绝不取消活跃 runner，仅吊销旧令牌并置 DRAINING */
  memset(acTok, 0, sizeof(acTok));
  ASSERT_EQ(gate_token_issue(591, 59103, acTok, sizeof(acTok)), DM_OK);
  bf_str_copy(pstSlot->acMcpToken, sizeof(pstSlot->acMcpToken), acTok);
  bf_acp__sess_token_upsert(591, 59103, 59113, "sess_w81_old", acTok);
  ASSERT_EQ(gate_token_is_active(acTok, 591, 59103), DM_TRUE);
  bf_acp_drain_conv_for_handoff(59103, 59113, NULL);
  ASSERT_EQ(pstRun->bUsed, DM_TRUE);
  ASSERT_EQ(pstRun->bFinished, DM_FALSE);
  ASSERT_EQ(pstSlot->eState, BF_ACP_ST_DRAINING);
  ASSERT_EQ(gate_token_is_active(acTok, 591, 59103), DM_FALSE);

  /* Case C: 显式 /clear 走 bf_acp_reset_conv_context(0) 仍取消活跃 runner 并切 IDLE */
  {
    bf_push_presence_st stPres;
    bf_acp__presence_set(59103, 59113, 591003, "", BF_BOT_ST_STREAMING);
    bf_acp_reset_conv_context(59103, 59113, 0ULL, NULL);
    ASSERT_EQ(pstRun->bUsed, DM_FALSE);
    memset(&stPres, 0, sizeof(stPres));
    ASSERT_EQ(push_presence_get(59103, &stPres), DM_OK);
    ASSERT_EQ(stPres.eState, BF_BOT_ST_IDLE);
  }
  pstSlot->bUsed = DM_FALSE;

  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  bf_svc_sec_fini();
  dm_db_close();
  run_loop_ms(40u);
  w7_teardown_path(&stPath);
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] TC-W81-591-03: active runner guard + drain_conv_for_handoff vs reset_conv\n");
  return 0;
}

static void w7_env_set(const char *pcName, const char *pcVal)
{
#ifdef _WIN32
  (void)_putenv_s(pcName, (NULL != pcVal) ? pcVal : "");
#else
  if ((NULL != pcVal) && ('\0' != pcVal[0]))
  {
    (void)dm_os_setenv(pcName, pcVal);
  }
  else
  {
    (void)dm_os_unsetenv(pcName);
  }
#endif
}

static int w7_write_probe_transcript(const char *pcDir, uint32 u32Checkpoints)
{
  char acLogDir[640];
  char acFile[700];
  char acBody[512];
  size_t uOff = 0u;
  uint32 u32I = 0u;

  (void)snprintf(acLogDir, sizeof(acLogDir), "%s/.system_generated/logs", pcDir);
  (void)snprintf(acFile, sizeof(acFile), "%s/transcript.jsonl", acLogDir);
  ASSERT_EQ(dm_fs_mkdir_p(acLogDir, 0755), DM_OK);
  acBody[0] = '\0';
  for (u32I = 0u; u32I < u32Checkpoints; u32I++)
  {
    int iN = snprintf(acBody + uOff, sizeof(acBody) - uOff,
                      "{\"type\":\"CHECKPOINT\",\"status\":\"DONE\"}\n");
    ASSERT_TRUE((iN > 0) && ((size_t)iN < (sizeof(acBody) - uOff)));
    uOff += (size_t)iN;
  }
  ASSERT_EQ(dm_fs_write_atomic(acFile, acBody, uOff, 0600), DM_OK);
  return 0;
}

static int test_bf642_agy_probe_priority(void)
{
  char acBase[256];
  char acHome[320];
  char acData[320];
  char acOverride[320];
  char acBrain[512];
  char acOldHome[512];
  char acOldUserProf[512];
  char acOldAppData[512];
  char acOldMgrData[sizeof(g_stAcpMgr.acDataDir)];
  const char *pcEnv = NULL;

  acOldHome[0] = '\0';
  acOldUserProf[0] = '\0';
  acOldAppData[0] = '\0';
  pcEnv = getenv("HOME");
  if (NULL != pcEnv)
  {
    bf_str_copy(acOldHome, sizeof(acOldHome), pcEnv);
  }
  pcEnv = getenv("USERPROFILE");
  if (NULL != pcEnv)
  {
    bf_str_copy(acOldUserProf, sizeof(acOldUserProf), pcEnv);
  }
  pcEnv = getenv("ANTIGRAVITY_APP_DATA_DIR");
  if (NULL != pcEnv)
  {
    bf_str_copy(acOldAppData, sizeof(acOldAppData), pcEnv);
  }
  bf_str_copy(acOldMgrData, sizeof(acOldMgrData), g_stAcpMgr.acDataDir);

  ASSERT_EQ(bf_test_db_fixture_make_dir("w7_bf642", acBase, sizeof(acBase)), DM_OK);
  (void)snprintf(acHome, sizeof(acHome), "%s/home", acBase);
  (void)snprintf(acData, sizeof(acData), "%s/data", acBase);
  (void)snprintf(acOverride, sizeof(acOverride), "%s/override", acBase);
  bf_str_copy(g_stAcpMgr.acDataDir, sizeof(g_stAcpMgr.acDataDir), acData);

  /* Case 1: P2 (~/.gemini/antigravity-cli) beats P3 (~/.gemini/antigravity) & P4 (agy_profiles) */
  (void)snprintf(acBrain, sizeof(acBrain), "%s/.gemini/antigravity-cli/brain/sess-bf642-p2",
                 acHome);
  ASSERT_EQ(w7_write_probe_transcript(acBrain, 3u), 0);
  (void)snprintf(acBrain, sizeof(acBrain), "%s/.gemini/antigravity/brain/sess-bf642-p2", acHome);
  ASSERT_EQ(w7_write_probe_transcript(acBrain, 2u), 0);
  (void)snprintf(acBrain, sizeof(acBrain),
                 "%s/agy_profiles/code/antigravity-cli/brain/sess-bf642-p2", acData);
  ASSERT_EQ(w7_write_probe_transcript(acBrain, 1u), 0);

  w7_env_set("ANTIGRAVITY_APP_DATA_DIR", NULL);
  w7_env_set("HOME", acHome);
  w7_env_set("USERPROFILE", acHome);
  ASSERT_EQ(bf_acp_probe_agy_compacts("agy", "sess-bf642-p2"), 3u);

  /* Case 2: P3 (~/.gemini/antigravity) beats P4 (agy_profiles) when P2 is absent */
  (void)snprintf(acBrain, sizeof(acBrain), "%s/.gemini/antigravity/brain/sess-bf642-p3", acHome);
  ASSERT_EQ(w7_write_probe_transcript(acBrain, 2u), 0);
  (void)snprintf(acBrain, sizeof(acBrain),
                 "%s/agy_profiles/code/antigravity-cli/brain/sess-bf642-p3", acData);
  ASSERT_EQ(w7_write_probe_transcript(acBrain, 1u), 0);
  ASSERT_EQ(bf_acp_probe_agy_compacts("agy", "sess-bf642-p3"), 2u);

  /* Case 3: P4 read-only legacy agy_profiles resolves even when BOTH HOME & USERPROFILE unset */
  (void)snprintf(acBrain, sizeof(acBrain),
                 "%s/agy_profiles/code/antigravity-cli/brain/sess-bf642-p4", acData);
  ASSERT_EQ(w7_write_probe_transcript(acBrain, 1u), 0);
  w7_env_set("HOME", NULL);
  w7_env_set("USERPROFILE", NULL);
  ASSERT_EQ(bf_acp_probe_agy_compacts("agy", "sess-bf642-p4"), 1u);

  /* Case 4: P1 ANTIGRAVITY_APP_DATA_DIR remains highest priority */
  (void)snprintf(acBrain, sizeof(acBrain), "%s/brain/sess-bf642-p1", acOverride);
  ASSERT_EQ(w7_write_probe_transcript(acBrain, 4u), 0);
  w7_env_set("ANTIGRAVITY_APP_DATA_DIR", acOverride);
  ASSERT_EQ(bf_acp_probe_agy_compacts("agy", "sess-bf642-p1"), 4u);

  w7_env_set("ANTIGRAVITY_APP_DATA_DIR", ('\0' != acOldAppData[0]) ? acOldAppData : NULL);
  w7_env_set("HOME", ('\0' != acOldHome[0]) ? acOldHome : NULL);
  w7_env_set("USERPROFILE", ('\0' != acOldUserProf[0]) ? acOldUserProf : NULL);
  bf_str_copy(g_stAcpMgr.acDataDir, sizeof(g_stAcpMgr.acDataDir), acOldMgrData);
  (void)dm_fs_rm_rf(acBase);
  printf("  [PASS] TC-BF642-02: AGY probe priority (P1 > P2 cli > P3 legacy > P4 read-only)\n");
  return 0;
}

int main(int argc, char **argv)
{
  size_t uCap = sizeof(g_acSelfExe);
  size_t uLeaked = 0u;

  if ((argc >= 2) && (0 == strcmp(argv[1], "--mock-w7")))
  {
    return run_mock_w7_server(argc, argv);
  }

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  memset(g_acSelfExe, 0, sizeof(g_acSelfExe));
  if (DM_OK != dm_exepath(g_acSelfExe, &uCap))
  {
    (void)snprintf(g_acSelfExe, sizeof(g_acSelfExe), "%s", argv[0]);
  }

  if (0 != test_w7_part_a_residency_lru_and_sweep())
  {
    return 1;
  }
  if (0 != test_w7_256_slots_lru_and_pool_list_guard())
  {
    return 1;
  }
  if (0 != test_w7_part_b_slot_matching())
  {
    return 1;
  }
  if (0 != test_w7_session_tokens_lifecycle())
  {
    return 1;
  }
  if (0 != test_w7_part_c_usage_schema_v2())
  {
    return 1;
  }
  if (0 != test_w75_bf576_bf578_p2_and_handoff())
  {
    return 1;
  }
  if (0 != test_w81_bf591_handoff_no_aborted_defenses())
  {
    return 1;
  }
  if (0 != test_bf642_agy_probe_priority())
  {
    return 1;
  }

  run_loop_ms(60u);
  (void)dm_loop_close(dm_default_loop());
  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] test_api_agent_acp_w7 leaked %zu bytes\n", uLeaked);
    return 1;
  }
  printf("[PASS] test_api_agent_acp_w7 ALL OK (leaked=0 bytes)\n");
  return 0;
}
