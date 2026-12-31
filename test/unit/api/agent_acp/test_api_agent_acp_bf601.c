/**
 ******************************************************************************
 * @file    test_api_agent_acp_bf601.c
 * @brief   BF-601 AGY 进程分组 launch_fp 去裸 restrict 与 MCP Profile 显式 4 级
 *          优先级专项 L1 单元测试（覆盖 TC-BF601-01/02/03 全集 + 0 字节泄漏）。
 ******************************************************************************
 */

#include <dm.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp.h"
#include "common/bf_common_util.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "svc/proc/bf_svc_proc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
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
      fprintf(stderr, "[FAIL] %s:%d: %s (\"%s\") != %s (\"%s\")\n", __FILE__, __LINE__, #a,        \
              (NULL != _sa) ? _sa : "(null)", #b, (NULL != _sb) ? _sb : "(null)");                 \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static void setup_shared_proc_table(const char *pcVendor, const char *pcEnvFp,
                                    const char *pcLaunchFp)
{
  uint32 u32I = 0u;
  bf_acp_proc_st *pstProc = &g_stAcpMgr.astProcs[0];

  memset(g_stAcpMgr.astProcs, 0, sizeof(g_stAcpMgr.astProcs));
  memset(g_stAcpMgr.astSlots, 0, sizeof(g_stAcpMgr.astSlots));

  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->bSharedMux = DM_TRUE;
  pstProc->bRealProc = DM_FALSE;
  pstProc->hProc = BF_PROC_H_INVALID;
  pstProc->u32AttachedSlots = 1u;
  pstProc->bSkipPerms = DM_FALSE;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), pcVendor);
  bf_str_copy(pstProc->acEnvFp, sizeof(pstProc->acEnvFp), pcEnvFp);
  bf_str_copy(pstProc->acLaunchFp, sizeof(pstProc->acLaunchFp), pcLaunchFp);
  bf_str_copy(pstProc->acMcpProfile, sizeof(pstProc->acMcpProfile), "code");

  /* 占满其余进程槽，确保未命中复用时安全返回 BF_PROC_E_FULL 而不拉起真实子进程 */
  for (u32I = 1u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    g_stAcpMgr.astProcs[u32I].bUsed = DM_TRUE;
    g_stAcpMgr.astProcs[u32I].u32ProcID = u32I + 1u;
    g_stAcpMgr.astProcs[u32I].u32Gen = 1u;
    g_stAcpMgr.astProcs[u32I].eState = BF_ACP_ST_STARTING;
    g_stAcpMgr.astProcs[u32I].hProc = BF_PROC_H_INVALID;
    bf_str_copy(g_stAcpMgr.astProcs[u32I].acVendor, sizeof(g_stAcpMgr.astProcs[u32I].acVendor),
                "dummy");
  }
}

/* ========================================================================== */
/* TC-BF601-01: AGY/Claude restrict 翻转同指纹复用共享进程，槽级翻转仍重建      */
/* ========================================================================== */

static int test_tc_bf601_01_agy_claude_shared_proc(void)
{
  bf_acp_cmd_spec_st stCmd;
  bf_acp_spawn_req_st stReq;
  bf_acp_proc_st *pstGot = NULL;
  bf_acp_slot_st *pstSlot = NULL;
  char acFpAgy0[65];
  char acFpAgy1[65];
  char acFpClaude0[65];
  char acFpClaude1[65];

  memset(&stCmd, 0, sizeof(stCmd));
  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "agy");
  bf_str_copy(stCmd.acPermMode, sizeof(stCmd.acPermMode), "default");
  bf_str_copy(stCmd.acModel, sizeof(stCmd.acModel), "gemini-3");
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/agy", "", DM_FALSE, "code", acFpAgy0);
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/agy", "", DM_TRUE, "code", acFpAgy1);
  ASSERT_EQ(strlen(acFpAgy0), 64u);
  ASSERT_EQ(strlen(acFpAgy1), 64u);
  ASSERT_STR_EQ(acFpAgy0, acFpAgy1);

  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "claude");
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/claude", "", DM_FALSE, "code", acFpClaude0);
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/claude", "", DM_TRUE, "code", acFpClaude1);
  ASSERT_EQ(strlen(acFpClaude0), 64u);
  ASSERT_STR_EQ(acFpClaude0, acFpClaude1);

  /* 2. 主控 (restrict=1) 复用普通岗 (restrict=0) 的 READY 共享 agy 进程 */
  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "agy");
  setup_shared_proc_table("agy", "env_bf601", acFpAgy0);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcEnvFp = "env_bf601";
  stReq.pcCwd = "/bf601_cwd";
  stReq.i64ProjID = 601;
  stReq.i64BotID = 86861;
  stReq.i64ConvID = 98001;
  stReq.bRestrictSubagents = DM_TRUE;

  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/agy", acFpAgy1, &pstGot), DM_OK);
  ASSERT_TRUE(NULL != pstGot);
  ASSERT_EQ(pstGot->u32ProcID, 1u);
  ASSERT_EQ(pstGot->u32AttachedSlots, 2u);

  /* 3. 同一 Bot 的 bRestrictSubagents FALSE -> TRUE 翻转时，槽级仍须拒绝复用以重建 L0 meta */
  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64ProjID = 601;
  pstSlot->i64BotID = 86861;
  pstSlot->i64ConvID = 98001;
  pstSlot->bSkipPerms = DM_FALSE;
  pstSlot->bRestrictSubagents = DM_FALSE;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_str_copy(pstSlot->acEnvFp, sizeof(pstSlot->acEnvFp), "env_bf601");
  bf_str_copy(pstSlot->acLaunchFp, sizeof(pstSlot->acLaunchFp), acFpAgy0);
  bf_str_copy(pstSlot->acPermMode, sizeof(pstSlot->acPermMode), "default");
  bf_str_copy(pstSlot->acModel, sizeof(pstSlot->acModel), "gemini-3");
  bf_str_copy(pstSlot->acCwd, sizeof(pstSlot->acCwd), "/bf601_cwd");

  stReq.bRestrictSubagents = DM_FALSE;
  ASSERT_EQ(bf_acp__slot_matches_key(pstSlot, &stCmd, &stReq, acFpAgy0), DM_TRUE);
  stReq.bRestrictSubagents = DM_TRUE;
  ASSERT_EQ(bf_acp__slot_matches_key(pstSlot, &stCmd, &stReq, acFpAgy1), DM_FALSE);

  memset(g_stAcpMgr.astProcs, 0, sizeof(g_stAcpMgr.astProcs));
  memset(g_stAcpMgr.astSlots, 0, sizeof(g_stAcpMgr.astSlots));
  printf("[PASS] TC-BF601-01 agy/claude shared proc & slot restrict boundary\n");
  return 0;
}

/* ========================================================================== */
/* TC-BF601-02: Boss S1224-013824 (20:10) Codex 单进程收敛 / OpenCode 保持分进程 */
/* ========================================================================== */

static int test_tc_bf601_02_codex_opencode_split_proc(void)
{
  bf_acp_cmd_spec_st stCmd;
  bf_acp_spawn_req_st stReq;
  bf_acp_proc_st *pstGot = NULL;
  char acFpCodex0[65];
  char acFpCodex1[65];
  char acFpCodex0Dup[65];
  char acFpOc0[65];
  char acFpOc1[65];

  /* Boss S1224-013824 (20:10): codex 恒定追加 multi_agent=false 并忽略 mcp_profile，
   * 无论 bRestrictSubagents 取值均保持同一 acLaunchFp 并复用同一共享进程 */
  memset(&stCmd, 0, sizeof(stCmd));
  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "codex");
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/codex", "", DM_FALSE, "code", acFpCodex0);
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/codex", "", DM_TRUE, "code", acFpCodex1);
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/codex", "", DM_FALSE, "code", acFpCodex0Dup);
  ASSERT_EQ(strlen(acFpCodex0), 64u);
  ASSERT_EQ(strlen(acFpCodex1), 64u);
  ASSERT_STR_EQ(acFpCodex0, acFpCodex1);
  ASSERT_STR_EQ(acFpCodex0, acFpCodex0Dup);

  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "codex");
  setup_shared_proc_table("codex", "env_codex", acFpCodex0);
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "codex";
  stReq.pcEnvFp = "env_codex";
  stReq.i64ProjID = 601;
  stReq.i64BotID = 86861;
  stReq.bRestrictSubagents = DM_TRUE;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFpCodex1, &pstGot), DM_OK);
  ASSERT_TRUE(NULL != pstGot);
  ASSERT_EQ(pstGot->u32ProcID, 1u);
  ASSERT_EQ(pstGot->u32AttachedSlots, 2u);

  /* opencode 保持 restrict 异指纹分进程不变 */
  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "opencode");
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/opencode", "", DM_FALSE, "code", acFpOc0);
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/opencode", "", DM_TRUE, "code", acFpOc1);
  ASSERT_EQ(strlen(acFpOc0), 64u);
  ASSERT_TRUE(0 != strcmp(acFpOc0, acFpOc1));

  setup_shared_proc_table("opencode", "env_oc", acFpOc0);
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "opencode";
  stReq.pcEnvFp = "env_oc";
  stReq.i64ProjID = 601;
  stReq.i64BotID = 86861;
  stReq.bRestrictSubagents = DM_TRUE;
  pstGot = NULL;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/opencode", acFpOc1, &pstGot),
            BF_PROC_E_FULL);
  ASSERT_TRUE(NULL == pstGot);
  ASSERT_EQ(g_stAcpMgr.astProcs[0].u32AttachedSlots, 1u);

  memset(g_stAcpMgr.astProcs, 0, sizeof(g_stAcpMgr.astProcs));
  printf("[PASS] TC-BF601-02 codex single-proc converge & opencode restrict split\n");
  return 0;
}

/* ========================================================================== */
/* TC-BF740: Codex 全局单进程收敛 (i64OwnerProjID=0) + env_fp 隔离 + 非 Codex 零影响 */
/* ========================================================================== */

static int test_tc_bf740_codex_single_proc_convergence(void)
{
  bf_acp_cmd_spec_st stCmd;
  bf_acp_spawn_req_st stReq;
  bf_acp_proc_st *pstGot = NULL;
  bf_acp_slot_st *pstSlot = NULL;
  char acFpCode[65];
  char acFpVideo[65];
  char acFpQa[65];
  char acFpRestrict[65];
  char acFpAgyCode[65];
  char acFpAgyQa[65];
  bool_t bCapBlocked = DM_FALSE;

  bf_acp__shard_reset();

  /* (a1) codex 跨 pcMcpProfile ("code"/"video"/"qa") 与 bRestrictSubagents 均得同一 launch_fp */
  memset(&stCmd, 0, sizeof(stCmd));
  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "codex");
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/codex", "", DM_FALSE, "code", acFpCode);
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/codex", "", DM_FALSE, "video", acFpVideo);
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/codex", "", DM_FALSE, "qa", acFpQa);
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/codex", "", DM_TRUE, "qa", acFpRestrict);
  ASSERT_STR_EQ(acFpCode, acFpVideo);
  ASSERT_STR_EQ(acFpCode, acFpQa);
  ASSERT_STR_EQ(acFpCode, acFpRestrict);

  /* (a2) 单 codex 进程 (i64OwnerProjID==0 全局拼车) 在 cancelling 槽、跨项目 (>=5 vs <=4)、>7
   * 槽下全收敛 */
  setup_shared_proc_table("codex", "env_codex_a", acFpCode);
  g_stAcpMgr.astProcs[0].i64OwnerProjID = 0;
  g_stAcpMgr.astProcs[0].u32AttachedSlots = 10u; /* > BF_ACP_DEFAULT_SOFT_MUX_CAP (7) */
  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64ProjID = 701;
  pstSlot->i64BotID = 9001;
  pstSlot->u32ActiveTurns = 1u;
  pstSlot->bCancellingTurn = DM_TRUE;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "codex");

  /* 1) 大项目 (>=5 bots) 复用全局拼车 Proc #1 且保持 i64OwnerProjID == 0 */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "codex";
  stReq.pcEnvFp = "env_codex_a";
  stReq.i64ProjID = 701;
  stReq.i64BotID = 9002;
  stReq.u32ProjActiveBotCount = 6u;
  stReq.pcMcpProfileOpt = "video";
  stReq.bRestrictSubagents = DM_TRUE;
  pstGot = NULL;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFpVideo, &pstGot), DM_OK);
  ASSERT_TRUE(NULL != pstGot);
  ASSERT_EQ(pstGot->u32ProcID, 1u);
  ASSERT_EQ(pstGot->i64OwnerProjID, 0);
  ASSERT_EQ(pstGot->u32AttachedSlots, 11u);

  /* 2) 小项目 (<=4 bots) 与另一大项目 (>=5 bots) 跨项目仍复用同一 Proc #1 且 i64OwnerProjID == 0 */
  stReq.i64ProjID = 702;
  stReq.i64BotID = 9003;
  stReq.u32ProjActiveBotCount = 2u;
  stReq.pcMcpProfileOpt = "qa";
  stReq.bRestrictSubagents = DM_FALSE;
  pstGot = NULL;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFpQa, &pstGot), DM_OK);
  ASSERT_EQ(pstGot->u32ProcID, 1u);
  ASSERT_EQ(pstGot->i64OwnerProjID, 0);
  ASSERT_EQ(pstGot->u32AttachedSlots, 12u);

  stReq.i64ProjID = 703;
  stReq.i64BotID = 9004;
  stReq.u32ProjActiveBotCount = 8u;
  pstGot = NULL;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFpCode, &pstGot), DM_OK);
  ASSERT_EQ(pstGot->u32ProcID, 1u);
  ASSERT_EQ(pstGot->i64OwnerProjID, 0);
  ASSERT_EQ(pstGot->u32AttachedSlots, 13u);

  /* 3) 项目升格触发 bf_acp__shard_mark_proj_slots_migrate 时跳过 codex 槽，不置 bPendingMigrate */
  pstSlot->bPendingMigrate = DM_FALSE;
  bf_acp__shard_mark_proj_slots_migrate(701);
  ASSERT_EQ(pstSlot->bPendingMigrate, DM_FALSE);
  ASSERT_EQ(pstSlot->bUsed, DM_TRUE);

  /* (b) codex 真实 env_fp (proxy/relay) 差异仍严格隔离 */
  stReq.pcEnvFp = "env_codex_proxy_b";
  pstGot = NULL;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFpCode, &pstGot), BF_PROC_E_FULL);
  ASSERT_TRUE(NULL == pstGot);
  ASSERT_EQ(g_stAcpMgr.astProcs[0].u32AttachedSlots, 13u);

  /* (c) 非 Codex (AGY) 保持 mcp_profile、cancelling、soft_cap=7、project-affinity 100% 不变 */
  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "agy");
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/agy", "", DM_FALSE, "code", acFpAgyCode);
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/agy", "", DM_FALSE, "qa", acFpAgyQa);
  ASSERT_TRUE(0 != strcmp(acFpAgyCode, acFpAgyQa));

  /* AGY cancelling 槽拒绝复用 */
  setup_shared_proc_table("agy", "env_agy", acFpAgyCode);
  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64ProjID = 701;
  pstSlot->u32ActiveTurns = 1u;
  pstSlot->bCancellingTurn = DM_TRUE;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcEnvFp = "env_agy";
  stReq.i64ProjID = 701;
  stReq.i64BotID = 9101;
  stReq.u32ProjActiveBotCount = 2u;
  pstGot = NULL;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/agy", acFpAgyCode, &pstGot), BF_PROC_E_FULL);
  ASSERT_TRUE(NULL == pstGot);

  /* AGY 达 soft_cap=7 且有预算时返回 NULL 派生新分片，不跳过 soft_cap */
  pstSlot->bCancellingTurn = DM_FALSE;
  g_stAcpMgr.astProcs[0].u32AttachedSlots = BF_ACP_DEFAULT_SOFT_MUX_CAP;
  memset(&g_stAcpMgr.astProcs[1], 0, sizeof(g_stAcpMgr.astProcs[1]));
  for (uint32 u32I = 2u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    g_stAcpMgr.astProcs[u32I].bUsed = DM_FALSE;
  }
  pstGot =
      bf_acp__shard_try_acquire_proc(&stCmd, &stReq, "env_agy", acFpAgyCode, 0, 64u, &bCapBlocked);
  ASSERT_TRUE(NULL == pstGot);
  ASSERT_EQ(bCapBlocked, DM_FALSE);

  /* AGY 项目升格仍标记 bPendingMigrate */
  bf_acp__shard_mark_proj_slots_migrate(701);
  ASSERT_EQ(pstSlot->bPendingMigrate, DM_TRUE);

  memset(g_stAcpMgr.astProcs, 0, sizeof(g_stAcpMgr.astProcs));
  memset(g_stAcpMgr.astSlots, 0, sizeof(g_stAcpMgr.astSlots));
  bf_acp__shard_reset();
  printf("[PASS] TC-BF740 codex single-proc converge (owner=0), env_fp isolation & non-codex "
         "invariance\n");
  return 0;
}

static void test_env_set(const char *pcKey, const char *pcVal)
{
#ifdef _WIN32
  (void)_putenv_s(pcKey, (NULL != pcVal) ? pcVal : "");
#else
  if (NULL != pcVal)
  {
    (void)setenv(pcKey, pcVal, 1);
  }
  else
  {
    (void)unsetenv(pcKey);
  }
#endif
}

static void test_make_tmp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  (void)bf_test_db_fixture_make_dir(pcTag, pcOut, uCap);
}

static void create_dummy_bin(const char *pcDir, const char *pcName, char *pcPathOut, size_t uCap)
{
  FILE *pf = NULL;
#ifdef _WIN32
  (void)snprintf(pcPathOut, uCap, "%s\\%s.cmd", pcDir, pcName);
#else
  (void)snprintf(pcPathOut, uCap, "%s/%s", pcDir, pcName);
#endif
  pf = fopen(pcPathOut, "wb");
  if (NULL != pf)
  {
#ifdef _WIN32
    (void)fputs("@echo off\r\nexit /b 0\r\n", pf);
#else
    (void)fputs("#!/bin/sh\nexit 0\n", pf);
#endif
    (void)fclose(pf);
#ifndef _WIN32
    (void)chmod(pcPathOut, 0755);
#endif
  }
}

static void setup_hot_hit_slot(bf_acp_slot_st *pstSlot, const bf_acp_cmd_spec_st *pstCmd,
                               const char *pcEnvFp, const char *pcFp, const char *pcProfile,
                               int64 i64ProjID, int64 i64BotID, int64 i64ConvID,
                               const char *pcSessOpt)
{
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->bSharedMux = DM_TRUE;
  pstSlot->i64ProjID = i64ProjID;
  pstSlot->i64BotID = i64BotID;
  pstSlot->i64ConvID = i64ConvID;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), pstCmd->acVendor);
  bf_str_copy(pstSlot->acEnvFp, sizeof(pstSlot->acEnvFp), pcEnvFp);
  bf_str_copy(pstSlot->acLaunchFp, sizeof(pstSlot->acLaunchFp), pcFp);
  bf_str_copy(pstSlot->acMcpProfile, sizeof(pstSlot->acMcpProfile), pcProfile);
  bf_str_copy(pstSlot->acPermMode, sizeof(pstSlot->acPermMode), pstCmd->acPermMode);
  bf_str_copy(pstSlot->acReqPermMode, sizeof(pstSlot->acReqPermMode), pstCmd->acPermMode);
  bf_str_copy(pstSlot->acModel, sizeof(pstSlot->acModel), pstCmd->acModel);
  bf_str_copy(pstSlot->acReqModel, sizeof(pstSlot->acReqModel), pstCmd->acModel);
  if (NULL != pcSessOpt)
  {
    bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), pcSessOpt);
  }
  pstSlot->bSkipPerms = pstCmd->bSkipPerms;
}

static int test_tc_bf740_hot_hit_and_profile_rebind(void)
{
  char acTmpDir[256];
  char acCodexBin[320];
  char acAgyBin[320];
  char acOldPath[4096];
  char acNewPath[4608];
  const char *pcEnvPath = getenv("PATH");
  bf_acp_cmd_req_st stCmdReq;
  bf_acp_cmd_spec_st stCmd;
  bf_acp_spawn_req_st stReq;
  bf_acp_slot_st *pstSlot = NULL;
  char acFp[65];
  uint32 u32SlotID = 0u;
  int iRc = 0;

  test_make_tmp_dir("bf740_hothit", acTmpDir, sizeof(acTmpDir));
  create_dummy_bin(acTmpDir, "codex", acCodexBin, sizeof(acCodexBin));
  create_dummy_bin(acTmpDir, "agy", acAgyBin, sizeof(acAgyBin));

  bf_str_copy(acOldPath, sizeof(acOldPath), (NULL != pcEnvPath) ? pcEnvPath : "");
#ifdef _WIN32
  (void)snprintf(acNewPath, sizeof(acNewPath), "%s;%s", acTmpDir, acOldPath);
#else
  (void)snprintf(acNewPath, sizeof(acNewPath), "%s:%s", acTmpDir, acOldPath);
#endif
  test_env_set("PATH", acNewPath);

  /* 1) codex hot-hit on i64OwnerProjID==0 with u32ProjActiveBotCount>=5: NO migrate thrash */
  memset(&stCmdReq, 0, sizeof(stCmdReq));
  stCmdReq.pcVendor = "codex";
  ASSERT_EQ(bf_acp_build_cmd(&stCmdReq, &stCmd), DM_OK);
  bf_acp__compute_launch_fp_ex(&stCmd, acCodexBin, "", DM_FALSE, "code", acFp);
  setup_shared_proc_table("codex", "env_hot_c", acFp);
  g_stAcpMgr.astProcs[0].i64OwnerProjID = 0;
  pstSlot = &g_stAcpMgr.astSlots[0];
  setup_hot_hit_slot(pstSlot, &stCmd, "env_hot_c", acFp, "code", 701, 9201, 5001, "sess_c1");

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "codex";
  stReq.pcEnvFp = "env_hot_c";
  stReq.i64ProjID = 701;
  stReq.i64BotID = 9201;
  stReq.i64ConvID = 5001;
  stReq.u32ProjActiveBotCount = 6u;
  stReq.pcMcpProfileOpt = "code";
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32SlotID), DM_OK);
  ASSERT_EQ(u32SlotID, 1u);
  ASSERT_EQ(pstSlot->bUsed, DM_TRUE);
  ASSERT_EQ(pstSlot->bPendingMigrate, DM_FALSE);
  ASSERT_EQ(g_stAcpMgr.astProcs[0].i64OwnerProjID, 0);

  /* 2) P1.1: slot_matches_key rejects qa vs code & code vs qa */
  bf_str_copy(pstSlot->acMcpProfile, sizeof(pstSlot->acMcpProfile), "qa");
  stReq.pcMcpProfileOpt = "code";
  ASSERT_EQ(bf_acp__slot_matches_key(pstSlot, &stCmd, &stReq, acFp), DM_FALSE);
  bf_str_copy(pstSlot->acMcpProfile, sizeof(pstSlot->acMcpProfile), "code");
  stReq.pcMcpProfileOpt = "qa";
  ASSERT_EQ(bf_acp__slot_matches_key(pstSlot, &stCmd, &stReq, acFp), DM_FALSE);

  /* 3) P1.1 bidirectional rebind: qa->code AND code->qa drain idle stale slot & reuse SAME proc #1
   */
  bf_str_copy(pstSlot->acMcpProfile, sizeof(pstSlot->acMcpProfile), "qa");
  g_stAcpMgr.astProcs[0].eState = BF_ACP_ST_HANDSHAKING; /* stop before stdio write on fake proc */
  pstSlot->eState = BF_ACP_ST_READY;
  stReq.pcMcpProfileOpt = "code";
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32SlotID), DM_OK);
  ASSERT_EQ(u32SlotID, 1u); /* drained slot 1 and reused cleanly with 0 stale-slot leak */
  ASSERT_EQ(g_stAcpMgr.astProcs[0].u32AttachedSlots, 1u);
  ASSERT_STR_EQ(g_stAcpMgr.astSlots[0].acMcpProfile, "code");
  ASSERT_STR_EQ(g_stAcpMgr.astSlots[0].acWantedResumeSessID, "sess_c1");

  /* Reverse direction: code -> qa */
  g_stAcpMgr.astSlots[0].eState = BF_ACP_ST_READY;
  bf_str_copy(g_stAcpMgr.astSlots[0].acNativeSessID, sizeof(g_stAcpMgr.astSlots[0].acNativeSessID),
              "sess_c2");
  stReq.pcMcpProfileOpt = "qa";
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32SlotID), DM_OK);
  ASSERT_EQ(u32SlotID, 1u);
  ASSERT_EQ(g_stAcpMgr.astProcs[0].u32AttachedSlots, 1u);
  ASSERT_STR_EQ(g_stAcpMgr.astSlots[0].acMcpProfile, "qa");
  ASSERT_STR_EQ(g_stAcpMgr.astSlots[0].acWantedResumeSessID, "sess_c2");

  /* Busy slot on profile change still returns DM_BUSY without draining */
  g_stAcpMgr.astSlots[0].eState = BF_ACP_ST_READY;
  g_stAcpMgr.astSlots[0].u32ActiveTurns = 1u;
  stReq.pcMcpProfileOpt = "code";
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32SlotID), DM_BUSY);
  ASSERT_STR_EQ(g_stAcpMgr.astSlots[0].acMcpProfile, "qa");

  /* 4) agy hot-hit on i64OwnerProjID==0 with u32ProjActiveBotCount>=5: STILL drains for migrate */
  memset(&stCmdReq, 0, sizeof(stCmdReq));
  stCmdReq.pcVendor = "agy";
  ASSERT_EQ(bf_acp_build_cmd(&stCmdReq, &stCmd), DM_OK);
  bf_acp__compute_launch_fp_ex(&stCmd, acAgyBin, "", DM_FALSE, "code", acFp);
  setup_shared_proc_table("agy", "env_hot_a", acFp);
  g_stAcpMgr.astProcs[0].i64OwnerProjID = 0;
  g_stAcpMgr.astProcs[0].u32AttachedSlots = 65u;
  pstSlot = &g_stAcpMgr.astSlots[0];
  setup_hot_hit_slot(pstSlot, &stCmd, "env_hot_a", acFp, "code", 701, 9202, 5002, NULL);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcEnvFp = "env_hot_a";
  stReq.i64ProjID = 701;
  stReq.i64BotID = 9202;
  stReq.i64ConvID = 5002;
  stReq.u32ProjActiveBotCount = 6u;
  iRc = bf_acp_acquire_slot(&stReq, &u32SlotID);
  ASSERT_EQ(iRc, BF_PROC_E_FULL);
  ASSERT_EQ(pstSlot->bUsed, DM_FALSE);

  test_env_set("PATH", acOldPath);
  (void)remove(acCodexBin);
  (void)remove(acAgyBin);
#ifndef _WIN32
  (void)rmdir(acTmpDir);
#else
  (void)_rmdir(acTmpDir);
#endif
  memset(g_stAcpMgr.astProcs, 0, sizeof(g_stAcpMgr.astProcs));
  memset(g_stAcpMgr.astSlots, 0, sizeof(g_stAcpMgr.astSlots));
  bf_acp__shard_reset();
  printf("[PASS] TC-BF740 hot-hit, bidirectional profile rebind & Windows-portable PATH fixture\n");
  return 0;
}

static int test_tc_bf740_codex_per_thread_mcp_toml(void)
{
  char acCodexHome[256];
  char acTomlPath[320];
  char acOldHome[512];
  const char *pcOldHome = getenv("CODEX_HOME");
  bool_t bHadHome = (NULL != pcOldHome) ? DM_TRUE : DM_FALSE;
  FILE *pf = NULL;
  bf_acp_slot_st stSlot;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32Emitted = 0u;

  bf_str_copy(acOldHome, sizeof(acOldHome), (NULL != pcOldHome) ? pcOldHome : "");
  test_make_tmp_dir("bf740_codex_home", acCodexHome, sizeof(acCodexHome));
#ifdef _WIN32
  (void)snprintf(acTomlPath, sizeof(acTomlPath), "%s\\config.toml", acCodexHome);
#else
  (void)snprintf(acTomlPath, sizeof(acTomlPath), "%s/config.toml", acCodexHome);
#endif
  pf = fopen(acTomlPath, "wb");
  ASSERT_TRUE(NULL != pf);
  (void)fputs("[mcp_servers.playwright]\ncommand = \"npx\"\n"
              "[mcp_servers.blender]\ncommand = \"uvx\"\n"
              "[mcp_servers.dao]\ncommand = \"dao\"\n",
              pf);
  (void)fclose(pf);
  test_env_set("CODEX_HOME", acCodexHome);

  memset(&stSlot, 0, sizeof(stSlot));
  bf_str_copy(stSlot.acVendor, sizeof(stSlot.acVendor), "codex");

  /* T4-ISS-07: legacy hardcoded bypass removed — code disables unbound playwright, blender & dao */
  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "code");
  ASSERT_EQ(
      bf_acp__mcp_profile_append_codex_thread_disables(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted),
      DM_OK);
  ASSERT_EQ(u32Emitted, 3u);
  ASSERT_TRUE(NULL != strstr(pcBuf, "\"playwright\":{\"enabled\":false}"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "\"blender\":{\"enabled\":false}"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "\"dao\":{\"enabled\":false}"));
  dm_free_tag(pcBuf);
  pcBuf = NULL;
  uLen = 0u;
  uCap = 0u;
  u32Emitted = 0u;

  /* minimal: also disables unbound playwright, blender & dao (0 widening) */
  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "minimal");
  ASSERT_EQ(
      bf_acp__mcp_profile_append_codex_thread_disables(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted),
      DM_OK);
  ASSERT_EQ(u32Emitted, 3u);
  ASSERT_TRUE(NULL != strstr(pcBuf, "\"playwright\":{\"enabled\":false}"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "\"blender\":{\"enabled\":false}"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "\"dao\":{\"enabled\":false}"));
  dm_free_tag(pcBuf);
  pcBuf = NULL;
  uLen = 0u;
  uCap = 0u;
  u32Emitted = 0u;

  /* qa: preserves TOML playwright, disables blender & unbound dao */
  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "qa");
  ASSERT_EQ(
      bf_acp__mcp_profile_append_codex_thread_disables(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted),
      DM_OK);
  ASSERT_EQ(u32Emitted, 2u);
  ASSERT_TRUE(NULL == strstr(pcBuf, "\"playwright\""));
  ASSERT_TRUE(NULL != strstr(pcBuf, "\"blender\":{\"enabled\":false}"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "\"dao\":{\"enabled\":false}"));
  dm_free_tag(pcBuf);
  pcBuf = NULL;
  uLen = 0u;
  uCap = 0u;
  u32Emitted = 0u;

  /* creative & all: preserve BOTH blender & playwright (0 disables) */
  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "creative");
  ASSERT_EQ(
      bf_acp__mcp_profile_append_codex_thread_disables(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted),
      DM_OK);
  ASSERT_EQ(u32Emitted, 0u);
  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "all");
  ASSERT_EQ(
      bf_acp__mcp_profile_append_codex_thread_disables(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted),
      DM_OK);
  ASSERT_EQ(u32Emitted, 0u);

  /* Dedup: already-emitted catalog key ("playwright") is NOT overwritten with enabled:false */
  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "code");
  ASSERT_EQ(bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, "\"playwright\":{\"command\":\"npx\"}"),
            DM_OK);
  u32Emitted = 1u;
  ASSERT_EQ(
      bf_acp__mcp_profile_append_codex_thread_disables(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted),
      DM_OK);
  ASSERT_EQ(u32Emitted, 3u);
  ASSERT_TRUE(NULL == strstr(pcBuf, "\"playwright\":{\"enabled\":false}"));
  ASSERT_TRUE(NULL != strstr(pcBuf, ",\"blender\":{\"enabled\":false}"));
  ASSERT_TRUE(NULL != strstr(pcBuf, ",\"dao\":{\"enabled\":false}"));
  dm_free_tag(pcBuf);

  test_env_set("CODEX_HOME", (DM_TRUE == bHadHome) ? acOldHome : NULL);
  (void)remove(acTomlPath);
#ifndef _WIN32
  (void)rmdir(acCodexHome);
#else
  (void)_rmdir(acCodexHome);
#endif
  printf(
      "[PASS] TC-BF740 per-thread Codex TOML MCP disables (code/minimal/qa/creative/all+dedup)\n");
  return 0;
}

static int test_tc_bf740_single_shard_saturation_and_congestion(void)
{
  bf_acp_cmd_spec_st stCmd;
  bf_acp_spawn_req_st stReq;
  bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[0];
  bf_acp_proc_st *pstGot = NULL;
  char acFp[65];
  bool_t bBlocked = DM_FALSE;
  uint32 u32I = 0u;

  bf_acp__shard_reset();
  memset(&stCmd, 0, sizeof(stCmd));
  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "codex");
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/codex", "", DM_FALSE, "code", acFp);

  /* Leave procs 1..15 FREE so spawning a 2nd proc WOULD be allowed if max_shards > 1! */
  memset(g_stAcpMgr.astProcs, 0, sizeof(g_stAcpMgr.astProcs));
  memset(g_stAcpMgr.astSlots, 0, sizeof(g_stAcpMgr.astSlots));
  pstP->bUsed = DM_TRUE;
  pstP->u32ProcID = 1u;
  pstP->u32Gen = 1u;
  pstP->eState = BF_ACP_ST_READY;
  pstP->bSharedMux = DM_TRUE;
  pstP->hProc = BF_PROC_H_INVALID;
  pstP->i64OwnerProjID = 0;
  bf_str_copy(pstP->acVendor, sizeof(pstP->acVendor), "codex");
  bf_str_copy(pstP->acEnvFp, sizeof(pstP->acEnvFp), "env_sat");
  bf_str_copy(pstP->acLaunchFp, sizeof(pstP->acLaunchFp), acFp);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "codex";
  stReq.pcEnvFp = "env_sat";
  stReq.i64ProjID = 701;
  stReq.i64BotID = 9300;

  /* Case 1: attached=63 active=63 congested=0 -> reuses proc #1 (reuse=1, capBlocked=0) */
  pstP->u32AttachedSlots = 63u;
  pstP->bWriteCongested = DM_FALSE;
  for (u32I = 0u; u32I < 63u; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    pstS->bUsed = DM_TRUE;
    pstS->u32SlotID = u32I + 1u;
    pstS->u32Gen = 1u;
    pstS->u32ProcID = 1u;
    pstS->u32ProcGen = 1u;
    pstS->eState = BF_ACP_ST_READY;
    pstS->u32ActiveTurns = 1u;
    bf_str_copy(pstS->acVendor, sizeof(pstS->acVendor), "codex");
  }
  pstGot = bf_acp__shard_try_acquire_proc(&stCmd, &stReq, "env_sat", acFp, 0, 64u, &bBlocked);
  ASSERT_TRUE(pstGot == pstP);
  ASSERT_EQ(bBlocked, DM_FALSE);
  ASSERT_EQ(pstP->u32AttachedSlots, 64u);

  /* Case 2: attached=64 (63 active + 1 idle, with 1 cancelling slot) -> Stage 4 LRU reclaims idle
   */
  g_stAcpMgr.astSlots[0].bCancellingTurn = DM_TRUE;
  g_stAcpMgr.astSlots[63].bUsed = DM_TRUE;
  g_stAcpMgr.astSlots[63].u32SlotID = 64u;
  g_stAcpMgr.astSlots[63].u32Gen = 1u;
  g_stAcpMgr.astSlots[63].u32ProcID = 1u;
  g_stAcpMgr.astSlots[63].u32ProcGen = 1u;
  g_stAcpMgr.astSlots[63].eState = BF_ACP_ST_READY;
  g_stAcpMgr.astSlots[63].u32ActiveTurns = 0u;
  g_stAcpMgr.astSlots[63].u64LastActiveMonoMs = 1u;
  bf_str_copy(g_stAcpMgr.astSlots[63].acVendor, sizeof(g_stAcpMgr.astSlots[63].acVendor), "codex");
  pstGot = bf_acp__shard_try_acquire_proc(&stCmd, &stReq, "env_sat", acFp, 0, 64u, &bBlocked);
  ASSERT_TRUE(pstGot == pstP);
  ASSERT_EQ(bBlocked, DM_FALSE);
  ASSERT_EQ(g_stAcpMgr.astSlots[63].bUsed, DM_FALSE);
  ASSERT_EQ(pstP->u32AttachedSlots, 64u);

  /* Case 3: attached=64 active=64 congested=0 -> capBlocked=1 (BF_PROC_E_FULL, 0 second proc!) */
  g_stAcpMgr.astSlots[0].bCancellingTurn = DM_FALSE;
  g_stAcpMgr.astSlots[63].bUsed = DM_TRUE;
  g_stAcpMgr.astSlots[63].u32ActiveTurns = 1u;
  pstGot = bf_acp__shard_try_acquire_proc(&stCmd, &stReq, "env_sat", acFp, 0, 64u, &bBlocked);
  ASSERT_TRUE(NULL == pstGot);
  ASSERT_EQ(bBlocked, DM_TRUE);
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFp, &pstGot), BF_PROC_E_FULL);
  ASSERT_TRUE(NULL == pstGot);

  /* Case 4: attached=2 active=2 congested=1 -> capBlocked=1 (0 second proc!), then clears -> reuse
   */
  memset(g_stAcpMgr.astSlots, 0, sizeof(g_stAcpMgr.astSlots));
  pstP->u32AttachedSlots = 2u;
  pstP->bWriteCongested = DM_TRUE;
  for (u32I = 0u; u32I < 2u; u32I++)
  {
    g_stAcpMgr.astSlots[u32I].bUsed = DM_TRUE;
    g_stAcpMgr.astSlots[u32I].u32ProcID = 1u;
    g_stAcpMgr.astSlots[u32I].u32ProcGen = 1u;
    g_stAcpMgr.astSlots[u32I].eState = BF_ACP_ST_READY;
    g_stAcpMgr.astSlots[u32I].u32ActiveTurns = 1u;
  }
  pstGot = bf_acp__shard_try_acquire_proc(&stCmd, &stReq, "env_sat", acFp, 0, 64u, &bBlocked);
  ASSERT_TRUE(NULL == pstGot);
  ASSERT_EQ(bBlocked, DM_TRUE);
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFp, &pstGot), BF_PROC_E_FULL);

  pstP->bWriteCongested = DM_FALSE;
  pstGot = bf_acp__shard_try_acquire_proc(&stCmd, &stReq, "env_sat", acFp, 0, 64u, &bBlocked);
  ASSERT_TRUE(pstGot == pstP);
  ASSERT_EQ(bBlocked, DM_FALSE);

  memset(g_stAcpMgr.astProcs, 0, sizeof(g_stAcpMgr.astProcs));
  memset(g_stAcpMgr.astSlots, 0, sizeof(g_stAcpMgr.astSlots));
  bf_acp__shard_reset();
  printf(
      "[PASS] TC-BF740 codex max_shards=1 saturation (63/64-lru/64-full) & congestion recovery\n");
  return 0;
}

static int test_tc_bf740_guard_conflict_and_truncation(void)
{
  char acOut[512];
  char acSmall[128];
  char acEnv[64];
  char acLong[512];
  char acMany[512];
  char aacArgv[BF_ACP_CMD_ARGS_MAX][256];
  uint32 u32Argc = 0u;
  uint32 u32MandFound = 0u;
  const char *pcP = NULL;
  uint32 u32I = 0u;

  /* 1) Mandatory flags go FIRST and conflicting =true flags are stripped/overridden */
  bf_acp__guard_resolve_launch("codex", DM_FALSE,
                               "-c features.multi_agent=true --foo bar "
                               "--config features.multi_agent_v2=true "
                               "-c=features.multi_agent=true -c \"features.multi_agent_v2=true\"",
                               acOut, sizeof(acOut), acEnv, sizeof(acEnv));
  ASSERT_STR_EQ(acOut, "-c features.multi_agent=false -c features.multi_agent_v2=false --foo bar");

  /* 2) Decoy substring key is preserved after mandatory flags */
  bf_acp__guard_resolve_launch("codex", DM_FALSE, "-c features.multi_agent_extra=true", acOut,
                               sizeof(acOut), acEnv, sizeof(acEnv));
  ASSERT_STR_EQ(acOut, "-c features.multi_agent=false -c features.multi_agent_v2=false "
                       "-c features.multi_agent_extra=true");

  /* 3) Near-cap input NEVER truncates mandatory multi_agent=false flags mid-flag */
  acLong[0] = '\0';
  for (u32I = 0u; u32I < 12u; u32I++)
  {
    size_t uCur = strlen(acLong);
    (void)snprintf(acLong + uCur, sizeof(acLong) - uCur, "%s--opt%u=val", (u32I > 0u) ? " " : "",
                   (unsigned)u32I);
  }
  bf_acp__guard_resolve_launch("codex", DM_FALSE, acLong, acSmall, sizeof(acSmall), acEnv,
                               sizeof(acEnv));
  ASSERT_TRUE(
      0 == strncmp(acSmall, "-c features.multi_agent=false -c features.multi_agent_v2=false", 62u));
  ASSERT_TRUE(strlen(acSmall) < sizeof(acSmall));

  /* 4) P2.1 residual: 1 base arg ("app-server") + 30 optional extra tokens -> argv_count <= 32
   *    AND BOTH mandatory multi_agent=false assignments survive in final argv! */
  acMany[0] = '\0';
  for (u32I = 0u; u32I < 30u; u32I++)
  {
    size_t uCur = strlen(acMany);
    (void)snprintf(acMany + uCur, sizeof(acMany) - uCur, "%s--u%u", (u32I > 0u) ? " " : "",
                   (unsigned)u32I);
  }
  bf_acp__guard_resolve_launch("codex", DM_FALSE, acMany, acOut, sizeof(acOut), acEnv,
                               sizeof(acEnv));
  memset(aacArgv, 0, sizeof(aacArgv));
  bf_str_copy(aacArgv[u32Argc++], sizeof(aacArgv[0]), "app-server");
  pcP = acOut;
  while (('\0' != *pcP) && (u32Argc < BF_ACP_CMD_ARGS_MAX))
  {
    const char *pcStart = NULL;
    size_t uLen = 0u;
    while ((' ' == *pcP) || ('\t' == *pcP))
    {
      pcP++;
    }
    if ('\0' == *pcP)
    {
      break;
    }
    pcStart = pcP;
    while (('\0' != *pcP) && (' ' != *pcP) && ('\t' != *pcP))
    {
      pcP++;
    }
    uLen = (size_t)(pcP - pcStart);
    if (uLen >= sizeof(aacArgv[0]))
    {
      uLen = sizeof(aacArgv[0]) - 1u;
    }
    memcpy(aacArgv[u32Argc], pcStart, uLen);
    aacArgv[u32Argc][uLen] = '\0';
    u32Argc++;
  }
  ASSERT_TRUE(u32Argc <= BF_ACP_CMD_ARGS_MAX);
  for (u32I = 1u; (u32I + 1u) < u32Argc; u32I++)
  {
    if ((0 == strcmp(aacArgv[u32I], "-c")) &&
        ((0 == strcmp(aacArgv[u32I + 1u], "features.multi_agent=false")) ||
         (0 == strcmp(aacArgv[u32I + 1u], "features.multi_agent_v2=false"))))
    {
      u32MandFound++;
    }
  }
  ASSERT_EQ(u32MandFound, 2u);

  printf("[PASS] TC-BF740 guard mandatory-first, conflict override, no truncation & 1+30 argv\n");
  return 0;
}

static int test_tc_bf740_codex_limit1_and_shrink_2_to_1(void)
{
  bf_acp_pool_cfg_st stOrigCfg;
  bf_acp_pool_cfg_st stCfg;
  bf_acp_cmd_spec_st stCmd;
  bf_acp_spawn_req_st stReq;
  bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[0];
  bf_acp_proc_st *pstGot = NULL;
  char acFp[65];
  bool_t bBlocked = DM_FALSE;

  ASSERT_EQ(bf_acp_pool_config_get(&stOrigCfg), DM_OK);
  bf_acp__shard_reset();
  memset(&stCmd, 0, sizeof(stCmd));
  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "codex");
  bf_acp__compute_launch_fp_ex(&stCmd, "/bin/codex", "", DM_FALSE, "code", acFp);

  /* Leave procs 1..15 FREE so spawning a 2nd proc would be visible if admission leaked! */
  memset(g_stAcpMgr.astProcs, 0, sizeof(g_stAcpMgr.astProcs));
  memset(g_stAcpMgr.astSlots, 0, sizeof(g_stAcpMgr.astSlots));
  pstP->bUsed = DM_TRUE;
  pstP->u32ProcID = 1u;
  pstP->u32Gen = 1u;
  pstP->eState = BF_ACP_ST_READY;
  pstP->bSharedMux = DM_TRUE;
  pstP->hProc = BF_PROC_H_INVALID;
  pstP->i64OwnerProjID = 0;
  pstP->u32AttachedSlots = 1u;
  bf_str_copy(pstP->acVendor, sizeof(pstP->acVendor), "codex");
  bf_str_copy(pstP->acEnvFp, sizeof(pstP->acEnvFp), "env_lim1");
  bf_str_copy(pstP->acLaunchFp, sizeof(pstP->acLaunchFp), acFp);

  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "codex";
  stReq.pcEnvFp = "env_lim1";
  stReq.i64ProjID = 701;
  stReq.i64BotID = 9400;

  /* 1) max_sessions=1, 1 active -> BF_PROC_E_FULL (0 second proc, active preserved) */
  stCfg = stOrigCfg;
  stCfg.u32MaxSessions = 1u;
  ASSERT_EQ(bf_acp_pool_config_set(&stCfg), DM_OK);
  g_stAcpMgr.astSlots[0].bUsed = DM_TRUE;
  g_stAcpMgr.astSlots[0].u32SlotID = 1u;
  g_stAcpMgr.astSlots[0].u32Gen = 1u;
  g_stAcpMgr.astSlots[0].u32ProcID = 1u;
  g_stAcpMgr.astSlots[0].u32ProcGen = 1u;
  g_stAcpMgr.astSlots[0].eState = BF_ACP_ST_READY;
  g_stAcpMgr.astSlots[0].u32ActiveTurns = 1u;
  g_stAcpMgr.astSlots[0].u64LastActiveMonoMs = 10u;
  pstGot = NULL;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFp, &pstGot), BF_PROC_E_FULL);
  ASSERT_TRUE(NULL == pstGot);
  ASSERT_EQ(g_stAcpMgr.astProcs[1].bUsed, DM_FALSE);
  ASSERT_EQ(g_stAcpMgr.astSlots[0].bUsed, DM_TRUE);

  /* 2) max_sessions=1, 1 idle -> evicts 1 idle (1->0), attaches new (0->1), reuses SAME proc */
  g_stAcpMgr.astSlots[0].u32ActiveTurns = 0u;
  pstGot = NULL;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFp, &pstGot), DM_OK);
  ASSERT_TRUE(pstGot == pstP);
  ASSERT_EQ(pstP->u32AttachedSlots, 1u);
  ASSERT_EQ(g_stAcpMgr.astSlots[0].bUsed, DM_FALSE);

  /* 3) max_sessions=1, different env_fp -> still isolates (does not reuse proc #1) */
  pstGot = bf_acp__shard_try_acquire_proc(&stCmd, &stReq, "env_lim1_other", acFp, 0, 1u, &bBlocked);
  ASSERT_TRUE(NULL == pstGot);
  ASSERT_EQ(bBlocked, DM_FALSE);

  /* 4) 2->1 shrink with 2 active -> FULL; 1 active + 1 idle -> FULL (never exceeds 1 / no drop) */
  stCfg.u32MaxSessions = 2u;
  ASSERT_EQ(bf_acp_pool_config_set(&stCfg), DM_OK);
  pstP->u32AttachedSlots = 2u;
  memset(&g_stAcpMgr.astSlots[0], 0, sizeof(g_stAcpMgr.astSlots[0]));
  g_stAcpMgr.astSlots[0].bUsed = DM_TRUE;
  g_stAcpMgr.astSlots[0].u32SlotID = 1u;
  g_stAcpMgr.astSlots[0].u32Gen = 1u;
  g_stAcpMgr.astSlots[0].u32ProcID = 1u;
  g_stAcpMgr.astSlots[0].u32ProcGen = 1u;
  g_stAcpMgr.astSlots[0].eState = BF_ACP_ST_READY;
  g_stAcpMgr.astSlots[0].u32ActiveTurns = 1u;
  g_stAcpMgr.astSlots[0].u64LastActiveMonoMs = 10u;
  g_stAcpMgr.astSlots[1] = g_stAcpMgr.astSlots[0];
  g_stAcpMgr.astSlots[1].u32SlotID = 2u;
  g_stAcpMgr.astSlots[1].u64LastActiveMonoMs = 20u;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFp, &pstGot), BF_PROC_E_FULL);

  stCfg.u32MaxSessions = 1u;
  ASSERT_EQ(bf_acp_pool_config_set(&stCfg), DM_OK);
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFp, &pstGot), BF_PROC_E_FULL);

  /* 1 active + 1 idle at 2->1 -> need 2 evictable, only 1 available -> FULL, active untouched */
  g_stAcpMgr.astSlots[1].u32ActiveTurns = 0u;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFp, &pstGot), BF_PROC_E_FULL);
  ASSERT_EQ(g_stAcpMgr.astSlots[0].bUsed, DM_TRUE);
  ASSERT_EQ(g_stAcpMgr.astSlots[1].bUsed, DM_TRUE);
  ASSERT_EQ(pstP->u32AttachedSlots, 2u);

  /* 5) 2->1 shrink with 2 idle -> evicts BOTH idle (2->0), attaches new (0->1 <= 1), SAME proc */
  g_stAcpMgr.astSlots[0].u32ActiveTurns = 0u;
  pstGot = NULL;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFp, &pstGot), DM_OK);
  ASSERT_TRUE(pstGot == pstP);
  ASSERT_EQ(pstP->u32AttachedSlots, 1u);
  ASSERT_EQ(g_stAcpMgr.astSlots[0].bUsed, DM_FALSE);
  ASSERT_EQ(g_stAcpMgr.astSlots[1].bUsed, DM_FALSE);

  /* 6) Expand 1->2 -> Stage 1 reuses SAME proc immediately (1->2) */
  stCfg.u32MaxSessions = 2u;
  ASSERT_EQ(bf_acp_pool_config_set(&stCfg), DM_OK);
  pstGot = NULL;
  ASSERT_EQ(bf_acp__proc_acquire(&stCmd, &stReq, "/bin/codex", acFp, &pstGot), DM_OK);
  ASSERT_TRUE(pstGot == pstP);
  ASSERT_EQ(pstP->u32AttachedSlots, 2u);

  ASSERT_EQ(bf_acp_pool_config_set(&stOrigCfg), DM_OK);
  memset(g_stAcpMgr.astProcs, 0, sizeof(g_stAcpMgr.astProcs));
  memset(g_stAcpMgr.astSlots, 0, sizeof(g_stAcpMgr.astSlots));
  bf_acp__shard_reset();
  printf("[PASS] TC-BF740 codex max_sessions=1 & 2->1->2 multi-slot LRU shrink\n");
  return 0;
}

static void split_argv_like_mux(const char *pcBaseArg, const char *pcExtra,
                                char aacArgv[BF_ACP_CMD_ARGS_MAX][256], uint32 *pu32ArgcOut)
{
  uint32 u32Argc = 0u;
  const char *pcP = pcExtra;

  memset(aacArgv, 0, sizeof(aacArgv[0]) * BF_ACP_CMD_ARGS_MAX);
  bf_str_copy(aacArgv[u32Argc++], sizeof(aacArgv[0]), pcBaseArg);
  while ((NULL != pcP) && ('\0' != *pcP) && (u32Argc < BF_ACP_CMD_ARGS_MAX))
  {
    const char *pcStart = NULL;
    size_t uLen = 0u;
    while ((' ' == *pcP) || ('\t' == *pcP))
    {
      pcP++;
    }
    if ('\0' == *pcP)
    {
      break;
    }
    pcStart = pcP;
    while (('\0' != *pcP) && (' ' != *pcP) && ('\t' != *pcP))
    {
      pcP++;
    }
    uLen = (size_t)(pcP - pcStart);
    if (uLen >= sizeof(aacArgv[0]))
    {
      uLen = sizeof(aacArgv[0]) - 1u;
    }
    memcpy(aacArgv[u32Argc], pcStart, uLen);
    aacArgv[u32Argc][uLen] = '\0';
    u32Argc++;
  }
  *pu32ArgcOut = u32Argc;
}

static int test_tc_bf740_guard_atomic_cfg_pairs(void)
{
  char acOut[512];
  char acMid[68]; /* fits 62B mandatory + " -c" (65B) but NOT " -c k=v" (70B) */
  char acEnv[64];
  char acPairs[512];
  char aacArgv[BF_ACP_CMD_ARGS_MAX][256];
  uint32 u32Argc = 0u;
  uint32 u32MandFound = 0u;
  uint32 u32I = 0u;

  /* 1) QA stop.log P2: 1 base ("app-server") + 15x (-c kN=vN) = 30 optional tokens */
  acPairs[0] = '\0';
  for (u32I = 0u; u32I < 15u; u32I++)
  {
    size_t uCur = strlen(acPairs);
    (void)snprintf(acPairs + uCur, sizeof(acPairs) - uCur, "%s-c k%u=v%u", (u32I > 0u) ? " " : "",
                   (unsigned)u32I, (unsigned)u32I);
  }
  bf_acp__guard_resolve_launch("codex", DM_FALSE, acPairs, acOut, sizeof(acOut), acEnv,
                               sizeof(acEnv));
  split_argv_like_mux("app-server", acOut, aacArgv, &u32Argc);
  ASSERT_TRUE(u32Argc <= BF_ACP_CMD_ARGS_MAX);
  ASSERT_EQ(u32Argc, 31u); /* 1 base + 4 mandatory + 13 full pairs (26) = 31 */
  ASSERT_TRUE(0 != strcmp(aacArgv[u32Argc - 1u], "-c"));
  ASSERT_TRUE(0 != strcmp(aacArgv[u32Argc - 1u], "--config"));
  ASSERT_STR_EQ(aacArgv[u32Argc - 1u], "k12=v12");
  for (u32I = 1u; (u32I + 1u) < u32Argc; u32I++)
  {
    if ((0 == strcmp(aacArgv[u32I], "-c")) &&
        ((0 == strcmp(aacArgv[u32I + 1u], "features.multi_agent=false")) ||
         (0 == strcmp(aacArgv[u32I + 1u], "features.multi_agent_v2=false"))))
    {
      u32MandFound++;
    }
  }
  ASSERT_EQ(u32MandFound, 2u);

  /* 2) Orphan trailing -c and --config are dropped cleanly */
  bf_acp__guard_resolve_launch("codex", DM_FALSE, "--ok -c", acOut, sizeof(acOut), acEnv,
                               sizeof(acEnv));
  ASSERT_STR_EQ(acOut, "-c features.multi_agent=false -c features.multi_agent_v2=false --ok");
  bf_acp__guard_resolve_launch("codex", DM_FALSE, "--ok --config", acOut, sizeof(acOut), acEnv,
                               sizeof(acEnv));
  ASSERT_STR_EQ(acOut, "-c features.multi_agent=false -c features.multi_agent_v2=false --ok");

  /* 3) Byte-cap mid-pair boundary drops the entire pair (zero dangling -c) */
  bf_acp__guard_resolve_launch("codex", DM_FALSE, "-c k=v", acMid, sizeof(acMid), acEnv,
                               sizeof(acEnv));
  ASSERT_STR_EQ(acMid, "-c features.multi_agent=false -c features.multi_agent_v2=false");

  printf("[PASS] TC-BF740 guard atomic -c/--config pairs (15 pairs, orphan, byte-cap mid-pair)\n");
  return 0;
}

static bool_t g_bStopTestExited = DM_FALSE;

static void on_stop_test_exit(dm_in int iStatus, dm_in int iTermSig, dm_io void *pvUser)
{
  (void)iStatus;
  (void)iTermSig;
  (void)pvUser;
  g_bStopTestExited = DM_TRUE;
}

static void bf601_sleep_ms(uint32 u32Ms)
{
#ifdef _WIN32
  Sleep(u32Ms);
#else
  (void)usleep((useconds_t)u32Ms * 1000u);
#endif
}

static int test_tc_bf740_stopping_proc_hold_fail_no_dangling(void)
{
  bf_acp_pool_cfg_st stOrigCfg;
  bf_acp_pool_cfg_st stCfg;
  bf_proc_spawn_opt_st stSpOpt;
  bf_proc_h hReal = BF_PROC_H_INVALID;
  bf_acp_cmd_req_st stCmdReq;
  bf_acp_cmd_spec_st stCmd;
  bf_acp_spawn_req_st stReq;
  bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[0];
  bf_acp_proc_st *pstGot = NULL;
  char acTmpDir[256];
  char acCodexBin[320];
  char acOldPath[4096];
  char acNewPath[4608];
  const char *pcEnvPath = getenv("PATH");
  char acFp[65];
  uint32 u32SlotID = 0u;
  uint32 u32Spin = 0u;
  bool_t bBlocked = DM_FALSE;
#ifdef _WIN32
  const char *apcSleepArgs[] = {"/c", "ping", "-n", "6", "127.0.0.1", NULL};
  const char *pcSleepProg = "cmd.exe";
#else
  const char *apcSleepArgs[] = {"-c", "sleep 5", NULL};
  const char *pcSleepProg = "/bin/sh";
#endif

  ASSERT_EQ(bf_acp_pool_config_get(&stOrigCfg), DM_OK);
  bf_acp__shard_reset();
  test_make_tmp_dir("bf740_stop", acTmpDir, sizeof(acTmpDir));
  create_dummy_bin(acTmpDir, "codex", acCodexBin, sizeof(acCodexBin));
  bf_str_copy(acOldPath, sizeof(acOldPath), (NULL != pcEnvPath) ? pcEnvPath : "");
#ifdef _WIN32
  (void)snprintf(acNewPath, sizeof(acNewPath), "%s;%s", acTmpDir, acOldPath);
#else
  (void)snprintf(acNewPath, sizeof(acNewPath), "%s:%s", acTmpDir, acOldPath);
#endif
  test_env_set("PATH", acNewPath);

  g_bStopTestExited = DM_FALSE;
  memset(&stSpOpt, 0, sizeof(stSpOpt));
  stSpOpt.pcLabel = "bf740-stop-test";
  stSpOpt.pcProgram = pcSleepProg;
  stSpOpt.ppcArgs = apcSleepArgs;
  stSpOpt.u8Kind = (uint8)BF_PROC_OWNED;
  stSpOpt.pfExit = on_stop_test_exit;
  ASSERT_EQ(proc_spawn_managed(&stSpOpt, &hReal), DM_OK);
  ASSERT_TRUE(BF_PROC_H_INVALID != hReal);

  memset(&stCmdReq, 0, sizeof(stCmdReq));
  stCmdReq.pcVendor = "codex";
  ASSERT_EQ(bf_acp_build_cmd(&stCmdReq, &stCmd), DM_OK);
  bf_acp__compute_launch_fp_ex(&stCmd, acCodexBin, "", DM_FALSE, "code", acFp);

  memset(g_stAcpMgr.astProcs, 0, sizeof(g_stAcpMgr.astProcs));
  memset(g_stAcpMgr.astSlots, 0, sizeof(g_stAcpMgr.astSlots));
  pstP->bUsed = DM_TRUE;
  pstP->u32ProcID = 1u;
  pstP->u32Gen = 1u;
  pstP->eState = BF_ACP_ST_READY;
  pstP->bSharedMux = DM_TRUE;
  pstP->bRealProc = DM_TRUE;
  pstP->hProc = hReal;
  pstP->i64OwnerProjID = 0;
  pstP->u32AttachedSlots = 1u;
  bf_str_copy(pstP->acVendor, sizeof(pstP->acVendor), "codex");
  bf_str_copy(pstP->acEnvFp, sizeof(pstP->acEnvFp), "env_stop");
  bf_str_copy(pstP->acLaunchFp, sizeof(pstP->acLaunchFp), acFp);
  setup_hot_hit_slot(&g_stAcpMgr.astSlots[0], &stCmd, "env_stop", acFp, "code", 701, 9501, 5501,
                     "sess_stop");
  g_stAcpMgr.astSlots[0].u64LastActiveMonoMs = 10u;

  /* Transition real svc_proc into STOPPING: proc_hold MUST fail with BF_PROC_E_STOPPING (-201002)
   */
  ASSERT_EQ(proc_stop(hReal), DM_OK);
  ASSERT_EQ(proc_hold(hReal), BF_PROC_E_STOPPING);

  /* 1) QA stop.log exact P1: cap=1 + STOPPING proc -> BF_PROC_E_FULL, 0 dangling HANDSHAKING slot
   */
  stCfg = stOrigCfg;
  stCfg.u32MaxSessions = 1u;
  ASSERT_EQ(bf_acp_pool_config_set(&stCfg), DM_OK);
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "codex";
  stReq.pcEnvFp = "env_stop";
  stReq.i64ProjID = 701;
  stReq.i64BotID = 9502;
  stReq.i64ConvID = 5502;
  ASSERT_EQ(bf_acp_acquire_slot(&stReq, &u32SlotID), BF_PROC_E_FULL);
  ASSERT_EQ(u32SlotID, 0u);
  ASSERT_EQ(g_stAcpMgr.astSlots[1].bUsed, DM_FALSE);
  ASSERT_EQ(g_stAcpMgr.astSlots[0].bUsed, DM_TRUE);
  ASSERT_EQ(pstP->u32AttachedSlots, 1u);

  /* 2) Stage 1 attach path (cap=2, attached=1) on STOPPING proc also fails cleanly without mutating
   */
  stCfg.u32MaxSessions = 2u;
  ASSERT_EQ(bf_acp_pool_config_set(&stCfg), DM_OK);
  pstGot = bf_acp__shard_try_acquire_proc(&stCmd, &stReq, "env_stop", acFp, 0, 2u, &bBlocked);
  ASSERT_TRUE(NULL == pstGot);
  ASSERT_EQ(bBlocked, DM_TRUE);
  ASSERT_EQ(pstP->u32AttachedSlots, 1u);

  /* 3) Let stopping proc finish exiting & teardown -> clean recovery (capBlocked=0) */
  (void)proc_kill(hReal);
  for (u32Spin = 0u; (u32Spin < 50u) && (DM_FALSE == g_bStopTestExited); u32Spin++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf601_sleep_ms(10u);
  }
  memset(g_stAcpMgr.astProcs, 0, sizeof(g_stAcpMgr.astProcs));
  memset(g_stAcpMgr.astSlots, 0, sizeof(g_stAcpMgr.astSlots));
  pstGot = bf_acp__shard_try_acquire_proc(&stCmd, &stReq, "env_stop", acFp, 0, 1u, &bBlocked);
  ASSERT_TRUE(NULL == pstGot);
  ASSERT_EQ(bBlocked, DM_FALSE);

  ASSERT_EQ(bf_acp_pool_config_set(&stOrigCfg), DM_OK);
  test_env_set("PATH", acOldPath);
  (void)remove(acCodexBin);
#ifndef _WIN32
  (void)rmdir(acTmpDir);
#else
  (void)_rmdir(acTmpDir);
#endif
  bf_acp__shard_reset();
  printf("[PASS] TC-BF740 STOPPING proc_hold(-201002) -> BF_PROC_E_FULL, 0 dangling slot & clean "
         "recovery\n");
  return 0;
}

/* ========================================================================== */
/* TC-BF601-03: MCP Profile 显式 4 级优先级与「只读 dao/SKILL.md」零误判        */
/* ========================================================================== */

static int test_tc_bf601_03_mcp_profile_explicit_priority(void)
{
  char acProf[24];
  bf_acp_slot_st stSlot;
  bf_acct_asset_item_st stAssetGlobal;

  bf_acp__mcp_profile_reset_cache();

  /* (1) 自由文本含 "只读"/"冷盲"/"审计"/"视频"/"剪辑" 但无标签 -> 严格解析为 "code" */
  bf_acp__mcp_profile_resolve(601, "只读 dao/SKILL.md 全员+岗位；冷盲审计；视频剪辑", NULL, acProf,
                              sizeof(acProf));
  ASSERT_STR_EQ(acProf, "code");

  /* (2) 项目级缓存设 "minimal" -> 无标签岗位继承 "minimal" */
  bf_acp__mcp_profile_cache_set(601, "proj_bf601", "minimal");
  bf_acp__mcp_profile_resolve(601, "核心C研发（只读 dao/SKILL.md 全员+岗位）", NULL, acProf,
                              sizeof(acProf));
  ASSERT_STR_EQ(acProf, "minimal");

  /* (3) 岗位显式标签（含首尾空白与大小写变体）覆盖项目级缓存；非法标签回落下一级 */
  bf_acp__mcp_profile_resolve(601, "前端与壳层 <mcp_profile:code>", NULL, acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "code");
  bf_acp__mcp_profile_resolve(601, "架构师 <mcp_profile: MINIMAL >", NULL, acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "minimal");
  bf_acp__mcp_profile_resolve(601, "创意岗 <mcp_profile: Creative >", NULL, acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "creative");
  bf_acp__mcp_profile_resolve(601, "非法标签 <mcp_profile:invalid_tier>", NULL, acProf,
                              sizeof(acProf));
  ASSERT_STR_EQ(acProf, "minimal");

  /* (4) 显式入参 pcExplicitOpt 最高优先，覆盖标签与项目级缓存 */
  bf_acp__mcp_profile_resolve(601, "架构师 <mcp_profile:minimal>", "all", acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "all");
  bf_acp__mcp_profile_resolve(601, "架构师 <mcp_profile:minimal>", " ALL ", acProf, sizeof(acProf));
  ASSERT_STR_EQ(acProf, "all");

  bf_acp__mcp_profile_reset_cache();
  bf_acp__mcp_profile_resolve(601, "非法标签 <mcp_profile:invalid_tier>", NULL, acProf,
                              sizeof(acProf));
  ASSERT_STR_EQ(acProf, "code");

  /* (5) BF-639 P0-11A: "code"/"minimal" 严格白名单（仅 botflow/dao）；"qa" 放行浏览器/CUA 工具 */
  memset(&stSlot, 0, sizeof(stSlot));
  memset(&stAssetGlobal, 0, sizeof(stAssetGlobal));
  stSlot.i64ProjID = 601;
  stSlot.i64BotID = 86864;
  stAssetGlobal.u32AssignCount = 0u;

  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "code");
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "botflow"), DM_TRUE);
  /* T4-ISS-07: no hardcoded server bypass; unbound external servers fail closed */
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "dao"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "chrome-devtools"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "playwright"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "cua-driver"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "after-effects"), DM_FALSE);

  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "qa");
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "botflow"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "chrome-devtools"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "playwright"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "cua-driver"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "after-effects"), DM_FALSE);

  bf_str_copy(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "minimal");
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "botflow"), DM_TRUE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "dao"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "chrome-devtools"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "playwright"), DM_FALSE);
  ASSERT_EQ(bf_acp__mcp_profile_allows_asset(&stSlot, &stAssetGlobal, "cua-driver"), DM_FALSE);

  printf("[PASS] TC-BF601-03 mcp_profile 4-level explicit priority & Layer A\n");
  return 0;
}

int main(void)
{
  bf_api_acp_hooks_st stHooks;
  size_t uLeak = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_svc_proc_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stHooks, 0, sizeof(stHooks));
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  iRc |= test_tc_bf601_01_agy_claude_shared_proc();
  iRc |= test_tc_bf601_02_codex_opencode_split_proc();
  iRc |= test_tc_bf601_03_mcp_profile_explicit_priority();
  iRc |= test_tc_bf740_codex_single_proc_convergence();
  iRc |= test_tc_bf740_hot_hit_and_profile_rebind();
  iRc |= test_tc_bf740_codex_per_thread_mcp_toml();
  iRc |= test_tc_bf740_single_shard_saturation_and_congestion();
  iRc |= test_tc_bf740_guard_conflict_and_truncation();
  iRc |= test_tc_bf740_guard_atomic_cfg_pairs();
  iRc |= test_tc_bf740_codex_limit1_and_shrink_2_to_1();
  iRc |= test_tc_bf740_stopping_proc_hold_fail_no_dangling();

  bf_api_acp_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  bf_svc_proc_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  (void)dm_loop_close(dm_default_loop());

  if (0 != iRc)
  {
    return 1;
  }
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    fprintf(stderr, "[FAIL] test_api_agent_acp_bf601 memory leak: %llu bytes\n",
            (unsigned long long)uLeak);
    return 1;
  }
  printf("[OK] test_api_agent_acp_bf601 all passed (leaked_bytes=0)\n");
  return 0;
}
