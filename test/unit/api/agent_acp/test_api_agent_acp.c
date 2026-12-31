/**
 ******************************************************************************
 * @file    test_api_agent_acp.c
 * @brief   L4 四厂商 ACP 适配层全量单元测试：
 *          1. 四厂商(+deepseek)命令行构建、BF-268 agy turbo 防降级与 Codex
 * service_tier/自定义模型；
 *          2. Mock ACP stdio 全流程收发（initialize -> session/new -> session/prompt ->
 * 遥测事件）；
 *          3. BF-255 cap_audio 10MiB / 非法 MIME / cap_audio=false 自动降级 ACP_B_LINK；
 *          4. BF-256 ACP_U_USAGE(size=0) 零 NaN +
 * 全遥测事件解码（COMPACTION/NOTICE/PLAN/MODE/CONFIG）；
 *          5. 原生 /compact 能力探测与降级 handoff_fallback；
 *          6. 进程池按环境+权限档位隔离与 dm_mem_leaked_bytes() == 0。
 ******************************************************************************
 */

#include <dm.h>
#include "../../common/bf_test_db_fixture.h"
#include "../../common/bf_test_rpc_sync.h"
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "biz/chat/bf_biz_chat.h"
#include "common/bf_common_util.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/usage/bf_svc_usage_ext.h"

extern int bf_acp_exec_compact(dm_in uint32 u32SlotID, dm_in int64 i64TurnID,
                               dm_out char *pcModeOut, dm_in size_t uModeCap);
extern int bf_chat_compact_hook_set(dm_in const bf_chat_compact_hook_cfg_st *pstCfg);

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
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

/* ========================================================================== */
/* 自举确定性 Mock ACP stdio JSON-RPC 2.0 服务端（--mock-acp 模式）            */
/* ========================================================================== */

static bool_t acp_test_match_mock_argv0(const char *pcArgv0, bool_t *pbNativeCompact,
                                        bool_t *pbCapAudio, bool_t *pbOpenCodeStyle)
{
  const char *pcSlash1 = NULL;
  const char *pcSlash2 = NULL;
  const char *pcBase = NULL;
  char acName[128];
  size_t uLen = 0u;
  size_t uI = 0u;

  if (NULL != pbOpenCodeStyle)
    *pbOpenCodeStyle = DM_FALSE;
  if ((NULL == pcArgv0) || ('\0' == pcArgv0[0]))
  {
    return DM_FALSE;
  }
  pcSlash1 = strrchr(pcArgv0, '/');
  pcSlash2 = strrchr(pcArgv0, '\\');
  pcBase = pcSlash1;
  if ((NULL != pcSlash2) && ((NULL == pcBase) || (pcSlash2 > pcBase)))
  {
    pcBase = pcSlash2;
  }
  pcBase = (NULL != pcBase) ? (pcBase + 1) : pcArgv0;

  uLen = strlen(pcBase);
  if (uLen >= sizeof(acName))
  {
    uLen = sizeof(acName) - 1u;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    char cCh = pcBase[uI];
    if ((cCh >= 'A') && (cCh <= 'Z'))
    {
      cCh = (char)(cCh + ('a' - 'A'));
    }
    acName[uI] = cCh;
  }
  acName[uLen] = '\0';
  if ((uLen > 4u) && (0 == strcmp(acName + uLen - 4u, ".exe")))
  {
    uLen -= 4u;
    acName[uLen] = '\0';
  }

  if (0 == strcmp(acName, "agy"))
  {
    if (NULL != pbNativeCompact)
      *pbNativeCompact = DM_TRUE;
    if (NULL != pbCapAudio)
      *pbCapAudio = DM_TRUE;
    return DM_TRUE;
  }
  if (0 == strcmp(acName, "claude-agent-acp"))
  {
    if (NULL != pbNativeCompact)
      *pbNativeCompact = DM_FALSE;
    if (NULL != pbCapAudio)
      *pbCapAudio = DM_FALSE;
    return DM_TRUE;
  }
  if (0 == strcmp(acName, "opencode"))
  {
    if (NULL != pbNativeCompact)
      *pbNativeCompact = DM_FALSE;
    if (NULL != pbCapAudio)
      *pbCapAudio = DM_FALSE;
    if (NULL != pbOpenCodeStyle)
      *pbOpenCodeStyle = DM_TRUE;
    return DM_TRUE;
  }
  if ((0 == strcmp(acName, "codex")) || (0 == strcmp(acName, "gemini")) ||
      (0 == strcmp(acName, "dsh")))
  {
    if (NULL != pbNativeCompact)
      *pbNativeCompact = DM_FALSE;
    if (NULL != pbCapAudio)
      *pbCapAudio = DM_TRUE;
    return DM_TRUE;
  }
  return DM_FALSE;
}

static int run_mock_acp_server(int argc, char **argv, int iArgStart, bool_t bInitNativeCompact,
                               bool_t bInitCapAudio, bool_t bInitOpenCodeStyle)
{
  bool_t bNativeCompact = bInitNativeCompact;
  bool_t bSawDangerSkip = DM_FALSE;
  bool_t bCapAudio = bInitCapAudio;
  bool_t bOpenCodeStyle = bInitOpenCodeStyle;
  bool_t bDshGroupedStyle = DM_FALSE;
  uint32 u32SessSeq = 0u;
  char acLine[8192];
  int i = 0;

  (void)setvbuf(stdout, NULL, _IONBF, 0);
  for (i = iArgStart; i < argc; i++)
  {
    if (0 == strcmp(argv[i], "--version"))
    {
      printf("0.2.2-rc.5\n");
      fflush(stdout);
      return 0;
    }
    if (0 == strcmp(argv[i], "--native-compact"))
    {
      bNativeCompact = DM_TRUE;
    }
    else if (0 == strcmp(argv[i], "--no-audio"))
    {
      bCapAudio = DM_FALSE;
    }
    else if (0 == strcmp(argv[i], "--dangerously-skip-permissions"))
    {
      bSawDangerSkip = DM_TRUE;
    }
    else if (0 == strcmp(argv[i], "--opencode-style"))
    {
      bOpenCodeStyle = DM_TRUE;
      bCapAudio = DM_FALSE;
    }
    else if ((0 == strcmp(argv[i], "--dsh-grouped")) || (0 == strcmp(argv[i], "--profile")))
    {
      bDshGroupedStyle = DM_TRUE;
    }
  }

  while (NULL != fgets(acLine, (int)sizeof(acLine), stdin))
  {
    size_t uLen = strlen(acLine);
    dm_json_doc_t *pstDoc = NULL;
    const dm_json_val_t *pstRoot = NULL;
    const char *pcMethod = NULL;
    uint64 u64ID = 0u;
    int iErr = DM_OK;

    while ((uLen > 0u) && (('\n' == acLine[uLen - 1u]) || ('\r' == acLine[uLen - 1u])))
    {
      acLine[--uLen] = '\0';
    }
    if (0u == uLen)
    {
      continue;
    }
    pstDoc = dm_json_read(acLine, uLen, 0u, &iErr);
    if (NULL == pstDoc)
    {
      continue;
    }
    pstRoot = dm_json_doc_root(pstDoc);
    u64ID = dm_json_u64(pstRoot, "/id", 0u);
    pcMethod = dm_json_str(pstRoot, "/method", "");

    if (0 == strcmp(pcMethod, "initialize"))
    {
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"protocolVersion\":1,"
             "\"agentCapabilities\":{\"promptCapabilities\":{\"audio\":%s,\"image\":true,"
             "\"embeddedContext\":true},"
             "\"extraDirs\":true,\"loadSession\":true,\"nativeCompact\":%s}}}\n",
             (unsigned long long)u64ID, (DM_TRUE == bCapAudio) ? "true" : "false",
             (DM_TRUE == bNativeCompact) ? "true" : "false");
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "session/new"))
    {
      u32SessSeq++;
      if (DM_TRUE == bDshGroupedStyle)
      {
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"sess_dsh_%u\","
               "\"configOptions\":["
               "{\"id\":\"model\",\"category\":\"model\","
               "\"currentValue\":\"[\\\"deepseek-official\\\",\\\"deepseek-v4-flash\\\"]\","
               "\"options\":["
               "{\"group\":\"deepseek-official\",\"options\":["
               "{\"value\":\"[\\\"deepseek-official\\\",\\\"deepseek-v4-flash\\\"]\","
               "\"name\":\"deepseek-v4-flash\"}]},"
               "{\"group\":\"deepseek-account\",\"options\":["
               "{\"value\":\"[\\\"deepseek-account\\\",\\\"deepseek-flash\\\"]\","
               "\"name\":\"DeepSeek-V4.1-Flash\"},"
               "{\"value\":\"[\\\"deepseek-account\\\",\\\"deepseek-v4-pro\\\"]\","
               "\"name\":\"DeepSeek-V4-Pro\"}]}]},"
               "{\"id\":\"reasoning_effort\",\"category\":\"thought_level\","
               "\"currentValue\":\"high\","
               "\"options\":[{\"value\":\"off\",\"name\":\"Off\"},"
               "{\"value\":\"low\",\"name\":\"Low\"},"
               "{\"value\":\"high\",\"name\":\"High\"},"
               "{\"value\":\"max\",\"name\":\"Max\"}]}]}}\n",
               (unsigned long long)u64ID, u32SessSeq);
        fflush(stdout);
        dm_json_doc_free(pstDoc);
        continue;
      }
      if (DM_TRUE == bOpenCodeStyle)
      {
        const char *pcCwd = dm_json_str(pstRoot, "/params/cwd", "");
        if ((NULL == pcCwd) || ('\0' == pcCwd[0]) || (0 == strcmp(pcCwd, ".")))
        {
          printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"error\":{\"code\":-32602,"
                 "\"message\":\"Invalid params: cwd must be an absolute path\"}}\n",
                 (unsigned long long)u64ID);
        }
        else
        {
          printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"sess_oc_%u\","
                 "\"models\":null,"
                 "\"configOptions\":["
                 "{\"id\":\"model\",\"category\":\"model\","
                 "\"currentValue\":\"google-ai-plan/gemini-4-neon\","
                 "\"options\":[{\"value\":\"google-ai-plan/gemini-4-neon\","
                 "\"name\":\"Google AI Ultra plan / Gemini 4 Neon\"},"
                 "{\"value\":\"opencode/big-pickle\",\"name\":\"OpenCode Big Pickle\"}]},"
                 "{\"id\":\"effort\",\"category\":\"thought_level\",\"currentValue\":\"medium\","
                 "\"options\":[{\"value\":\"low\",\"name\":\"Low\"},"
                 "{\"value\":\"medium\",\"name\":\"Medium\"},"
                 "{\"value\":\"high\",\"name\":\"High\"},"
                 "{\"value\":\"xhigh\",\"name\":\"XHigh\"}]},"
                 "{\"id\":\"mode\",\"category\":\"mode\",\"currentValue\":\"build\","
                 "\"options\":[{\"value\":\"build\",\"name\":\"Build\"},"
                 "{\"value\":\"plan\",\"name\":\"Plan\"}]}]}}\n",
                 (unsigned long long)u64ID, u32SessSeq);
        }
        fflush(stdout);
        dm_json_doc_free(pstDoc);
        continue;
      }
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"sess_%s_%s_%u\","
             "\"models\":{\"currentModelId\":\"gemini-2.5-pro\","
             "\"availableModels\":[{\"modelId\":\"gemini-2.5-pro\",\"name\":\"Gemini 2.5 Pro\"},"
             "{\"modelId\":\"gemini-4-neon\",\"name\":\"Gemini 4 Neon\"}]},"
             "\"configOptions\":["
             "{\"id\":\"model\",\"category\":\"model\",\"currentValue\":\"gemini-2.5-pro\"},"
             "{\"id\":\"thought_level\",\"category\":\"thought_level\",\"currentValue\":\"medium\","
             "\"options\":[{\"value\":\"low\"},{\"value\":\"medium\"},{\"value\":\"high\"},"
             "{\"value\":\"xhigh\"}]},"
             "{\"id\":\"mode\",\"category\":\"mode\",\"currentValue\":\"default\","
             "\"options\":[{\"value\":\"default\"},{\"value\":\"accept-edits\"},"
             "{\"value\":\"auto\"},{\"value\":\"plan\"}]}]}}\n",
             (unsigned long long)u64ID, (DM_TRUE == bSawDangerSkip) ? "turbo_flag" : "std",
             (DM_TRUE == bNativeCompact) ? "compact" : "plain", u32SessSeq);
      if (DM_TRUE == bNativeCompact)
      {
        printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
               "\"sess_1\",\"update\":{\"sessionUpdate\":\"available_commands_update\","
               "\"availableCommands\":[{\"name\":\"compact\",\"description\":\"Native compact\"},"
               "{\"name\":\"review\",\"description\":\"Review diff\"}]}}}\n");
      }
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "session/prompt"))
    {
      printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
             "\"sess_1\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
             "\"content\":{\"type\":\"text\",\"text\":\"Hello from mock ACP\"}}}}\n");
      printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
             "\"sess_1\",\"update\":{\"sessionUpdate\":\"usage_update\","
             "\"used\":50000,\"size\":200000,\"inputTokens\":50000,\"outputTokens\":1200,"
             "\"cacheReadTokens\":10000,\"costUsd\":0.15,\"outputTps\":45.5,\"ttftMs\":120}}}\n");
      printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
             "\"sess_1\",\"update\":{\"sessionUpdate\":\"usage_update\","
             "\"used\":100,\"size\":0,\"inputTokens\":100,\"outputTokens\":20}}}\n");
      printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
             "\"sess_1\",\"update\":{\"sessionUpdate\":\"compaction_update\",\"phase\":\"start\","
             "\"mode\":\"native\",\"beforeTokens\":50000,\"afterTokens\":12000,"
             "\"summary\":\"Compacted context\"}}}\n");
      printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
             "\"sess_1\",\"update\":{\"sessionUpdate\":\"compaction_chunk\","
             "\"delta\":\" + tail summary\"}}}\n");
      printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
             "\"sess_1\",\"update\":{\"sessionUpdate\":\"notice\",\"level\":\"warn\","
             "\"code\":\"RATE_LIMIT_SOON\",\"message\":\"Approaching quota\"}}}\n");
      printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
             "\"sess_1\",\"update\":{\"sessionUpdate\":\"plan\","
             "\"entries\":[{\"content\":\"Analyze\",\"status\":\"done\"},"
             "{\"content\":\"Patch\",\"status\":\"in_progress\"}]}}}\n");
      printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
             "\"sess_1\",\"update\":{\"sessionUpdate\":\"current_mode_update\","
             "\"currentModeId\":\"acceptEdits\"}}}\n");
      printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
             "\"sess_1\",\"update\":{\"sessionUpdate\":\"config_option_update\","
             "\"model\":\"custom-v2\",\"effort\":\"high\",\"serviceTier\":\"fast\"}}}\n");
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"stopReason\":\"end_turn\"}}\n",
             (unsigned long long)u64ID);
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "session/cancel"))
    {
      dm_json_doc_free(pstDoc);
      break;
    }

    dm_json_doc_free(pstDoc);
  }
  return 0;
}

/* ========================================================================== */
/* 事件循环与测试记录辅助                                                      */
/* ========================================================================== */

static void on_stop_timer(dm_in dm_timer_st *pstTimer)
{
  (void)pstTimer;
  dm_stop(dm_default_loop());
  return;
}

static void run_loop_ms(dm_in uint32 u32Ms)
{
  dm_timer_st stT;
  memset(&stT, 0, sizeof(stT));
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_stop_timer, u32Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_timer_stop(&stT);
  dm_close((dm_handle_st *)&stT, NULL);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  return;
}

typedef struct acp_test_rec
{
  uint32 u32ReadyCalls;
  int iLastReadyRc;
  char acLastSessID[128];
  bf_acp_caps_st stLastCaps;
  uint32 u32TextChunks;
  uint32 u32UsageCount;
  uint32 u32UsageZeroSizeCount;
  uint32 u32LastPctNonZero;
  uint32 u32LastPctZeroSize;
  uint32 u32CompactionCount;
  uint32 u32CompactionChunkCount;
  uint32 u32NoticeCount;
  uint32 u32PlanCount;
  uint32 u32ModeCount;
  uint32 u32ConfigCount;
  uint32 u32CmdUpdateCount;
  uint32 u32TurnDoneCount;
  char acLastMode[32];
  char acLastModel[128];
  char acLastTier[32];
  char acLastPlan[2048];
} acp_test_rec_st;

static void on_acp_ready(dm_in uint32 u32SlotID, dm_in int iRc, dm_in const bf_acp_caps_st *pstCaps,
                         dm_in const char *pcNativeSessID, dm_io void *pvUser)
{
  acp_test_rec_st *pstR = (acp_test_rec_st *)pvUser;
  (void)u32SlotID;
  pstR->u32ReadyCalls++;
  pstR->iLastReadyRc = iRc;
  if (NULL != pstCaps)
  {
    pstR->stLastCaps = *pstCaps;
  }
  if (NULL != pcNativeSessID)
  {
    (void)snprintf(pstR->acLastSessID, sizeof(pstR->acLastSessID), "%s", pcNativeSessID);
  }
  return;
}

static void on_acp_update(dm_in const bf_acp_update_ev_st *pstEv, dm_io void *pvUser)
{
  acp_test_rec_st *pstR = (acp_test_rec_st *)pvUser;
  switch (pstEv->eKind)
  {
  case BF_ACP_U_TEXT_CHUNK:
    pstR->u32TextChunks++;
    break;
  case BF_ACP_U_USAGE:
    pstR->u32UsageCount++;
    if (0u == pstEv->u64ContextWindow)
    {
      pstR->u32UsageZeroSizeCount++;
      pstR->u32LastPctZeroSize = pstEv->u32ContextPct;
    }
    else
    {
      pstR->u32LastPctNonZero = pstEv->u32ContextPct;
    }
    break;
  case BF_ACP_U_COMPACTION:
    pstR->u32CompactionCount++;
    break;
  case BF_ACP_U_COMPACTION_CHUNK:
    pstR->u32CompactionChunkCount++;
    break;
  case BF_ACP_U_NOTICE:
    pstR->u32NoticeCount++;
    break;
  case BF_ACP_U_PLAN:
    pstR->u32PlanCount++;
    (void)snprintf(pstR->acLastPlan, sizeof(pstR->acLastPlan), "%s", pstEv->acPlanJson);
    break;
  case BF_ACP_U_MODE:
    pstR->u32ModeCount++;
    (void)snprintf(pstR->acLastMode, sizeof(pstR->acLastMode), "%s", pstEv->acPermMode);
    break;
  case BF_ACP_U_CONFIG:
    pstR->u32ConfigCount++;
    (void)snprintf(pstR->acLastModel, sizeof(pstR->acLastModel), "%s", pstEv->acModel);
    (void)snprintf(pstR->acLastTier, sizeof(pstR->acLastTier), "%s", pstEv->acServiceTier);
    break;
  case BF_ACP_U_COMMANDS:
    pstR->u32CmdUpdateCount++;
    break;
  case BF_ACP_U_TURN_DONE:
    pstR->u32TurnDoneCount++;
    break;
  default:
    break;
  }
  return;
}

/* ========================================================================== */
/* 用例 1：四厂商命令行构建 + BF-268 agy turbo 防降级 + Codex 特性             */
/* ========================================================================== */

static int test_vendor_cmd_build(void)
{
  bf_acp_cmd_req_st stReq;
  bf_acp_cmd_spec_st stSpec;
  int iRc = DM_OK;

  /* 1. agy turbo（BF-268）：强制 --dangerously-skip-permissions + skip_perms=1，绝不降级 auto */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcPermMode = "turbo";
  iRc = bf_acp_build_cmd(&stReq, &stSpec);
  ASSERT_EQ(iRc, DM_OK);
  ASSERT_STR_EQ(stSpec.acExe, "agy");
  ASSERT_STR_EQ(stSpec.acPermMode, "turbo");
  ASSERT_EQ(stSpec.bSkipPerms, DM_TRUE);
  ASSERT_EQ(stSpec.bHasDangerSkipFlag, DM_TRUE);
  ASSERT_EQ(stSpec.u32ArgCount, 2u);
  ASSERT_STR_EQ(stSpec.aacArgs[0], "acp");
  ASSERT_STR_EQ(stSpec.aacArgs[1], "--dangerously-skip-permissions");

  /* 2. agy default：不带 --dangerously-skip-permissions，skip_perms=0 */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcPermMode = "default";
  iRc = bf_acp_build_cmd(&stReq, &stSpec);
  ASSERT_EQ(iRc, DM_OK);
  ASSERT_EQ(stSpec.bSkipPerms, DM_FALSE);
  ASSERT_EQ(stSpec.bHasDangerSkipFlag, DM_FALSE);
  ASSERT_EQ(stSpec.u32ArgCount, 1u);

  /* 3. claude 传 turbo 必须拒返 DM_INVALID */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "claude";
  stReq.pcPermMode = "turbo";
  ASSERT_EQ(bf_acp_build_cmd(&stReq, &stSpec), DM_INVALID);

  /* 4. claude 合法 bypassPermissions */
  stReq.pcPermMode = "bypassPermissions";
  ASSERT_EQ(bf_acp_build_cmd(&stReq, &stSpec), DM_OK);
  ASSERT_STR_EQ(stSpec.acExe, "claude-agent-acp");
  ASSERT_EQ(stSpec.bSkipPerms, DM_TRUE);

  /* 5. codex 支持 service_tier ("" / default / fast / flex) 与自定义模型 ID */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "codex";
  stReq.pcPermMode = "fullAuto";
  stReq.pcModel = "my-custom-codex-v9";
  stReq.pcServiceTier = "fast";
  ASSERT_EQ(bf_acp_build_cmd(&stReq, &stSpec), DM_OK);
  ASSERT_STR_EQ(stSpec.acExe, "codex");
  ASSERT_EQ(stSpec.u32ArgCount, 1u);
  ASSERT_STR_EQ(stSpec.aacArgs[0], "app-server");
  ASSERT_STR_EQ(stSpec.acModel, "my-custom-codex-v9");
  ASSERT_STR_EQ(stSpec.acServiceTier, "fast");
  ASSERT_EQ(stSpec.bSkipPerms, DM_TRUE);

  stReq.pcServiceTier = "flex";
  ASSERT_EQ(bf_acp_build_cmd(&stReq, &stSpec), DM_OK);
  ASSERT_STR_EQ(stSpec.acServiceTier, "flex");

  stReq.pcServiceTier = "invalid_tier";
  ASSERT_EQ(bf_acp_build_cmd(&stReq, &stSpec), DM_INVALID);

  /* 6. gemini 原生 --experimental-acp */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "gemini";
  stReq.pcPermMode = "yolo";
  ASSERT_EQ(bf_acp_build_cmd(&stReq, &stSpec), DM_OK);
  ASSERT_STR_EQ(stSpec.acExe, "gemini");
  ASSERT_STR_EQ(stSpec.aacArgs[0], "--experimental-acp");
  ASSERT_EQ(stSpec.bSkipPerms, DM_TRUE);

  /* 7. 未知厂商返 BF_CAT_E_VENDOR_UNKNOWN(-215001) */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "unknown_vendor";
  ASSERT_EQ(bf_acp_build_cmd(&stReq, &stSpec), BF_CAT_E_VENDOR_UNKNOWN);

  /* 8. 校验跨平台 argv[0] 基名分派逻辑（兼容 Windows 反斜杠与 .exe 大小写） */
  {
    bool_t bNc = DM_FALSE;
    bool_t bAudio = DM_FALSE;
    bool_t bOc = DM_FALSE;
    ASSERT_EQ(acp_test_match_mock_argv0("C:\\tmp\\bin\\agy.exe", &bNc, &bAudio, &bOc), DM_TRUE);
    ASSERT_EQ(bNc, DM_TRUE);
    ASSERT_EQ(bAudio, DM_TRUE);
    ASSERT_EQ(bOc, DM_FALSE);
    ASSERT_EQ(acp_test_match_mock_argv0("D:/tmp/CLAUDE-AGENT-ACP.EXE", &bNc, &bAudio, &bOc),
              DM_TRUE);
    ASSERT_EQ(bNc, DM_FALSE);
    ASSERT_EQ(bAudio, DM_FALSE);
    ASSERT_EQ(bOc, DM_FALSE);
    ASSERT_EQ(acp_test_match_mock_argv0("/tmp/codex", &bNc, &bAudio, &bOc), DM_TRUE);
    ASSERT_EQ(bNc, DM_FALSE);
    ASSERT_EQ(bAudio, DM_TRUE);
    ASSERT_EQ(bOc, DM_FALSE);
    ASSERT_EQ(acp_test_match_mock_argv0("/tmp/opencode", &bNc, &bAudio, &bOc), DM_TRUE);
    ASSERT_EQ(bNc, DM_FALSE);
    ASSERT_EQ(bAudio, DM_FALSE);
    ASSERT_EQ(bOc, DM_TRUE);
    ASSERT_EQ(acp_test_match_mock_argv0("/tmp/test_api_agent_acp", &bNc, &bAudio, &bOc), DM_FALSE);
  }

  return 0;
}

/* ========================================================================== */
/* 用例 2：BF-255 cap_audio 10MiB / 非法 MIME / cap_audio=false 自动降级       */
/* ========================================================================== */

static int test_cap_audio_downgrade(void)
{
  bf_acp_audio_req_st stReq;
  bf_acp_audio_block_st stBlock;
  static const uint8 s_au8Sample[4] = {'R', 'I', 'F', 'F'};

  /* 1. cap_audio=true + 合法 audio/mpeg + 2 MiB -> ACP_B_AUDIO Base64 直发 */
  memset(&stReq, 0, sizeof(stReq));
  stReq.bCapAudio = DM_TRUE;
  stReq.pcMime = "audio/mpeg";
  stReq.u64SizeBytes = 2u * 1024u * 1024u;
  stReq.pcFilePath = "/work/voice.mp3";
  stReq.pu8RawBytes = s_au8Sample;
  stReq.uRawLen = sizeof(s_au8Sample);
  ASSERT_EQ(bf_acp_build_audio_block(&stReq, &stBlock), DM_OK);
  ASSERT_EQ(stBlock.eBlockKind, BF_ACP_B_AUDIO);
  ASSERT_EQ(stBlock.bDowngraded, DM_FALSE);
  ASSERT_TRUE(NULL != strstr(stBlock.pcJsonBlock, "\"type\":\"audio\""));
  ASSERT_TRUE(NULL != strstr(stBlock.pcJsonBlock, "UklGRg=="));
  bf_acp_audio_block_free(&stBlock);

  /* 2. 超 10 MiB（10MiB + 1B）-> 自动降级 ACP_B_LINK (size_exceeded) */
  stReq.pcMime = "audio/wav";
  stReq.u64SizeBytes = BF_ACP_AUDIO_MAX_BYTES + 1u;
  ASSERT_EQ(bf_acp_build_audio_block(&stReq, &stBlock), DM_OK);
  ASSERT_EQ(stBlock.eBlockKind, BF_ACP_B_LINK);
  ASSERT_EQ(stBlock.bDowngraded, DM_TRUE);
  ASSERT_STR_EQ(stBlock.acReason, "size_exceeded");
  ASSERT_TRUE(NULL != strstr(stBlock.pcJsonBlock, "\"type\":\"resource_link\""));
  bf_acp_audio_block_free(&stBlock);

  /* 3. 非法 MIME -> 自动降级 ACP_B_LINK (unsupported) */
  stReq.pcMime = "application/x-malware";
  stReq.u64SizeBytes = 1024u;
  ASSERT_EQ(bf_acp_build_audio_block(&stReq, &stBlock), DM_OK);
  ASSERT_EQ(stBlock.eBlockKind, BF_ACP_B_LINK);
  ASSERT_EQ(stBlock.bDowngraded, DM_TRUE);
  ASSERT_STR_EQ(stBlock.acReason, "unsupported");
  bf_acp_audio_block_free(&stBlock);

  /* 4. cap_audio=false -> 自动降级 ACP_B_LINK (unsupported) */
  stReq.bCapAudio = DM_FALSE;
  stReq.pcMime = "audio/wav";
  stReq.u64SizeBytes = 1024u;
  ASSERT_EQ(bf_acp_build_audio_block(&stReq, &stBlock), DM_OK);
  ASSERT_EQ(stBlock.eBlockKind, BF_ACP_B_LINK);
  ASSERT_EQ(stBlock.bDowngraded, DM_TRUE);
  ASSERT_STR_EQ(stBlock.acReason, "unsupported");
  bf_acp_audio_block_free(&stBlock);

  return 0;
}

typedef struct acp_test_path_env
{
  char acBinDir[384];
  char *pcOrigPath;
  bool_t bHadOrigPath;
} acp_test_path_env_st;

static void acp_test_tmpdir(char *pcBuf, size_t uCap)
{
  size_t uLen = 0u;
  size_t uTmpCap = uCap;

  if ((NULL == pcBuf) || (0u == uCap))
  {
    return;
  }
  pcBuf[0] = '\0';
  if ((0 != dm_os_tmpdir(pcBuf, &uTmpCap)) || ('\0' == pcBuf[0]))
  {
    (void)snprintf(pcBuf, uCap, ".");
  }
  uLen = strlen(pcBuf);
  while ((uLen > 1u) && (('/' == pcBuf[uLen - 1u]) || ('\\' == pcBuf[uLen - 1u])) &&
         !((3u == uLen) && (':' == pcBuf[1])))
  {
    pcBuf[--uLen] = '\0';
  }
}

static int acp_test_write_wrapper(const char *pcBinDir, const char *pcBinName,
                                  const char *pcSelfExe, const char *pcExtraFlags)
{
#ifdef _WIN32
  char acDst[768];
  char acSrcAlt[768];
  FILE *pfSrc = NULL;
  FILE *pfDst = NULL;
  unsigned char au8Buf[16384];
  size_t uRead = 0u;
  int iN = 0;

  (void)pcExtraFlags;
  iN = snprintf(acDst, sizeof(acDst), "%s/%s.exe", pcBinDir, pcBinName);
  if ((iN <= 0) || ((size_t)iN >= sizeof(acDst)))
  {
    return DM_OVERFLOW;
  }
  pfSrc = fopen(pcSelfExe, "rb");
  if (NULL == pfSrc)
  {
    iN = snprintf(acSrcAlt, sizeof(acSrcAlt), "%s.exe", pcSelfExe);
    if ((iN > 0) && ((size_t)iN < sizeof(acSrcAlt)))
    {
      pfSrc = fopen(acSrcAlt, "rb");
    }
  }
  if (NULL == pfSrc)
  {
    DWORD dwLen = GetModuleFileNameA(NULL, acSrcAlt, (DWORD)sizeof(acSrcAlt));
    if ((dwLen > 0u) && (dwLen < (DWORD)sizeof(acSrcAlt)))
    {
      pfSrc = fopen(acSrcAlt, "rb");
    }
  }
  if (NULL == pfSrc)
  {
    return DM_IO;
  }
  pfDst = fopen(acDst, "wb");
  if (NULL == pfDst)
  {
    (void)fclose(pfSrc);
    return DM_IO;
  }
  while ((uRead = fread(au8Buf, 1u, sizeof(au8Buf), pfSrc)) > 0u)
  {
    if (fwrite(au8Buf, 1u, uRead, pfDst) != uRead)
    {
      (void)fclose(pfDst);
      (void)fclose(pfSrc);
      return DM_IO;
    }
  }
  if (0 != ferror(pfSrc))
  {
    (void)fclose(pfDst);
    (void)fclose(pfSrc);
    return DM_IO;
  }
  if ((0 != fclose(pfDst)) || (0 != fclose(pfSrc)))
  {
    return DM_IO;
  }
  return DM_OK;
#else
  char acPath[768];
  char acScript[2048];
  int iN = 0;

  (void)snprintf(acPath, sizeof(acPath), "%s/%s", pcBinDir, pcBinName);
  if ((NULL != pcExtraFlags) && ('\0' != pcExtraFlags[0]))
  {
    iN = snprintf(acScript, sizeof(acScript), "#!/bin/sh\nexec \"%s\" --mock-acp %s \"$@\"\n",
                  pcSelfExe, pcExtraFlags);
  }
  else
  {
    iN = snprintf(acScript, sizeof(acScript), "#!/bin/sh\nexec \"%s\" --mock-acp \"$@\"\n",
                  pcSelfExe);
  }
  if ((iN <= 0) || ((size_t)iN >= sizeof(acScript)))
  {
    return DM_OVERFLOW;
  }
  return dm_fs_write_atomic(acPath, acScript, (size_t)iN, 0755);
#endif
}

static int acp_test_path_env_setup(acp_test_path_env_st *pstEnv, const char *pcSelfExe)
{
  char acTmp[256];
  size_t uOrigCap = 32768u;
  size_t uOrigLen = uOrigCap;
  char *pcNewPath = NULL;
  size_t uDirLen = 0u;
  size_t uOldLen = 0u;

  memset(pstEnv, 0, sizeof(*pstEnv));
  acp_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(pstEnv->acBinDir, sizeof(pstEnv->acBinDir), "%s/bf_acp_path_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 10000000ull));
  if (DM_OK != dm_fs_mkdir_p(pstEnv->acBinDir, 0755))
  {
    return DM_IO;
  }
  if ((DM_OK != acp_test_write_wrapper(pstEnv->acBinDir, "agy", pcSelfExe, "--native-compact")) ||
      (DM_OK !=
       acp_test_write_wrapper(pstEnv->acBinDir, "claude-agent-acp", pcSelfExe, "--no-audio")) ||
      (DM_OK != acp_test_write_wrapper(pstEnv->acBinDir, "codex", pcSelfExe, "")) ||
      (DM_OK != acp_test_write_wrapper(pstEnv->acBinDir, "gemini", pcSelfExe, "")) ||
      (DM_OK != acp_test_write_wrapper(pstEnv->acBinDir, "dsh", pcSelfExe, "")) ||
      (DM_OK !=
       acp_test_write_wrapper(pstEnv->acBinDir, "opencode", pcSelfExe, "--opencode-style")))
  {
    (void)dm_fs_rm_rf(pstEnv->acBinDir);
    return DM_IO;
  }

  pstEnv->pcOrigPath = (char *)dm_calloc_tag(1u, uOrigCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pstEnv->pcOrigPath)
  {
    (void)dm_fs_rm_rf(pstEnv->acBinDir);
    return DM_ALLOC;
  }
  if (0 == dm_os_getenv("PATH", pstEnv->pcOrigPath, &uOrigLen))
  {
    pstEnv->bHadOrigPath = DM_TRUE;
  }

  uDirLen = strlen(pstEnv->acBinDir);
  uOldLen = (DM_TRUE == pstEnv->bHadOrigPath) ? strlen(pstEnv->pcOrigPath) : 0u;
  pcNewPath = (char *)dm_malloc_tag(uDirLen + 2u + uOldLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcNewPath)
  {
    dm_free_tag(pstEnv->pcOrigPath);
    pstEnv->pcOrigPath = NULL;
    (void)dm_fs_rm_rf(pstEnv->acBinDir);
    return DM_ALLOC;
  }
  memcpy(pcNewPath, pstEnv->acBinDir, uDirLen);
  if (uOldLen > 0u)
  {
#ifdef _WIN32
    pcNewPath[uDirLen] = ';';
#else
    pcNewPath[uDirLen] = ':';
#endif
    memcpy(pcNewPath + uDirLen + 1u, pstEnv->pcOrigPath, uOldLen);
    pcNewPath[uDirLen + 1u + uOldLen] = '\0';
  }
  else
  {
    pcNewPath[uDirLen] = '\0';
  }
  (void)dm_os_setenv("PATH", pcNewPath);
  dm_free_tag(pcNewPath);
  return DM_OK;
}

static acp_test_path_env_st *g_pstActivePathEnv = NULL;
static char g_acActiveDataDir[384];

static void acp_test_path_env_teardown(acp_test_path_env_st *pstEnv)
{
  if (g_pstActivePathEnv == pstEnv)
  {
    g_pstActivePathEnv = NULL;
  }
  if (DM_TRUE == pstEnv->bHadOrigPath)
  {
    (void)dm_os_setenv("PATH", pstEnv->pcOrigPath);
  }
  else
  {
    (void)dm_os_unsetenv("PATH");
  }
  if (NULL != pstEnv->pcOrigPath)
  {
    dm_free_tag(pstEnv->pcOrigPath);
    pstEnv->pcOrigPath = NULL;
  }
  if ('\0' != pstEnv->acBinDir[0])
  {
#ifdef _WIN32
    int iTry = 0;
    for (iTry = 0; iTry < 20; iTry++)
    {
      if (DM_OK == dm_fs_rm_rf(pstEnv->acBinDir))
      {
        break;
      }
      Sleep(25u);
    }
#else
    (void)dm_fs_rm_rf(pstEnv->acBinDir);
#endif
    pstEnv->acBinDir[0] = '\0';
  }
}

static void acp_test_atexit_cleanup(void)
{
  if (NULL != g_pstActivePathEnv)
  {
    acp_test_path_env_teardown(g_pstActivePathEnv);
  }
  if ('\0' != g_acActiveDataDir[0])
  {
    (void)dm_fs_rm_rf(g_acActiveDataDir);
    g_acActiveDataDir[0] = '\0';
  }
}

typedef struct acp_rpc_cap
{
  int iRc;
  char acResp[8192];
  uint32 u32Calls;
} acp_rpc_cap_st;

static void on_acp_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                            dm_io void *pvUser)
{
  acp_rpc_cap_st *pstC = (acp_rpc_cap_st *)pvUser;
  size_t uCopy = 0u;
  pstC->u32Calls++;
  pstC->iRc = iRc;
  uCopy = (uRespLen < (sizeof(pstC->acResp) - 1u)) ? uRespLen : (sizeof(pstC->acResp) - 1u);
  if ((NULL != pcRespJson) && (uCopy > 0u))
  {
    memcpy(pstC->acResp, pcRespJson, uCopy);
  }
  pstC->acResp[uCopy] = '\0';
}

/* ========================================================================== */
/* 用例 3：PATH 发现真实 ACP stdio 全流程 + 槽位隔离 + 遥测解码 + /compact     */
/* ========================================================================== */

static int test_mock_acp_stdio_and_telemetry(const char *pcSelfExe)
{
  char acTmp[256];
  char acDataDir[384];
  acp_test_path_env_st stPathEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_api_acp_hooks_st stHooks;
  acp_test_rec_st stRec;
  bf_acp_spawn_req_st stSpawn;
  bf_acp_prompt_req_st stPrompt;
  bf_acp_prompt_res_st stPromptRes;
  bf_acp_slot_view_st stView;
  bf_acp_pool_cfg_st stCfg;
  bf_acp_trace_item_st astTraces[16];
  acp_rpc_cap_st stRpcCap;
  uint32 u32TraceCnt = 0u;
  uint32 u32SlotDef = 0u;
  uint32 u32SlotTurbo = 0u;
  uint32 u32SlotPlain = 0u;
  char acCompactMode[32];
  int iWait = 0;

  acp_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDataDir, sizeof(acDataDir), "%s/bf_p4b_acp_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 1000000ull));
  ASSERT_EQ(dm_fs_mkdir_p(acDataDir, 0755), DM_OK);
  (void)snprintf(g_acActiveDataDir, sizeof(g_acActiveDataDir), "%s", acDataDir);
  ASSERT_EQ(acp_test_path_env_setup(&stPathEnv, pcSelfExe), DM_OK);
  g_pstActivePathEnv = &stPathEnv;

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDataDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_acp_ready;
  stHooks.pfOnUpdate = on_acp_update;
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.bRecordUsageToM6 = DM_FALSE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 校验 pool config 边界：超 256 / 86400 返 DM_RANGE */
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.u32MaxSessions = 257u;
  stCfg.u32IdleCloseSec = 1800u;
  ASSERT_EQ(bf_acp_pool_config_set(&stCfg), DM_RANGE);
  stCfg.u32MaxSessions = 4u;
  stCfg.u32IdleCloseSec = 600u;
  ASSERT_EQ(bf_acp_pool_config_set(&stCfg), DM_OK);

  /* 通过测试临时目录前置 PATH 走真实生产命令发现路径（0 生产 Mock 钩子） */

  /* 1. 申请 agy default 槽位 */
  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.pcVendor = "agy";
  stSpawn.pcPermMode = "default";
  stSpawn.pcEnvFp = "env_fp_1";
  stSpawn.pcCwd = acDataDir;
  stSpawn.i64ProjID = 1;
  stSpawn.i64BotID = 10;
  stSpawn.i64ConvID = 100;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotDef), DM_OK);

  /* 2. 申请 agy turbo 槽位：必须隔离到独立槽位且传真实 --dangerously-skip-permissions */
  stSpawn.pcPermMode = "turbo";
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotTurbo), DM_OK);
  ASSERT_TRUE(u32SlotTurbo != u32SlotDef);

  /* 3. 申请 claude default 槽位（不支持原生 /compact 且 cap_audio=false） */
  stSpawn.pcVendor = "claude";
  stSpawn.pcPermMode = "default";
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotPlain), DM_OK);

  for (iWait = 0; (iWait < 100) && (stRec.u32ReadyCalls < 3u); iWait++)
  {
    run_loop_ms(50u);
  }
  ASSERT_EQ(stRec.u32ReadyCalls, 3u);
  ASSERT_EQ(stRec.iLastReadyRc, DM_OK);

  /* 校验 turbo 槽真实收到了 --dangerously-skip-permissions（通过 mock 回传 sessionId 印证） */
  ASSERT_EQ(bf_acp_slot_get(u32SlotTurbo, &stView), DM_OK);
  ASSERT_EQ(stView.eState, BF_ACP_ST_READY);
  ASSERT_EQ(stView.bSkipPerms, DM_TRUE);
  ASSERT_STR_EQ(stView.acPermMode, "turbo");
  ASSERT_TRUE(NULL != strstr(stView.acNativeSessID, "turbo_flag"));

  /* 校验 default 槽未带 turbo 标志 */
  ASSERT_EQ(bf_acp_slot_get(u32SlotDef, &stView), DM_OK);
  ASSERT_EQ(stView.bSkipPerms, DM_FALSE);
  ASSERT_TRUE(NULL != strstr(stView.acNativeSessID, "std"));

  /* 4. 原生 /compact 能力探测 */
  ASSERT_EQ(bf_acp_probe_native_compact(u32SlotTurbo), DM_TRUE);
  ASSERT_EQ(bf_acp_probe_native_compact(u32SlotPlain), DM_FALSE);
  ASSERT_EQ(bf_acp_exec_compact(u32SlotPlain, 99, acCompactMode, sizeof(acCompactMode)),
            DM_UNSUPPORTED);
  ASSERT_STR_EQ(acCompactMode, "handoff_fallback");

  /* 5. 发送 Prompt 并携带 1 个合法音频 + 1 个超 10MiB 音频，完整跑通 stdio 遥测解码 */
  {
    bf_acp_audio_req_st astAudios[2];
    char acOkWav[448];
    char acBigWav[448];
    static const uint8 s_au8Wav[4] = {'W', 'A', 'V', 'E'};
    (void)snprintf(acOkWav, sizeof(acOkWav), "%s/ok.wav", acDataDir);
    (void)snprintf(acBigWav, sizeof(acBigWav), "%s/big.wav", acDataDir);
    memset(astAudios, 0, sizeof(astAudios));
    astAudios[0].bCapAudio = DM_TRUE;
    astAudios[0].pcMime = "audio/wav";
    astAudios[0].u64SizeBytes = 4096u;
    astAudios[0].pcFilePath = acOkWav;
    astAudios[0].pu8RawBytes = s_au8Wav;
    astAudios[0].uRawLen = sizeof(s_au8Wav);

    astAudios[1].bCapAudio = DM_TRUE;
    astAudios[1].pcMime = "audio/wav";
    astAudios[1].u64SizeBytes = BF_ACP_AUDIO_MAX_BYTES + 128u;
    astAudios[1].pcFilePath = acBigWav;

    memset(&stPrompt, 0, sizeof(stPrompt));
    stPrompt.u32SlotID = u32SlotTurbo;
    stPrompt.i64ProjID = 1;
    stPrompt.i64ConvID = 100;
    stPrompt.i64BotID = 10;
    stPrompt.i64TurnID = 501;
    stPrompt.pcText = "hello mock";
    stPrompt.pastAudios = astAudios;
    stPrompt.u32AudioCount = 2u;
    ASSERT_EQ(bf_acp_send_prompt(&stPrompt, &stPromptRes), DM_OK);
    ASSERT_EQ(stPromptRes.u32AudioSentCount, 1u);
    ASSERT_EQ(stPromptRes.u32AudioDowngradedCount, 1u);
    ASSERT_STR_EQ(stPromptRes.acLastDowngradeReason, "size_exceeded");
  }

  for (iWait = 0; (iWait < 100) && (stRec.u32TurnDoneCount < 1u); iWait++)
  {
    run_loop_ms(50u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCount, 1u);
  ASSERT_EQ(stRec.u32TextChunks, 1u);
  ASSERT_EQ(stRec.u32UsageCount, 2u);
  ASSERT_EQ(stRec.u32LastPctNonZero, 25u);
  ASSERT_EQ(stRec.u32UsageZeroSizeCount, 1u);
  ASSERT_EQ(stRec.u32LastPctZeroSize, 0u);
  ASSERT_EQ(stRec.u32CompactionCount, 1u);
  ASSERT_EQ(stRec.u32CompactionChunkCount, 1u);
  ASSERT_EQ(stRec.u32NoticeCount, 1u);
  ASSERT_EQ(stRec.u32PlanCount, 1u);
  ASSERT_EQ(stRec.u32ModeCount, 1u);
  ASSERT_STR_EQ(stRec.acLastMode, "acceptEdits");
  ASSERT_EQ(stRec.u32ConfigCount, 1u);
  ASSERT_STR_EQ(stRec.acLastModel, "custom-v2");
  ASSERT_STR_EQ(stRec.acLastTier, "fast");
  ASSERT_TRUE(NULL != strstr(stRec.acLastPlan, "Analyze"));

  /* 6. 校验 ACP 追踪记录、BF-268 turbo 槽防降级与原生 /compact 发送 */
  ASSERT_EQ(bf_acp_slot_get(u32SlotTurbo, &stView), DM_OK);
  ASSERT_STR_EQ(stView.acPermMode, "turbo");
  ASSERT_EQ(stView.bSkipPerms, DM_TRUE);
  {
    static const char s_acDowngradeDef[] =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess_t\","
        "\"update\":{\"sessionUpdate\":\"current_mode_update\",\"currentModeId\":\"default\"}}}";
    static const char s_acDowngradeAuto[] =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess_t\","
        "\"update\":{\"sessionUpdate\":\"current_mode_update\",\"currentModeId\":\"auto\"}}}";
    bf_acp_update_ev_st stModeEv;
    ASSERT_EQ(bf_acp_decode_update_line(u32SlotTurbo, s_acDowngradeDef, strlen(s_acDowngradeDef),
                                        &stModeEv),
              DM_OK);
    ASSERT_EQ(bf_acp_decode_update_line(u32SlotTurbo, s_acDowngradeAuto, strlen(s_acDowngradeAuto),
                                        &stModeEv),
              DM_OK);
    ASSERT_EQ(bf_acp_slot_get(u32SlotTurbo, &stView), DM_OK);
    ASSERT_STR_EQ(stView.acPermMode, "turbo");
    ASSERT_EQ(stView.bSkipPerms, DM_TRUE);
  }
  ASSERT_EQ(bf_acp_trace_list(501, astTraces, 16u, &u32TraceCnt), DM_OK);
  ASSERT_TRUE(u32TraceCnt > 0u);
  ASSERT_EQ(bf_acp_exec_compact(u32SlotTurbo, 502, acCompactMode, sizeof(acCompactMode)), DM_OK);
  ASSERT_STR_EQ(acCompactMode, "native");
  for (iWait = 0; (iWait < 100) && (stRec.u32TurnDoneCount < 2u); iWait++)
  {
    run_loop_ms(50u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCount, 2u);

  /* 7. P0-5 专项回归：跨 Bot 严禁串槽、同 Bot 换会话强制重建 session/new、extraDirs 隔离与 P2-3
   * 大小写不敏感脱敏 */
  {
    uint32 u32SlotBot11 = 0u;
    uint32 u32SlotBot10Conv2 = 0u;
    uint32 u32SlotExtra1 = 0u;
    uint32 u32SlotExtra2 = 0u;
    uint32 u32SlotExtraRev = 0u;
    char acOldSess[128];
    char acDirA[448];
    char acDirB[448];
    char acDirBSlash[448];
    char acDirC[448];
    const char *apcDirs1[2];
    const char *apcDirsRev[2];
    const char *apcDirs2[2];
    uint32 u32ReadyBefore = stRec.u32ReadyCalls;
    bf_acp_update_ev_st stRedEv;
    bf_acp_trace_item_st astRedTraces[64];
    uint32 u32RedCnt = 0u;
    bool_t bSawRedacted = DM_FALSE;
    uint32 u32K = 0u;

    (void)snprintf(acDirA, sizeof(acDirA), "%s_ext_a", acDataDir);
    (void)snprintf(acDirB, sizeof(acDirB), "%s_ext_b", acDataDir);
    (void)snprintf(acDirBSlash, sizeof(acDirBSlash), "%s_ext_b/", acDataDir);
    (void)snprintf(acDirC, sizeof(acDirC), "%s_ext_c", acDataDir);
    apcDirs1[0] = acDirA;
    apcDirs1[1] = acDirBSlash;
    apcDirsRev[0] = acDirB;
    apcDirsRev[1] = acDirA;
    apcDirs2[0] = acDirA;
    apcDirs2[1] = acDirC;

    /* 7a. 跨 Bot（Bot 10 vs Bot 11）完全相同参数，绝不可复用彼此槽位与原生会话 */
    memset(&stSpawn, 0, sizeof(stSpawn));
    stSpawn.pcVendor = "agy";
    stSpawn.pcPermMode = "default";
    stSpawn.pcEnvFp = "env_fp_1";
    stSpawn.pcCwd = acDataDir;
    stSpawn.i64ProjID = 1;
    stSpawn.i64BotID = 11;
    stSpawn.i64ConvID = 100;
    ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotBot11), DM_OK);
    ASSERT_TRUE(u32SlotBot11 != u32SlotDef);

    for (iWait = 0; (iWait < 40) && (stRec.u32ReadyCalls <= u32ReadyBefore); iWait++)
    {
      run_loop_ms(40u);
    }
    ASSERT_TRUE(stRec.u32ReadyCalls > u32ReadyBefore);

    /* 7b. BF-622 F-1a: 同一 Bot 10 切换 i64ConvID (100 -> 200)：全脑单热槽，100% 复用原槽与
     * sessionId */
    ASSERT_EQ(bf_acp_slot_get(u32SlotDef, &stView), DM_OK);
    (void)snprintf(acOldSess, sizeof(acOldSess), "%s", stView.acNativeSessID);
    stSpawn.i64BotID = 10;
    stSpawn.i64ConvID = 200;
    ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotBot10Conv2), DM_OK);
    ASSERT_EQ(u32SlotBot10Conv2, u32SlotDef);
    ASSERT_EQ(bf_acp_slot_get(u32SlotBot10Conv2, &stView), DM_OK);
    ASSERT_EQ(stView.eState, BF_ACP_ST_READY);
    ASSERT_TRUE(0 == strcmp(acOldSess, stView.acNativeSessID));

    /* 7c. BF-575 extraDirs 子集包含：乱序/空集/子集复用，外部未覆盖目录 acDirC 严格拆槽 */
    stSpawn.i64BotID = 12;
    stSpawn.i64ConvID = 300;
    stSpawn.ppcExtraDirs = apcDirs1;
    stSpawn.u32ExtraDirCount = 2u;
    u32ReadyBefore = stRec.u32ReadyCalls;
    ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotExtra1), DM_OK);
    for (iWait = 0; (iWait < 40) && (stRec.u32ReadyCalls <= u32ReadyBefore); iWait++)
    {
      run_loop_ms(40u);
    }
    stSpawn.ppcExtraDirs = apcDirsRev;
    ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotExtraRev), DM_OK);
    ASSERT_EQ(u32SlotExtraRev, u32SlotExtra1);

    stSpawn.ppcExtraDirs = NULL;
    stSpawn.u32ExtraDirCount = 0u;
    ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotExtraRev), DM_OK);
    ASSERT_EQ(u32SlotExtraRev, u32SlotExtra1);

    stSpawn.ppcExtraDirs = apcDirs1;
    stSpawn.u32ExtraDirCount = 1u;
    ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotExtraRev), DM_OK);
    ASSERT_EQ(u32SlotExtraRev, u32SlotExtra1);

    stSpawn.ppcExtraDirs = apcDirs2;
    stSpawn.u32ExtraDirCount = 2u;
    ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotExtra2), DM_OK);
    ASSERT_TRUE(u32SlotExtra2 != u32SlotExtra1);

    /* 7d. P2-3 大小写不敏感脱敏：X-API-Key / AUTHORIZATION / bfprx_ / TOKEN 全部脱敏 */
    {
      static const char *const s_apcSensLines[] = {
          "{\"jsonrpc\":\"2.0\",\"method\":\"session/"
          "update\",\"params\":{\"update\":{\"type\":\"notice\",\"message\":\"X-API-Key: "
          "sk-123\"}}}",
          "{\"jsonrpc\":\"2.0\",\"method\":\"session/"
          "update\",\"params\":{\"update\":{\"type\":\"notice\",\"message\":\"AUTHORIZATION: "
          "bearer abc\"}}}",
          "{\"jsonrpc\":\"2.0\",\"method\":\"session/"
          "update\",\"params\":{\"update\":{\"type\":\"notice\",\"message\":\"proxy "
          "bfprx_deadbeef\"}}}",
          ("{\"jsonrpc\":\"2.0\",\"method\":\"session/"
           "update\",\"params\":{\"update\":{\"type\":\"notice\",\"message\":\"MY_TOKEN=xyz\"}}}"),
      };
      for (u32K = 0u; u32K < (uint32)ARRAY_SIZE(s_apcSensLines); u32K++)
      {
        ASSERT_EQ(bf_acp_decode_update_line(0u, s_apcSensLines[u32K], strlen(s_apcSensLines[u32K]),
                                            &stRedEv),
                  DM_OK);
      }
      ASSERT_EQ(bf_acp_trace_list(0, astRedTraces, 64u, &u32RedCnt), DM_OK);
      for (u32K = 0u; u32K < u32RedCnt; u32K++)
      {
        ASSERT_TRUE(NULL == strstr(astRedTraces[u32K].acFrame, "sk-123"));
        ASSERT_TRUE(NULL == strstr(astRedTraces[u32K].acFrame, "bfprx_deadbeef"));
        ASSERT_TRUE(NULL == strstr(astRedTraces[u32K].acFrame, "MY_TOKEN=xyz"));
        if (0 == strcmp(astRedTraces[u32K].acFrame, "[REDACTED_SENSITIVE_ACP_FRAME]"))
        {
          bSawRedacted = DM_TRUE;
        }
      }
      ASSERT_EQ(bSawRedacted, DM_TRUE);
    }
  }

  /* 7e. 校验 bf_acp_rpc_dispatch 实装（vendor.list / pool.list / pool.config / acp.trace） */
  memset(&stRpcCap, 0, sizeof(stRpcCap));
  ASSERT_EQ(bf_acp_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_AGENT_VENDOR_LIST, "{}", 2u,
                                on_acp_rpc_done, &stRpcCap, NULL),
            DM_OK);
  ASSERT_EQ(stRpcCap.u32Calls, 1u);
  ASSERT_TRUE(NULL != strstr(stRpcCap.acResp, "\"id\":\"agy\""));

  memset(&stRpcCap, 0, sizeof(stRpcCap));
  ASSERT_EQ(bf_acp_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_AGENT_POOL_LIST, "{}", 2u, on_acp_rpc_done,
                                &stRpcCap, NULL),
            DM_OK);
  ASSERT_TRUE(NULL != strstr(stRpcCap.acResp, "\"slots\":["));
  ASSERT_TRUE(NULL != strstr(stRpcCap.acResp, "\"max_sessions\":4"));

  memset(&stRpcCap, 0, sizeof(stRpcCap));
  {
    const char *pcCfgJson = "{\"max_sessions\":6,\"idle_close_sec\":300}";
    ASSERT_EQ(bf_acp_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_AGENT_POOL_CONFIG, pcCfgJson,
                                  strlen(pcCfgJson), on_acp_rpc_done, &stRpcCap, NULL),
              DM_OK);
  }
  ASSERT_TRUE(NULL != strstr(stRpcCap.acResp, "\"ok\":true"));

  memset(&stRpcCap, 0, sizeof(stRpcCap));
  {
    const char *pcTraceJson = "{\"turn_id\":501}";
    ASSERT_EQ(bf_acp_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_AGENT_ACP_TRACE, pcTraceJson,
                                  strlen(pcTraceJson), on_acp_rpc_done, &stRpcCap, NULL),
              DM_OK);
  }
  ASSERT_TRUE(NULL != strstr(stRpcCap.acResp, "\"frames\":["));

  /* 8. 环境指纹变更排空旧槽 */
  ASSERT_EQ(bf_acp_pool_on_env_changed("agy", "env_fp_2"), DM_OK);
  run_loop_ms(120u);

  bf_api_acp_fini();
  run_loop_ms(100u);
  bf_svc_push_fini();
  bf_svc_proc_fini();
  run_loop_ms(50u);
  acp_test_path_env_teardown(&stPathEnv);
  (void)dm_fs_rm_rf(acDataDir);
  g_acActiveDataDir[0] = '\0';
  return 0;
}

/* ========================================================================== */
/* 用例 4：PostCompact 自动一次性前置注入 ACP Prompt（首轮注入、次轮不重复）   */
/* ========================================================================== */

static int test_postcompact_prompt_injection(const char *pcSelfExe)
{
  char acTmp[256];
  char acDataDir[384];
  char acStatePath[BF_CHAT_PATH_CAP];
  char acRosterPath[BF_CHAT_PATH_CAP];
  acp_test_path_env_st stPathEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_api_acp_hooks_st stHooks;
  acp_test_rec_st stRec;
  bf_chat_compact_hook_cfg_st stCompactCfg;
  bf_acp_spawn_req_st stSpawn;
  bf_acp_prompt_req_st stPrompt;
  bf_acp_prompt_res_st stPromptRes;
  bf_acp_update_ev_st stCompEv;
  bf_acp_trace_item_st astTraces[16];
  uint32 u32TraceCnt = 0u;
  uint32 u32Slot = 0u;
  uint32 u32K = 0u;
  bool_t bSawFirstTx = DM_FALSE;
  bool_t bSawSecondTx = DM_FALSE;
  static const char s_acCompDoneLine[] =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess_1\","
      "\"update\":{\"sessionUpdate\":\"compaction_update\",\"phase\":\"done\",\"mode\":\"native\","
      "\"beforeTokens\":150000,\"afterTokens\":20000,"
      "\"summary\":\"Recovered handoff summary\"}}}";
  int iWait = 0;

  acp_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDataDir, sizeof(acDataDir), "%s/p3b_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 10000ull));
  ASSERT_EQ(dm_fs_mkdir_p(acDataDir, 0755), DM_OK);
  (void)snprintf(g_acActiveDataDir, sizeof(g_acActiveDataDir), "%s", acDataDir);
  ASSERT_EQ(acp_test_path_env_setup(&stPathEnv, pcSelfExe), DM_OK);
  g_pstActivePathEnv = &stPathEnv;
  (void)snprintf(acStatePath, sizeof(acStatePath), "%s/s.md", acDataDir);
  (void)snprintf(acRosterPath, sizeof(acRosterPath), "%s/r.md", acDataDir);
  {
    size_t uI = 0u;
    for (uI = 0u; '\0' != acStatePath[uI]; uI++)
    {
      if ('\\' == acStatePath[uI])
      {
        acStatePath[uI] = '/';
      }
    }
    for (uI = 0u; '\0' != acRosterPath[uI]; uI++)
    {
      if ('\\' == acRosterPath[uI])
      {
        acRosterPath[uI] = '/';
      }
    }
  }
  ASSERT_EQ(dm_fs_write_atomic(acStatePath, "step=3 ok", 9u, 0600), DM_OK);

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDataDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);

  memset(&stCompactCfg, 0, sizeof(stCompactCfg));
  stCompactCfg.u32PreCompactPct = 75u;
  (void)snprintf(stCompactCfg.acStateFile, sizeof(stCompactCfg.acStateFile), "%s", acStatePath);
  (void)snprintf(stCompactCfg.acRosterFile, sizeof(stCompactCfg.acRosterFile), "r.md");
  ASSERT_EQ(bf_chat_compact_hook_set(&stCompactCfg), DM_OK);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_acp_ready;
  stHooks.pfOnUpdate = on_acp_update;
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.bRecordUsageToM6 = DM_FALSE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.pcVendor = "agy";
  stSpawn.pcPermMode = "default";
  stSpawn.pcEnvFp = "env_fp_pc";
  stSpawn.pcCwd = acDataDir;
  stSpawn.i64ProjID = 7;
  stSpawn.i64BotID = 77;
  stSpawn.i64ConvID = 700;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32Slot), DM_OK);
  for (iWait = 0; (iWait < 100) && (stRec.u32ReadyCalls < 1u); iWait++)
  {
    run_loop_ms(50u);
  }
  ASSERT_EQ(stRec.u32ReadyCalls, 1u);

  /* 1. 收到压缩完成事件 -> B2 自动组装并暂存 PostCompact 前导 */
  ASSERT_EQ(
      bf_acp_decode_update_line(u32Slot, s_acCompDoneLine, strlen(s_acCompDoneLine), &stCompEv),
      DM_OK);

  /* 2. 首轮 Prompt 必须自动前置 [POST_COMPACT_RECOVERY] + 摘要 + 正文 */
  memset(&stPrompt, 0, sizeof(stPrompt));
  stPrompt.u32SlotID = u32Slot;
  stPrompt.i64ProjID = 7;
  stPrompt.i64ConvID = 700;
  stPrompt.i64BotID = 77;
  stPrompt.i64TurnID = 901;
  stPrompt.pcText = "continue_first_turn";
  ASSERT_EQ(bf_acp_send_prompt(&stPrompt, &stPromptRes), DM_OK);
  for (iWait = 0; (iWait < 100) && (stRec.u32TurnDoneCount < 1u); iWait++)
  {
    run_loop_ms(50u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCount, 1u);

  ASSERT_EQ(bf_acp_trace_list(901, astTraces, 16u, &u32TraceCnt), DM_OK);
  for (u32K = 0u; u32K < u32TraceCnt; u32K++)
  {
    if (0 == strcmp(astTraces[u32K].acDir, "tx"))
    {
      bSawFirstTx = DM_TRUE;
      ASSERT_TRUE(NULL != strstr(astTraces[u32K].acFrame, "[POST_COMPACT_RECOVERY]"));
      ASSERT_TRUE(NULL != strstr(astTraces[u32K].acFrame, "Recovered handoff summary"));
      ASSERT_TRUE(NULL != strstr(astTraces[u32K].acFrame, "continue_first_turn"));
    }
  }
  ASSERT_EQ(bSawFirstTx, DM_TRUE);

  /* 3. 第二轮 Prompt 绝不再重复前置恢复前导 */
  stPrompt.i64TurnID = 902;
  stPrompt.pcText = "second_turn_only";
  ASSERT_EQ(bf_acp_send_prompt(&stPrompt, &stPromptRes), DM_OK);
  for (iWait = 0; (iWait < 100) && (stRec.u32TurnDoneCount < 2u); iWait++)
  {
    run_loop_ms(50u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCount, 2u);

  ASSERT_EQ(bf_acp_trace_list(902, astTraces, 16u, &u32TraceCnt), DM_OK);
  for (u32K = 0u; u32K < u32TraceCnt; u32K++)
  {
    if (0 == strcmp(astTraces[u32K].acDir, "tx"))
    {
      bSawSecondTx = DM_TRUE;
      ASSERT_TRUE(NULL == strstr(astTraces[u32K].acFrame, "[POST_COMPACT_RECOVERY]"));
      ASSERT_TRUE(NULL != strstr(astTraces[u32K].acFrame, "second_turn_only"));
    }
  }
  ASSERT_EQ(bSawSecondTx, DM_TRUE);

  bf_api_acp_fini();
  run_loop_ms(100u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  run_loop_ms(50u);
  acp_test_path_env_teardown(&stPathEnv);
  (void)dm_fs_rm_rf(acDataDir);
  g_acActiveDataDir[0] = '\0';
  return 0;
}

/* ========================================================================== */
/* 用例 5：真可用根治（image/resource_link + thought/tool解码 + configOptions + effort +
 * accept-edits） */
/* ========================================================================== */

static int test_real_usability_rescue_acp(const char *pcSelfExe)
{
  char acTmp[256];
  char acDataDir[384];
  char acImgPath[512];
  char acPdfPath[512];
  char acMp4Path[512];
  acp_test_path_env_st stPathEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_api_acp_hooks_st stHooks;
  acp_test_rec_st stRec;
  bf_acp_spawn_req_st stSpawn;
  bf_acp_slot_view_st stView;
  bf_acp_prompt_req_st stPrompt;
  bf_acp_prompt_res_st stPromptRes;
  bf_acp_attach_item_st astAtts[3];
  bf_acp_update_ev_st stEv;
  bf_acp_trace_item_st astTraces[32];
  bf_cat_runtime_thoughts_st stTh;
  uint32 u32TraceCnt = 0u;
  uint32 u32Slot1 = 0u;
  uint32 u32Slot2 = 0u;
  uint32 u32Slot3 = 0u;
  uint32 u32K = 0u;
  bool_t bSawThoughtOpt = DM_FALSE;
  bool_t bSawAcceptEditsMap = DM_FALSE;
  bool_t bSawImageBlock = DM_FALSE;
  int iWait = 0;
  static const uint8 s_au8FakePng[16] = {0x89u, 'P',   'N',   'G',   0x0Du, 0x0Au, 0x1Au, 0x0Au,
                                         0x00u, 0x00u, 0x00u, 0x0Du, 'I',   'H',   'D',   'R'};
  static const char s_acThoughtLine[] =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess_1\","
      "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\","
      "\"content\":{\"type\":\"text\",\"text\":\"step-by-step reasoning\"}}}}";
  static const char s_acToolStartLine[] =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess_1\","
      "\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"tc_1\","
      "\"title\":\"read_file\",\"status\":\"in_progress\",\"detail\":\"/tmp/a.c\"}}}";
  static const char s_acToolDoneLine[] =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess_1\","
      "\"update\":{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tc_1\","
      "\"title\":\"read_file\",\"status\":\"completed\",\"detail\":\"ok\"}}}";
  static const char s_acModeDashLine[] =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess_1\","
      "\"update\":{\"sessionUpdate\":\"current_mode_update\",\"currentModeId\":\"accept-edits\"}}}";

  acp_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDataDir, sizeof(acDataDir), "%s/bf_p3_rescue_acp_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 1000000ull));
  ASSERT_EQ(dm_fs_mkdir_p(acDataDir, 0755), DM_OK);
  (void)snprintf(g_acActiveDataDir, sizeof(g_acActiveDataDir), "%s", acDataDir);
  ASSERT_EQ(acp_test_path_env_setup(&stPathEnv, pcSelfExe), DM_OK);
  g_pstActivePathEnv = &stPathEnv;

  (void)snprintf(acImgPath, sizeof(acImgPath), "%s/shot 1.png", acDataDir);
  (void)snprintf(acPdfPath, sizeof(acPdfPath), "%s/report final.pdf", acDataDir);
  (void)snprintf(acMp4Path, sizeof(acMp4Path), "%s/demo clip.mp4", acDataDir);
  ASSERT_EQ(dm_fs_write_atomic(acImgPath, s_au8FakePng, sizeof(s_au8FakePng), 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acPdfPath, "%PDF-1.7", 8u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acMp4Path, "FAKE_MP4", 8u, 0600), DM_OK);

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDataDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_acp_ready;
  stHooks.pfOnUpdate = on_acp_update;
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.bRecordUsageToM6 = DM_FALSE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 1. 建槽（agy + acceptEdits + effort=high）-> 验证
   * image/embeddedContext/configOptions/accept-edits */
  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.pcVendor = "agy";
  stSpawn.pcPermMode = "acceptEdits";
  stSpawn.pcModel = "gemini-4-neon";
  stSpawn.pcEffort = "high";
  stSpawn.pcEnvFp = "env_rescue";
  stSpawn.pcCwd = acDataDir;
  stSpawn.i64ProjID = 11;
  stSpawn.i64BotID = 88;
  stSpawn.i64ConvID = 800;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32Slot1), DM_OK);
  for (iWait = 0; (iWait < 100) && (stRec.u32ReadyCalls < 1u); iWait++)
  {
    run_loop_ms(50u);
  }
  ASSERT_EQ(stRec.u32ReadyCalls, 1u);
  ASSERT_EQ(bf_acp_slot_get(u32Slot1, &stView), DM_OK);
  ASSERT_EQ(stView.stCaps.bCapImage, DM_TRUE);
  ASSERT_EQ(stView.stCaps.bCapEmbeddedContext, DM_TRUE);
  ASSERT_EQ(stView.stCaps.bCapConfigOptions, DM_TRUE);
  ASSERT_TRUE(0 == strcmp(stView.acEffort, "high"));

  /* 验证 configOptions 探测到的 thought_level 档位已写入运行时缓存 */
  memset(&stTh, 0, sizeof(stTh));
  ASSERT_EQ(catalog_runtime_thoughts_get("agy", &stTh), DM_TRUE);
  ASSERT_TRUE(0 == strcmp(stTh.acCurrent, "medium"));
  ASSERT_EQ(stTh.u32Count, 4u);
  ASSERT_TRUE(0 == strcmp(stTh.aacLevels[3], "xhigh"));

  /* 验证下发了 session/set_config_option(thought_level=high) 与 accept-edits 映射 */
  ASSERT_EQ(bf_acp_trace_list(0, astTraces, 32u, &u32TraceCnt), DM_OK);
  for (u32K = 0u; u32K < u32TraceCnt; u32K++)
  {
    if (0 != strcmp(astTraces[u32K].acDir, "tx"))
      continue;
    if ((NULL != strstr(astTraces[u32K].acFrame, "session/set_config_option")) &&
        (NULL != strstr(astTraces[u32K].acFrame, "\"configId\":\"thought_level\"")) &&
        (NULL != strstr(astTraces[u32K].acFrame, "\"value\":\"high\"")))
    {
      bSawThoughtOpt = DM_TRUE;
    }
    if ((NULL != strstr(astTraces[u32K].acFrame, "\"accept-edits\"")))
    {
      bSawAcceptEditsMap = DM_TRUE;
    }
  }
  ASSERT_EQ(bSawThoughtOpt, DM_TRUE);
  ASSERT_EQ(bSawAcceptEditsMap, DM_TRUE);

  /* 2. 槽位复用比对 acEffort：同 effort 复用，不同 effort 必须分新槽 */
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32Slot2), DM_OK);
  ASSERT_EQ(u32Slot2, u32Slot1);
  stSpawn.pcEffort = "xhigh";
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32Slot3), DM_OK);
  ASSERT_TRUE(u32Slot3 != u32Slot1);
  for (iWait = 0; (iWait < 100) && (stRec.u32ReadyCalls < 2u); iWait++)
  {
    run_loop_ms(50u);
  }
  ASSERT_EQ(stRec.u32ReadyCalls, 2u);

  /* 3. 发送图片(PNG) + PDF + MP4 混发 -> PNG 走 image block，PDF/MP4 走 resource_link 绝不 Base64
   */
  memset(astAtts, 0, sizeof(astAtts));
  (void)snprintf(astAtts[0].acAttachmentID, sizeof(astAtts[0].acAttachmentID), "att_img");
  (void)snprintf(astAtts[0].acPath, sizeof(astAtts[0].acPath), "%s", acImgPath);
  (void)snprintf(astAtts[0].acName, sizeof(astAtts[0].acName), "shot 1.png");
  (void)snprintf(astAtts[0].acMimeType, sizeof(astAtts[0].acMimeType), "image/png");
  astAtts[0].u64SizeBytes = sizeof(s_au8FakePng);

  (void)snprintf(astAtts[1].acAttachmentID, sizeof(astAtts[1].acAttachmentID), "att_pdf");
  (void)snprintf(astAtts[1].acPath, sizeof(astAtts[1].acPath), "%s", acPdfPath);
  (void)snprintf(astAtts[1].acName, sizeof(astAtts[1].acName), "report final.pdf");
  (void)snprintf(astAtts[1].acMimeType, sizeof(astAtts[1].acMimeType), "application/pdf");
  astAtts[1].u64SizeBytes = 8u;

  (void)snprintf(astAtts[2].acAttachmentID, sizeof(astAtts[2].acAttachmentID), "att_mp4");
  (void)snprintf(astAtts[2].acPath, sizeof(astAtts[2].acPath), "%s", acMp4Path);
  (void)snprintf(astAtts[2].acName, sizeof(astAtts[2].acName), "demo clip.mp4");
  (void)snprintf(astAtts[2].acMimeType, sizeof(astAtts[2].acMimeType), "video/mp4");
  astAtts[2].u64SizeBytes = 8u;

  memset(&stPrompt, 0, sizeof(stPrompt));
  stPrompt.u32SlotID = u32Slot1;
  stPrompt.i64ProjID = 11;
  stPrompt.i64ConvID = 800;
  stPrompt.i64BotID = 88;
  stPrompt.i64TurnID = 955;
  stPrompt.pcText = "Inspect these files";
  stPrompt.pastAttachments = astAtts;
  stPrompt.u32AttachmentCount = 3u;
  ASSERT_EQ(bf_acp_send_prompt(&stPrompt, &stPromptRes), DM_OK);
  ASSERT_EQ(stPromptRes.u32ImageSentCount, 1u);
  ASSERT_EQ(stPromptRes.u32ResourceLinkCount, 2u);
  for (iWait = 0; (iWait < 100) && (stRec.u32TurnDoneCount < 1u); iWait++)
  {
    run_loop_ms(50u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCount, 1u);

  ASSERT_EQ(bf_acp_trace_list(955, astTraces, 32u, &u32TraceCnt), DM_OK);
  for (u32K = 0u; u32K < u32TraceCnt; u32K++)
  {
    if ((0 == strcmp(astTraces[u32K].acDir, "tx")) &&
        (NULL != strstr(astTraces[u32K].acFrame, "shot 1.png")))
    {
      bSawImageBlock = DM_TRUE;
    }
  }
  ASSERT_EQ(bSawImageBlock, DM_TRUE);

  /* 4. 解码 agent_thought_chunk / tool_call / tool_call_update / accept-edits 反向归一 */
  ASSERT_EQ(bf_acp_decode_update_line(u32Slot1, s_acThoughtLine, strlen(s_acThoughtLine), &stEv),
            DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_THOUGHT_CHUNK);
  ASSERT_TRUE(0 == strcmp(stEv.acText, "step-by-step reasoning"));

  ASSERT_EQ(
      bf_acp_decode_update_line(u32Slot1, s_acToolStartLine, strlen(s_acToolStartLine), &stEv),
      DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_TOOL_CALL);
  ASSERT_TRUE(0 == strcmp(stEv.acToolID, "tc_1"));
  ASSERT_TRUE(0 == strcmp(stEv.acToolName, "read_file"));
  ASSERT_TRUE(0 == strcmp(stEv.acToolStatus, "running"));

  ASSERT_EQ(bf_acp_decode_update_line(u32Slot1, s_acToolDoneLine, strlen(s_acToolDoneLine), &stEv),
            DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_TOOL_CALL);
  ASSERT_TRUE(0 == strcmp(stEv.acToolStatus, "done"));

  ASSERT_EQ(bf_acp_decode_update_line(u32Slot1, s_acModeDashLine, strlen(s_acModeDashLine), &stEv),
            DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_MODE);
  ASSERT_TRUE(0 == strcmp(stEv.acPermMode, "acceptEdits"));

  /* 5. P0 回归：对活跃槽位发 session/cancel 后，新消息不卡旧槽，立刻分配干净槽并直发 PNG image
   * block */
  ASSERT_EQ(bf_acp_cancel_turn(u32Slot1, 956), DM_OK);
  {
    uint32 u32SlotAfterCancel = 0u;
    stSpawn.pcEffort = "high";
    ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotAfterCancel), DM_OK);
    ASSERT_TRUE(u32SlotAfterCancel != u32Slot1);
    for (iWait = 0; (iWait < 100) && (stRec.u32ReadyCalls < 3u); iWait++)
    {
      run_loop_ms(50u);
    }
    ASSERT_EQ(stRec.u32ReadyCalls, 3u);
    stPrompt.u32SlotID = u32SlotAfterCancel;
    stPrompt.i64TurnID = 957;
    stPrompt.pcText = "PNG right after cancel";
    stPrompt.pastAttachments = &astAtts[0];
    stPrompt.u32AttachmentCount = 1u;
    ASSERT_EQ(bf_acp_send_prompt(&stPrompt, &stPromptRes), DM_OK);
    ASSERT_EQ(stPromptRes.u32ImageSentCount, 1u);
    for (iWait = 0; (iWait < 100) && (stRec.u32TurnDoneCount < 2u); iWait++)
    {
      run_loop_ms(50u);
    }
    ASSERT_EQ(stRec.u32TurnDoneCount, 2u);

    /* 6. BF-326 回归：session/request_permission 须经 M4 待办审批挂起，不得盲目自动放行；空选项回
     * cancelled；未知方法回 -32601 */
    {
      static const char s_acPermReq[] =
          "{\"jsonrpc\":\"2.0\",\"id\":77,\"method\":\"session/request_permission\","
          "\"params\":{\"sessionId\":\"sess_1\",\"toolCall\":{\"title\":\"run shell\","
          "\"rawInput\":{\"command\":\"echo hi\"}},\"options\":["
          "{\"optionId\":\"opt_reject\",\"kind\":\"reject_once\"},"
          "{\"optionId\":\"opt_always\",\"kind\":\"allow_always\"},"
          "{\"optionId\":\"opt_once\",\"kind\":\"allow_once\"}]}}";
      static const char s_acPermEmptyReq[] =
          "{\"jsonrpc\":\"2.0\",\"id\":78,\"method\":\"session/request_permission\","
          "\"params\":{\"sessionId\":\"sess_1\",\"options\":[]}}";
      static const char s_acUnknownReq[] =
          "{\"jsonrpc\":\"2.0\",\"id\":79,\"method\":\"fs/read_text_file\","
          "\"params\":{\"path\":\"/tmp/x\"}}";
      bf_sec_todo_item_st *pastTodos =
          (bf_sec_todo_item_st *)dm_calloc_tag(8u, sizeof(*pastTodos), DM_MEM_TAG_SCENARIO);
      uint32 u32TodoCnt = 0u;
      bool_t bSawAllowOnce = DM_FALSE;
      bool_t bSawCancelledPerm = DM_FALSE;
      bool_t bSawMethodNotSupported = DM_FALSE;

      ASSERT_TRUE(NULL != pastTodos);
      ASSERT_EQ(
          bf_acp_decode_update_line(u32SlotAfterCancel, s_acPermReq, strlen(s_acPermReq), &stEv),
          DM_OK);
      ASSERT_EQ(bf_acp_decode_update_line(u32SlotAfterCancel, s_acPermEmptyReq,
                                          strlen(s_acPermEmptyReq), &stEv),
                DM_OK);
      ASSERT_EQ(bf_acp_decode_update_line(u32SlotAfterCancel, s_acUnknownReq,
                                          strlen(s_acUnknownReq), &stEv),
                DM_OK);

      /* 未答复前绝不可已发送 id=77 放行帧，且 M4 必存在 pending 待办 */
      ASSERT_EQ(bf_acp_trace_list(957, astTraces, 32u, &u32TraceCnt), DM_OK);
      for (u32K = 0u; u32K < u32TraceCnt; u32K++)
      {
        if (0 != strcmp(astTraces[u32K].acDir, "tx"))
          continue;
        ASSERT_TRUE(NULL == strstr(astTraces[u32K].acFrame, "\"id\":77"));
        if ((NULL != strstr(astTraces[u32K].acFrame, "\"id\":78")) &&
            (NULL != strstr(astTraces[u32K].acFrame, "\"outcome\":\"cancelled\"")))
        {
          bSawCancelledPerm = DM_TRUE;
        }
        if ((NULL != strstr(astTraces[u32K].acFrame, "\"id\":79")) &&
            (NULL != strstr(astTraces[u32K].acFrame, "\"code\":-32601")) &&
            (NULL != strstr(astTraces[u32K].acFrame, "method not supported")))
        {
          bSawMethodNotSupported = DM_TRUE;
        }
      }
      ASSERT_EQ(bSawCancelledPerm, DM_TRUE);
      ASSERT_EQ(bSawMethodNotSupported, DM_TRUE);

      ASSERT_EQ(gate_todo_list(11, "pending", pastTodos, 8u, &u32TodoCnt), DM_OK);
      ASSERT_TRUE(u32TodoCnt >= 1u);
      ASSERT_TRUE(0 != strcmp(pastTodos[u32TodoCnt - 1u].acDetailJson, "{}"));
      ASSERT_TRUE(NULL != strstr(pastTodos[u32TodoCnt - 1u].acDetailJson, "echo hi"));
      bf_acp_on_todo_reply(pastTodos[u32TodoCnt - 1u].acTodoID, "allow_once", "{}");
      dm_free_tag(pastTodos);

      ASSERT_EQ(bf_acp_trace_list(957, astTraces, 32u, &u32TraceCnt), DM_OK);
      for (u32K = 0u; u32K < u32TraceCnt; u32K++)
      {
        if (0 != strcmp(astTraces[u32K].acDir, "tx"))
          continue;
        if ((NULL != strstr(astTraces[u32K].acFrame, "\"id\":77")) &&
            (NULL != strstr(astTraces[u32K].acFrame, "\"outcome\":\"selected\"")) &&
            (NULL != strstr(astTraces[u32K].acFrame, "\"optionId\":\"opt_once\"")))
        {
          bSawAllowOnce = DM_TRUE;
        }
      }
      ASSERT_EQ(bSawAllowOnce, DM_TRUE);
    }

    /* 7. Wave 2 回归：20 MiB 大文件与 delivery_mode="path_ref" 绝不内联 Base64，注入路径元信息 */
    {
      bf_acp_attach_item_st astPathRef[2];
      bf_acp_prompt_res_st stPathRes;
      char *pcOutBuf = NULL;
      size_t uOutLen = 0u;
      size_t uOutCap = 0u;
      uint32 u32ImgCnt = 99u;
      uint32 u32LnkCnt = 0u;
      bf_acp_slot_st stFakeSlot;

      memset(astPathRef, 0, sizeof(astPathRef));
      (void)snprintf(astPathRef[0].acAttachmentID, sizeof(astPathRef[0].acAttachmentID),
                     "att_big_img");
      (void)snprintf(astPathRef[0].acPath, sizeof(astPathRef[0].acPath), "%s", acImgPath);
      (void)snprintf(astPathRef[0].acName, sizeof(astPathRef[0].acName), "huge_scan.png");
      (void)snprintf(astPathRef[0].acMimeType, sizeof(astPathRef[0].acMimeType), "image/png");
      astPathRef[0].u64SizeBytes = (uint64)BF_LARGE_FILE_PATH_REF_BYTES + 1024u;

      (void)snprintf(astPathRef[1].acAttachmentID, sizeof(astPathRef[1].acAttachmentID),
                     "att_explicit_ref");
      (void)snprintf(astPathRef[1].acPath, sizeof(astPathRef[1].acPath), "%s", acImgPath);
      (void)snprintf(astPathRef[1].acName, sizeof(astPathRef[1].acName), "forced_ref.png");
      (void)snprintf(astPathRef[1].acMimeType, sizeof(astPathRef[1].acMimeType), "image/png");
      (void)snprintf(astPathRef[1].acDeliveryMode, sizeof(astPathRef[1].acDeliveryMode),
                     "path_ref");
      astPathRef[1].u64SizeBytes = sizeof(s_au8FakePng);

      memset(&stFakeSlot, 0, sizeof(stFakeSlot));
      stFakeSlot.stCaps.bCapImage = DM_TRUE;
      ASSERT_EQ(bf_acp__append_attachment_blocks(&stFakeSlot, astPathRef, 2u, DM_FALSE, &pcOutBuf,
                                                 &uOutLen, &uOutCap, &u32ImgCnt, &u32LnkCnt),
                DM_OK);
      ASSERT_EQ(u32ImgCnt, 0u);
      ASSERT_EQ(u32LnkCnt, 2u);
      ASSERT_TRUE(NULL != pcOutBuf);
      ASSERT_TRUE(NULL == strstr(pcOutBuf, "\"type\":\"image\""));
      ASSERT_TRUE(NULL != strstr(pcOutBuf, "\"type\":\"resource_link\""));
      ASSERT_TRUE(NULL != strstr(pcOutBuf, "[大文件/本地路径引用] path="));
      ASSERT_TRUE(NULL != strstr(pcOutBuf, "name=huge_scan.png"));
      ASSERT_TRUE(NULL != strstr(pcOutBuf, "name=forced_ref.png"));
      dm_free_tag(pcOutBuf);

      /* 经真实 bf_acp_send_prompt 下发也必须返回 0 image / 2 resource_link */
      stPrompt.u32SlotID = u32SlotAfterCancel;
      stPrompt.i64TurnID = 958;
      stPrompt.pcText = "Check huge path refs";
      stPrompt.pastAttachments = astPathRef;
      stPrompt.u32AttachmentCount = 2u;
      memset(&stPathRes, 0, sizeof(stPathRes));
      ASSERT_EQ(bf_acp_send_prompt(&stPrompt, &stPathRes), DM_OK);
      ASSERT_EQ(stPathRes.u32ImageSentCount, 0u);
      ASSERT_EQ(stPathRes.u32ResourceLinkCount, 2u);
      for (iWait = 0; (iWait < 100) && (stRec.u32TurnDoneCount < 3u); iWait++)
      {
        run_loop_ms(50u);
      }
      ASSERT_EQ(stRec.u32TurnDoneCount, 3u);
    }
  }

  bf_api_acp_fini();
  run_loop_ms(100u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  run_loop_ms(50u);
  acp_test_path_env_teardown(&stPathEnv);
  (void)dm_fs_rm_rf(acDataDir);
  g_acActiveDataDir[0] = '\0';
  return 0;
}

/* ========================================================================== */
/* 用例 6：Phase 3 ACP 实时遥测打点（TTFT / TPS / 缓存命中率 / elapsed / 轮末真值） */
/* ========================================================================== */

typedef struct tel_push_cap
{
  uint32 u32StreamCount;
  uint32 u32MetricCount;
  char acLastStream[1024];
  char acLastMetric[1024];
} tel_push_cap_st;

extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);

static int on_tel_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                            dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  tel_push_cap_st *pstC = (tel_push_cap_st *)pvUser;
  const char *pcPayload = (const char *)pvJson;
  size_t uCopy = 0u;
  (void)u64ConnID;
  if ((NULL == pstC) || (NULL == pcPayload))
    return DM_OK;
  if ((uint16)BF_TOPIC_TURN_STREAM == u16TopicID)
  {
    pstC->u32StreamCount++;
    uCopy = (u32Len < sizeof(pstC->acLastStream) - 1u) ? (size_t)u32Len
                                                       : (sizeof(pstC->acLastStream) - 1u);
    memcpy(pstC->acLastStream, pcPayload, uCopy);
    pstC->acLastStream[uCopy] = '\0';
  }
  else if ((uint16)BF_CHAT_TOPIC_TURN_METRIC == u16TopicID)
  {
    pstC->u32MetricCount++;
    uCopy = (u32Len < sizeof(pstC->acLastMetric) - 1u) ? (size_t)u32Len
                                                       : (sizeof(pstC->acLastMetric) - 1u);
    memcpy(pstC->acLastMetric, pcPayload, uCopy);
    pstC->acLastMetric[uCopy] = '\0';
  }
  return DM_OK;
}

static int test_p3_acp_realtime_telemetry_and_gemini_guard(void)
{
  bf_api_acp_hooks_st stHooks;
  bf_svc_push_hooks_st stPushHooks;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_update_ev_st stEv;
  tel_push_cap_st stCap;
  int64 i64NowMono = 0;
  char acUsageJson[384];
  const char *pcThought =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s_tel\","
      "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"text\":\"Thinking step "
      "one...\"}}}}";
  const char *pcMsg =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s_tel\","
      "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"text\":\"Hello "
      "telemetry streaming world!\"}}}}";
  const char *pcUsage =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s_tel\","
      "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":12000,\"size\":200000,"
      "\"input_tokens\":1000,\"cached_input_tokens\":400,\"output_tokens\":0}}}";
  const char *pcUsageZero =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s_tel\","
      "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":50,\"size\":0}}}";
  const char *pcPromptDone =
      "{\"jsonrpc\":\"2.0\",\"id\":77,\"result\":{\"stopReason\":\"end_turn\","
      "\"usage\":{\"inputTokens\":2000,\"outputTokens\":250,\"cachedReadTokens\":1000}}}";

  memset(&stCap, 0, sizeof(stCap));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = on_tel_push_send;
  stPushHooks.pvUser = &stCap;
  ASSERT_EQ(bf_svc_push_init(&stPushHooks), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add(1u, 0u), DM_OK);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.bRecordUsageToM6 = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 验证 gemini-api 路径防误判辅助函数 */
  ASSERT_EQ(bf_acp__is_excluded_gemini_api("gemini-api"), DM_TRUE);
  ASSERT_EQ(bf_acp__is_excluded_gemini_api("/usr/local/bin/gemini-api"), DM_TRUE);
  ASSERT_EQ(bf_acp__is_excluded_gemini_api("C:\\tools\\GEMINI-API.EXE"), DM_TRUE);
  ASSERT_EQ(bf_acp__is_excluded_gemini_api("/opt/homebrew/bin/gemini"), DM_FALSE);

  /* 准备活动槽位并打点 prompt 开始时间（向前回拨 250ms 以确保确定性） */
  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->hProc = BF_PROC_H_INVALID;
  pstSlot->i64ProjID = 10;
  pstSlot->i64ConvID = 20;
  pstSlot->i64BotID = 30;
  pstSlot->i64ActiveTurnID = 40;
  pstSlot->u64PromptReqID = 77u;
  pstSlot->u32ActiveTurns = 1u;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "codex");
  bf_str_copy(pstSlot->acModel, sizeof(pstSlot->acModel), "gpt-6.2-sol");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "s_tel");

  bf_acp__telemetry_on_prompt_start(pstSlot);
  i64NowMono = (int64)(uint64)bf_now_mono_ms();
  pstSlot->i64PromptStartMs = i64NowMono - 250;

  /* 1. 首片非空思考输出到达 -> 计算真实 TTFT >= 250ms，按字节估算 output_tps > 0，推流式事件 */
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcThought, strlen(pcThought), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_THOUGHT_CHUNK);
  ASSERT_TRUE(stEv.i64TtftMs >= 240);
  ASSERT_TRUE(stEv.i64ElapsedMs >= 240);
  ASSERT_TRUE(isfinite(stEv.dOutputTps) && (stEv.dOutputTps > 0.0));
  ASSERT_TRUE(stCap.u32StreamCount >= 1u);
  ASSERT_TRUE(NULL != strstr(stCap.acLastStream, "\"ttft_ms\":"));
  ASSERT_TRUE(NULL != strstr(stCap.acLastStream, "\"output_tps\":"));
  ASSERT_TRUE(NULL != strstr(stCap.acLastStream, "\"elapsed_ms\":"));
  ASSERT_TRUE(stCap.u32MetricCount >= 1u);
  ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"ttft_ms\":"));
  ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"cached_input_tokens\":"));

  /* 2. 文本输出到达 -> 保留首个 TTFT，持续估算 output_tps */
  {
    int64 i64FirstTtft = stEv.i64TtftMs;
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcMsg, strlen(pcMsg), &stEv), DM_OK);
    ASSERT_EQ(stEv.eKind, BF_ACP_U_TEXT_CHUNK);
    ASSERT_EQ(stEv.i64TtftMs, i64FirstTtft);
    ASSERT_TRUE(stEv.dOutputTps > 0.0);
  }

  /* 3. codex 包含式 usage_update -> 算 cache_hit_rate=0.4 且不抹零 TTFT */
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcUsage, strlen(pcUsage), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_USAGE);
  ASSERT_TRUE(stEv.i64TtftMs >= 240);
  ASSERT_TRUE(fabs(stEv.dCacheHitRate - 0.4) < 1e-4);
  ASSERT_TRUE(stEv.dOutputTps > 0.0);
  ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"cache_hit_rate\":0.4000"));
  ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"cached_input_tokens\":400"));

  /* 4. usage_update(size=0) -> u32ContextPct==0 (BF-256) 且绝不抹零既有 TTFT / cache_hit_rate */
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcUsageZero, strlen(pcUsageZero), &stEv), DM_OK);
  ASSERT_EQ(stEv.u32ContextPct, 0u);
  ASSERT_TRUE(stEv.i64TtftMs >= 240);
  ASSERT_TRUE(fabs(stEv.dCacheHitRate - 0.4) < 1e-4);

  /* 5. 轮末 session/prompt 响应带真值 /result/usage -> 刷新 output_tps & cache_hit_rate=0.5
   * 并推送最终指标 */
  pstSlot->i64FirstChunkMonoMs = (int64)(uint64)bf_now_mono_ms() - 500;
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcPromptDone, strlen(pcPromptDone), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_TURN_DONE);
  ASSERT_EQ(stEv.u64InputTokens, 2000u);
  ASSERT_EQ(stEv.u64OutputTokens, 250u);
  ASSERT_EQ(stEv.u64CacheReadTokens, 1000u);
  ASSERT_TRUE(stEv.i64TtftMs >= 240);
  ASSERT_TRUE(stEv.i64ElapsedMs >= 240);
  ASSERT_TRUE(fabs(stEv.dCacheHitRate - 0.5) < 1e-4);
  ASSERT_TRUE((stEv.dOutputTps > 100.0) && (stEv.dOutputTps < 1000.0));
  ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"input_tokens\":2000"));
  ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"output_tokens\":250"));
  ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"cached_input_tokens\":1000"));
  ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"cache_hit_rate\":0.5000"));

  memset(acUsageJson, 0, sizeof(acUsageJson));
  bf_acp__telemetry_format_usage_json(pstSlot, &stEv, acUsageJson, sizeof(acUsageJson));
  ASSERT_TRUE(NULL != strstr(acUsageJson, "\"ttft_ms\":"));
  ASSERT_TRUE(NULL != strstr(acUsageJson, "\"output_tps\":"));
  ASSERT_TRUE(NULL != strstr(acUsageJson, "\"cache_hit_rate\":0.5000"));
  ASSERT_TRUE(NULL != strstr(acUsageJson, "\"elapsed_ms\":"));
  ASSERT_TRUE(NULL != strstr(acUsageJson, "\"cached_input_tokens\":1000"));

  /* 6. agy 分列式口径：in=3058, cached=12636 -> 12636 / (3058 + 12636) ~= 0.8051（绝不钳位成 1.0）
   */
  {
    const char *pcAgyDone =
        "{\"jsonrpc\":\"2.0\",\"id\":78,\"result\":{\"stopReason\":\"end_turn\","
        "\"usage\":{\"inputTokens\":3058,\"outputTokens\":120,\"cachedReadTokens\":12636}}}";
    bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
    pstSlot->u64PromptReqID = 78u;
    pstSlot->u32ActiveTurns = 1u;
    bf_acp__telemetry_on_prompt_start(pstSlot);
    pstSlot->i64PromptStartMs = (int64)(uint64)bf_now_mono_ms() - 400;
    pstSlot->i64FirstChunkMonoMs = (int64)(uint64)bf_now_mono_ms() - 200;
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcAgyDone, strlen(pcAgyDone), &stEv), DM_OK);
    ASSERT_EQ(stEv.eKind, BF_ACP_U_TURN_DONE);
    ASSERT_TRUE(fabs(stEv.dCacheHitRate - (12636.0 / (3058.0 + 12636.0))) < 1e-4);
    ASSERT_TRUE(stEv.dCacheHitRate < 0.81);
    ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"cache_hit_rate\":0.8051"));
  }

  /* 7. claude 分列式含 cacheCreateTokens：in=1000, cached=6000, create=3000 -> 0.6000 */
  {
    const char *pcClaudeDone =
        "{\"jsonrpc\":\"2.0\",\"id\":79,\"result\":{\"stopReason\":\"end_turn\","
        "\"usage\":{\"inputTokens\":1000,\"outputTokens\":100,\"cacheReadTokens\":6000,"
        "\"cacheCreateTokens\":3000}}}";
    bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "claude");
    pstSlot->u64PromptReqID = 79u;
    pstSlot->u32ActiveTurns = 1u;
    bf_acp__telemetry_on_prompt_start(pstSlot);
    pstSlot->i64PromptStartMs = (int64)(uint64)bf_now_mono_ms() - 400;
    pstSlot->i64FirstChunkMonoMs = (int64)(uint64)bf_now_mono_ms() - 200;
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcClaudeDone, strlen(pcClaudeDone), &stEv), DM_OK);
    ASSERT_TRUE(fabs(stEv.dCacheHitRate - 0.6) < 1e-4);
  }

  /* 8. codex 包含式（10000/8000 -> 0.80）及 cached > in 兜底（2000/6000 -> 0.75） */
  {
    const char *pcCodexNorm =
        "{\"jsonrpc\":\"2.0\",\"id\":80,\"result\":{\"stopReason\":\"end_turn\","
        "\"usage\":{\"inputTokens\":10000,\"outputTokens\":80,\"cachedInputTokens\":8000}}}";
    const char *pcCodexOver =
        "{\"jsonrpc\":\"2.0\",\"id\":81,\"result\":{\"stopReason\":\"end_turn\","
        "\"usage\":{\"inputTokens\":2000,\"outputTokens\":80,\"cachedInputTokens\":6000}}}";
    bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "codex");
    pstSlot->u64PromptReqID = 80u;
    pstSlot->u32ActiveTurns = 1u;
    bf_acp__telemetry_on_prompt_start(pstSlot);
    pstSlot->i64PromptStartMs = (int64)(uint64)bf_now_mono_ms() - 400;
    pstSlot->i64FirstChunkMonoMs = (int64)(uint64)bf_now_mono_ms() - 200;
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcCodexNorm, strlen(pcCodexNorm), &stEv), DM_OK);
    ASSERT_TRUE(fabs(stEv.dCacheHitRate - 0.8) < 1e-4);

    pstSlot->u64PromptReqID = 81u;
    pstSlot->u32ActiveTurns = 1u;
    bf_acp__telemetry_on_prompt_start(pstSlot);
    pstSlot->i64PromptStartMs = (int64)(uint64)bf_now_mono_ms() - 400;
    pstSlot->i64FirstChunkMonoMs = (int64)(uint64)bf_now_mono_ms() - 200;
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcCodexOver, strlen(pcCodexOver), &stEv), DM_OK);
    ASSERT_TRUE(fabs(stEv.dCacheHitRate - 0.75) < 1e-4);
  }

  /* 9. 无流式正文输出轮（如 /compact，i64FirstChunkMonoMs == 0）绝不伪算 output_tps，保持 0.0 */
  {
    const char *pcNoChunkDone =
        "{\"jsonrpc\":\"2.0\",\"id\":82,\"result\":{\"stopReason\":\"end_turn\","
        "\"usage\":{\"inputTokens\":4000,\"outputTokens\":180,\"cachedReadTokens\":1000}}}";
    bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
    pstSlot->u64PromptReqID = 82u;
    pstSlot->u32ActiveTurns = 1u;
    bf_acp__telemetry_on_prompt_start(pstSlot);
    pstSlot->i64PromptStartMs = (int64)(uint64)bf_now_mono_ms() - 300;
    ASSERT_EQ(pstSlot->i64FirstChunkMonoMs, 0);
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcNoChunkDone, strlen(pcNoChunkDone), &stEv), DM_OK);
    ASSERT_EQ(stEv.eKind, BF_ACP_U_TURN_DONE);
    ASSERT_TRUE(stEv.i64ElapsedMs >= 290);
    ASSERT_TRUE(fabs(stEv.dOutputTps) < 1e-9);
    ASSERT_TRUE(fabs(pstSlot->dLastOutputTps) < 1e-9);
    ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"output_tps\":0.00"));
  }

  pstSlot->bUsed = DM_FALSE;
  bf_api_acp_fini();
  bf_svc_push_fini();
  printf("[PASS] P3 ACP real-time telemetry (ttft/tps/cache_hit_rate/elapsed/turn_done)\n");
  return 0;
}

/* ========================================================================== */
/* 用例 7：BF-451 OpenCode 原生 ACP 适配与 configOptions 模型/档位/模式回退解析 */
/* ========================================================================== */

static int test_opencode_acp_config_options_fallback(const char *pcSelfExe)
{
  char acTmp[256];
  char acDataDir[384];
  acp_test_path_env_st stPathEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_api_acp_hooks_st stHooks;
  acp_test_rec_st stRec;
  bf_acp_cmd_req_st stCmdReq;
  bf_acp_spawn_req_st stSpawn;
  bf_acp_cmd_spec_st stSpec;
  bf_acp_slot_view_st stView;
  bf_acp_trace_item_st astTraces[32];
  bf_cat_runtime_model_st astRtModels[8];
  bf_cat_runtime_thoughts_st stTh;
  char acDefModel[128];
  uint32 u32RtCnt = 0u;
  uint32 u32TraceCnt = 0u;
  uint32 u32Slot = 0u;
  uint32 u32K = 0u;
  bool_t bSawModelOpt = DM_FALSE;
  bool_t bSawEffortOpt = DM_FALSE;
  bool_t bSawModeBuild = DM_FALSE;
  int iWait = 0;

  /* 1. 验证 opencode 命令构建与 default -> build 权限模式兜底映射 */
  memset(&stCmdReq, 0, sizeof(stCmdReq));
  stCmdReq.pcVendor = "opencode";
  stCmdReq.pcPermMode = "build";
  ASSERT_EQ(bf_acp_build_cmd(&stCmdReq, &stSpec), DM_OK);
  ASSERT_STR_EQ(stSpec.acExe, "opencode");
  ASSERT_EQ(stSpec.u32ArgCount, 1u);
  ASSERT_STR_EQ(stSpec.aacArgs[0], "acp");
  ASSERT_STR_EQ(stSpec.acModel, "opencode/big-pickle");
  ASSERT_STR_EQ(stSpec.acPermMode, "build");
  ASSERT_EQ(stSpec.bSkipPerms, DM_FALSE);

  stCmdReq.pcPermMode = "plan";
  ASSERT_EQ(bf_acp_build_cmd(&stCmdReq, &stSpec), DM_OK);
  ASSERT_STR_EQ(stSpec.acPermMode, "plan");

  ASSERT_STR_EQ(bf_acp__map_perm_mode_to_acp("opencode", "default"), "build");
  ASSERT_STR_EQ(bf_acp__map_perm_mode_to_acp("opencode", "plan"), "plan");

  /* 2. 直接验证 bf_acp__ingest_session_models 在 models:null 时通过 configOptions 回退解析 */
  {
    static const char s_acOcSessResp[] =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"sessionId\":\"sess_direct\","
        "\"models\":null,\"configOptions\":["
        "{\"id\":\"model\",\"category\":\"model\",\"currentValue\":\"google-ai-plan/"
        "gemini-4-neon\","
        "\"options\":[{\"value\":\"google-ai-plan/gemini-4-neon\","
        "\"name\":\"Google AI Ultra plan / Gemini 4 Neon\"},"
        "{\"value\":\"opencode/big-pickle\",\"name\":\"OpenCode Big Pickle\"}]},"
        "{\"id\":\"effort\",\"category\":\"thought_level\",\"currentValue\":\"default\","
        "\"options\":[{\"value\":\"low\",\"name\":\"Low\"},{\"value\":\"medium\",\"name\":"
        "\"Medium\"},"
        "{\"value\":\"high\",\"name\":\"High\"},{\"value\":\"xhigh\",\"name\":\"XHigh\"}]},"
        "{\"id\":\"mode\",\"category\":\"mode\",\"currentValue\":\"build\","
        "\"options\":[{\"value\":\"build\",\"name\":\"Build\"},{\"value\":\"plan\",\"name\":"
        "\"Plan\"}]}]}}";
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(s_acOcSessResp, strlen(s_acOcSessResp), 0u, &iErr);
    ASSERT_TRUE(NULL != pstDoc);
    catalog_runtime_models_clear();
    ASSERT_EQ(bf_acp__ingest_session_models("opencode", dm_json_doc_root(pstDoc)), DM_TRUE);
    dm_json_doc_free(pstDoc);

    memset(acDefModel, 0, sizeof(acDefModel));
    memset(astRtModels, 0, sizeof(astRtModels));
    ASSERT_EQ(catalog_runtime_models_get("opencode", acDefModel, sizeof(acDefModel), astRtModels,
                                         8u, &u32RtCnt),
              DM_TRUE);
    ASSERT_STR_EQ(acDefModel, "google-ai-plan/gemini-4-neon");
    ASSERT_EQ(u32RtCnt, 2u);
    ASSERT_STR_EQ(astRtModels[0].acModelID, "google-ai-plan/gemini-4-neon");
    ASSERT_STR_EQ(astRtModels[0].acDisplayName, "Google AI Ultra plan / Gemini 4 Neon");
    ASSERT_EQ(astRtModels[0].u32ContextWindow, 1048576u);
    ASSERT_STR_EQ(astRtModels[1].acModelID, "opencode/big-pickle");
    ASSERT_EQ(astRtModels[1].u32ContextWindow, 200000u);

    memset(&stTh, 0, sizeof(stTh));
    ASSERT_EQ(catalog_runtime_thoughts_get("opencode", &stTh), DM_TRUE);
    ASSERT_STR_EQ(stTh.acCurrent, "default");
    ASSERT_EQ(stTh.u32Count, 4u);
    ASSERT_STR_EQ(stTh.aacLevels[0], "low");
    ASSERT_STR_EQ(stTh.aacLevels[3], "xhigh");
    catalog_runtime_models_clear();
  }

  /* 3. 全链路拉起 Mock opencode acp：验证 session/new + configOptions 下发 + default->build 兜底 */
  acp_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDataDir, sizeof(acDataDir), "%s/bf_p3_opencode_acp_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 1000000ull));
  ASSERT_EQ(dm_fs_mkdir_p(acDataDir, 0755), DM_OK);
  (void)snprintf(g_acActiveDataDir, sizeof(g_acActiveDataDir), "%s", acDataDir);
  ASSERT_EQ(acp_test_path_env_setup(&stPathEnv, pcSelfExe), DM_OK);
  g_pstActivePathEnv = &stPathEnv;

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDataDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_acp_ready;
  stHooks.pfOnUpdate = on_acp_update;
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.bRecordUsageToM6 = DM_FALSE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.pcVendor = "opencode";
  stSpawn.pcPermMode = "build";
  stSpawn.pcModel = "google-ai-plan/gemini-4-neon";
  stSpawn.pcEffort = "high";
  stSpawn.pcEnvFp = "env_oc";
  stSpawn.pcCwd = acDataDir;
  stSpawn.i64ProjID = 21;
  stSpawn.i64BotID = 91;
  stSpawn.i64ConvID = 901;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32Slot), DM_OK);
  for (iWait = 0; (iWait < 100) && (stRec.u32ReadyCalls < 1u); iWait++)
  {
    run_loop_ms(50u);
  }
  ASSERT_EQ(stRec.u32ReadyCalls, 1u);
  ASSERT_EQ(stRec.iLastReadyRc, DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32Slot, &stView), DM_OK);
  ASSERT_EQ(stView.stCaps.bCapConfigOptions, DM_TRUE);
  ASSERT_EQ(stView.stCaps.bCapLoadSession, DM_TRUE);
  ASSERT_STR_EQ(stView.acEffort, "high");

  /* 验证运行态模型与思考档位均已由 configOptions 自动灌入 catalog */
  memset(acDefModel, 0, sizeof(acDefModel));
  memset(astRtModels, 0, sizeof(astRtModels));
  ASSERT_EQ(catalog_runtime_models_get("opencode", acDefModel, sizeof(acDefModel), astRtModels, 8u,
                                       &u32RtCnt),
            DM_TRUE);
  ASSERT_STR_EQ(acDefModel, "google-ai-plan/gemini-4-neon");
  ASSERT_EQ(u32RtCnt, 2u);

  memset(&stTh, 0, sizeof(stTh));
  ASSERT_EQ(catalog_runtime_thoughts_get("opencode", &stTh), DM_TRUE);
  ASSERT_STR_EQ(stTh.acCurrent, "medium");
  ASSERT_EQ(stTh.u32Count, 4u);

  /* 验证 session/set_config_option 下发了 model / effort / mode(build) */
  ASSERT_EQ(bf_acp_trace_list(0, astTraces, 32u, &u32TraceCnt), DM_OK);
  for (u32K = 0u; u32K < u32TraceCnt; u32K++)
  {
    if (0 != strcmp(astTraces[u32K].acDir, "tx"))
      continue;
    if ((NULL != strstr(astTraces[u32K].acFrame, "session/set_config_option")) &&
        (NULL != strstr(astTraces[u32K].acFrame, "\"configId\":\"model\"")) &&
        (NULL != strstr(astTraces[u32K].acFrame, "\"value\":\"google-ai-plan/gemini-4-neon\"")))
    {
      bSawModelOpt = DM_TRUE;
    }
    if ((NULL != strstr(astTraces[u32K].acFrame, "session/set_config_option")) &&
        (NULL != strstr(astTraces[u32K].acFrame, "\"configId\":\"effort\"")) &&
        (NULL != strstr(astTraces[u32K].acFrame, "\"value\":\"high\"")))
    {
      bSawEffortOpt = DM_TRUE;
    }
    if ((NULL != strstr(astTraces[u32K].acFrame, "session/set_config_option")) &&
        (NULL != strstr(astTraces[u32K].acFrame, "\"configId\":\"mode\"")) &&
        (NULL != strstr(astTraces[u32K].acFrame, "\"value\":\"build\"")))
    {
      bSawModeBuild = DM_TRUE;
    }
  }
  ASSERT_EQ(bSawModelOpt, DM_TRUE);
  ASSERT_EQ(bSawEffortOpt, DM_TRUE);
  ASSERT_EQ(bSawModeBuild, DM_TRUE);

  bf_api_acp_fini();
  run_loop_ms(100u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  run_loop_ms(50u);
  catalog_runtime_models_clear();
  acp_test_path_env_teardown(&stPathEnv);
  (void)dm_fs_rm_rf(acDataDir);
  g_acActiveDataDir[0] = '\0';
  printf("[PASS] BF-451 OpenCode ACP configOptions fallback (models:null + effort + build/plan)\n");
  return 0;
}

/* ========================================================================== */
/* 用例 8：BF-474 上下文窗口与 Token 遥测全链路回归（R1/R2/R3/R4/R5/R7）        */
/* ========================================================================== */

static int test_bf474_context_window_and_telemetry(void)
{
  bf_svc_push_hooks_st stPushHooks;
  bf_api_acp_hooks_st stHooks;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_update_ev_st stEv;
  tel_push_cap_st stCap;
  char acUsageJson[512];

  /* 1. R7: catalog_resolve_context_window 单一真源校验 */
  ASSERT_EQ(catalog_resolve_context_window("agy", "gemini-4-neon-high"), 1048576u);
  ASSERT_EQ(catalog_resolve_context_window("claude", "claude-opus-4-6"), 200000u);
  ASSERT_EQ(catalog_resolve_context_window("claude", "claude-sonnet-4-6[1m]"), 1000000u);
  ASSERT_EQ(catalog_resolve_context_window("claude", "claude-opus-4-6-1m"), 1000000u);
  ASSERT_EQ(catalog_resolve_context_window("codex", "gpt-5-codex"), 400000u);
  ASSERT_EQ(catalog_resolve_context_window("codex", "gpt-5.4"), 1000000u);
  ASSERT_EQ(catalog_resolve_context_window("codex", "gpt-5.4-mini"), 400000u);
  ASSERT_EQ(catalog_resolve_context_window("deepseek", "deepseek-reasoner"), 131072u);
  ASSERT_EQ(catalog_resolve_context_window("opencode", "opencode/big-pickle"), 200000u);
  ASSERT_EQ(catalog_resolve_context_window("opencode", "google-ai-plan/gemini-4-neon"), 1048576u);

  /* Codex model/list 探测窗口不再写死 0 */
  {
    static const char s_acCodexModels[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"data\":["
        "{\"id\":\"gpt-5-codex\",\"displayName\":\"GPT-5 Codex\",\"isDefault\":true},"
        "{\"id\":\"gpt-5.4\",\"displayName\":\"GPT-5.4\",\"contextWindow\":1000000}]}}";
    dm_json_doc_t *pstDoc = dm_json_read(s_acCodexModels, strlen(s_acCodexModels), 0u, NULL);
    bf_cat_runtime_model_st astM[8];
    char acDef[128];
    uint32 u32Cnt = 0u;
    ASSERT_TRUE(NULL != pstDoc);
    catalog_runtime_models_clear();
    ASSERT_EQ(bf_acp__codex_ingest_model_list(dm_json_doc_root(pstDoc)), DM_TRUE);
    dm_json_doc_free(pstDoc);
    memset(astM, 0, sizeof(astM));
    ASSERT_EQ(catalog_runtime_models_get("codex", acDef, sizeof(acDef), astM, 8u, &u32Cnt),
              DM_TRUE);
    ASSERT_EQ(u32Cnt, 2u);
    ASSERT_EQ(astM[0].u32ContextWindow, 400000u);
    ASSERT_EQ(astM[1].u32ContextWindow, 1000000u);
    catalog_runtime_models_clear();
  }

  memset(&stCap, 0, sizeof(stCap));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = on_tel_push_send;
  stPushHooks.pvUser = &stCap;
  ASSERT_EQ(bf_svc_push_init(&stPushHooks), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add(1u, 0u), DM_OK);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.bRecordUsageToM6 = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->hProc = BF_PROC_H_INVALID;
  pstSlot->i64ProjID = 10;
  pstSlot->i64ConvID = 200;
  pstSlot->i64BotID = 300;
  pstSlot->i64ActiveTurnID = 400;
  pstSlot->u32ActiveTurns = 1u;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_str_copy(pstSlot->acModel, sizeof(pstSlot->acModel), "gemini-4-neon-high");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "s_bf474");

  /* 2. R1: Turn 1 usage_update(50000/200000) -> Turn 2 prompt_start + stream chunk 绝不归零 */
  {
    const char *pcU1 =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s_bf474\","
        "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":50000,\"size\":200000}}}";
    const char *pcChunk2 =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s_bf474\","
        "\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
        "\"content\":{\"text\":\"Turn 2 streaming...\"}}}}";
    bf_acp__telemetry_on_prompt_start(pstSlot);
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcU1, strlen(pcU1), &stEv), DM_OK);
    ASSERT_EQ(pstSlot->u64LastUsedTokens, 50000u);
    ASSERT_EQ(pstSlot->u64LastContextWindow, 200000u);
    ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"used_tokens\":50000"));
    ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"context_known\":true"));

    bf_acp__telemetry_on_prompt_start(pstSlot);
    ASSERT_EQ(pstSlot->u64LastUsedTokens, 50000u);
    ASSERT_EQ(pstSlot->u64LastContextWindow, 200000u);
    ASSERT_EQ(pstSlot->bHasContextThisTurn, DM_FALSE);
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcChunk2, strlen(pcChunk2), &stEv), DM_OK);
    ASSERT_EQ(stEv.u64UsedTokens, 50000u);
    ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"used_tokens\":50000"));
    ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"context_known\":false"));
  }

  /* 3. R3: agy 单步(0 工具)分列式估算 vs 多工具步(3 工具)绝不用 1.48M 累计值覆盖 */
  {
    const char *pcSingleDone =
        "{\"jsonrpc\":\"2.0\",\"id\":101,\"result\":{\"stopReason\":\"end_turn\","
        "\"usage\":{\"inputTokens\":2175,\"outputTokens\":39,\"cachedReadTokens\":16839}}}";
    const char *pcToolCall =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s_bf474\","
        "\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"tc1\",\"title\":\"read\"}}}";
    const char *pcMultiDone =
        "{\"jsonrpc\":\"2.0\",\"id\":102,\"result\":{\"stopReason\":\"end_turn\","
        "\"usage\":{\"inputTokens\":83636,\"outputTokens\":11873,\"cachedReadTokens\":1395478}}}";
    pstSlot->u64LastUsedTokens = 0u;
    pstSlot->u64LastContextWindow = 0u;
    pstSlot->u64PromptReqID = 101u;
    pstSlot->u32ActiveTurns = 1u;
    bf_acp__telemetry_on_prompt_start(pstSlot);
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcSingleDone, strlen(pcSingleDone), &stEv), DM_OK);
    ASSERT_EQ(stEv.u64UsedTokens, 19014u);
    ASSERT_EQ(stEv.u64ContextWindow, 1048576u);
    ASSERT_STR_EQ(stEv.acContextSource, "estimated");
    ASSERT_EQ(pstSlot->u64LastUsedTokens, 19014u);

    memset(acUsageJson, 0, sizeof(acUsageJson));
    bf_acp__telemetry_format_usage_json(pstSlot, &stEv, acUsageJson, sizeof(acUsageJson));
    ASSERT_TRUE(NULL != strstr(acUsageJson, "\"used_tokens\":19014"));
    ASSERT_TRUE(NULL != strstr(acUsageJson, "\"context_window\":1048576"));
    ASSERT_TRUE(NULL != strstr(acUsageJson, "\"context_source\":\"estimated\""));

    pstSlot->u64PromptReqID = 102u;
    pstSlot->u32ActiveTurns = 1u;
    bf_acp__telemetry_on_prompt_start(pstSlot);
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcToolCall, strlen(pcToolCall), &stEv), DM_OK);
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcToolCall, strlen(pcToolCall), &stEv), DM_OK);
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcToolCall, strlen(pcToolCall), &stEv), DM_OK);
    ASSERT_EQ(pstSlot->u32ToolCallsThisTurn, 3u);
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcMultiDone, strlen(pcMultiDone), &stEv), DM_OK);
    ASSERT_EQ(pstSlot->u64LastUsedTokens, 19014u);
    ASSERT_EQ(stEv.u64UsedTokens, 19014u);
  }

  /* 4. R5-2 & R5-3: Claude usage_update 不污染 input_tokens、读 cost.amount；result.usage
   * 补全缓存字段 */
  {
    const char *pcClaudeUsage =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s_bf474\","
        "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":42000,\"size\":200000,"
        "\"cost\":{\"amount\":0.05,\"currency\":\"USD\"}}}}";
    const char *pcClaudeDone =
        "{\"jsonrpc\":\"2.0\",\"id\":103,\"result\":{\"stopReason\":\"end_turn\","
        "\"usage\":{\"input_tokens\":1200,\"output_tokens\":300,"
        "\"cache_read_input_tokens\":8000,\"cache_creation_input_tokens\":2000,"
        "\"reasoning_tokens\":500}}}";
    bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "claude");
    bf_str_copy(pstSlot->acModel, sizeof(pstSlot->acModel), "claude-opus-4-6");
    pstSlot->u64PromptReqID = 103u;
    pstSlot->u32ActiveTurns = 1u;
    bf_acp__telemetry_on_prompt_start(pstSlot);
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcClaudeUsage, strlen(pcClaudeUsage), &stEv), DM_OK);
    ASSERT_EQ(stEv.u64UsedTokens, 42000u);
    ASSERT_EQ(pstSlot->u64LastRawIn, 0u);
    ASSERT_TRUE(fabs(pstSlot->dLastCostUsd - 0.05) < 1e-6);

    ASSERT_EQ(bf_acp_decode_update_line(1u, pcClaudeDone, strlen(pcClaudeDone), &stEv), DM_OK);
    ASSERT_EQ(stEv.u64InputTokens, 1200u);
    ASSERT_EQ(stEv.u64OutputTokens, 300u);
    ASSERT_EQ(stEv.u64CacheReadTokens, 8000u);
    ASSERT_EQ(stEv.u64CacheCreateTokens, 2000u);
    ASSERT_EQ(stEv.u64ReasoningTokens, 500u);
    ASSERT_EQ(stEv.u64UsedTokens, 42000u);
  }

  /* 5. R5-1: 缺省 size 不丢弃 used 且不触发显式 size:0；显式 size:0 保持 TC-BF-256 pct==0 */
  {
    const char *pcNoSize =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s_bf474\","
        "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":33000}}}";
    const char *pcZeroSize =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s_bf474\","
        "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":50,\"size\":0}}}";
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcNoSize, strlen(pcNoSize), &stEv), DM_OK);
    ASSERT_EQ(stEv.bExplicitZeroWin, DM_FALSE);
    ASSERT_EQ(pstSlot->u64LastUsedTokens, 33000u);
    ASSERT_TRUE(stEv.u32ContextPct > 0u);

    ASSERT_EQ(bf_acp_decode_update_line(1u, pcZeroSize, strlen(pcZeroSize), &stEv), DM_OK);
    ASSERT_EQ(stEv.bExplicitZeroWin, DM_TRUE);
    ASSERT_EQ(stEv.u32ContextPct, 0u);
  }

  /* 6. R5-4: Codex thread/tokenUsage/updated 缺 last 时禁回退 total */
  {
    const char *pcCodexTotalOnly =
        "{\"jsonrpc\":\"2.0\",\"method\":\"thread/tokenUsage/updated\",\"params\":{"
        "\"threadId\":\"t1\",\"tokenUsage\":{\"total\":{\"inputTokens\":900000,"
        "\"outputTokens\":50000,\"totalTokens\":950000},\"modelContextWindow\":400000}}}";
    const char *pcCodexWithLast =
        "{\"jsonrpc\":\"2.0\",\"method\":\"thread/tokenUsage/updated\",\"params\":{"
        "\"threadId\":\"t1\",\"tokenUsage\":{\"last\":{\"inputTokens\":30000,"
        "\"outputTokens\":2000,\"totalTokens\":32000},\"modelContextWindow\":400000}}}";
    bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "codex");
    pstSlot->u64LastUsedTokens = 24000u;
    pstSlot->u64LastContextWindow = 0u;
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcCodexTotalOnly, strlen(pcCodexTotalOnly), &stEv),
              DM_OK);
    ASSERT_EQ(pstSlot->u64LastUsedTokens, 24000u);
    ASSERT_EQ(pstSlot->u64LastContextWindow, 400000u);

    ASSERT_EQ(bf_acp_decode_update_line(1u, pcCodexWithLast, strlen(pcCodexWithLast), &stEv),
              DM_OK);
    ASSERT_EQ(pstSlot->u64LastUsedTokens, 32000u);
    ASSERT_EQ(stEv.bContextKnown, DM_TRUE);
  }

  /* 7. R5-5: session/load 握手期静默恢复 usage_update 水位（不误触发告警） */
  {
    const char *pcReplayUsage =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s_bf474\","
        "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":88000,\"size\":100000}}}";
    pstSlot->eState = BF_ACP_ST_HANDSHAKING;
    pstSlot->u64LastUsedTokens = 0u;
    pstSlot->u64LastContextWindow = 0u;
    pstSlot->bWatermarkWarned = DM_FALSE;
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcReplayUsage, strlen(pcReplayUsage), &stEv), DM_OK);
    ASSERT_EQ(stEv.eKind, BF_ACP_U_UNKNOWN);
    ASSERT_EQ(pstSlot->u64LastUsedTokens, 88000u);
    ASSERT_EQ(pstSlot->u64LastContextWindow, 100000u);
    ASSERT_EQ(pstSlot->bWatermarkWarned, DM_FALSE);
    pstSlot->eState = BF_ACP_ST_READY;
  }

  /* 8. R4: compaction_done 推归零 + bf_acp_reset_conv_context 排空槽位并清零 */
  bf_acp__telemetry_on_compaction_done(pstSlot, 0u);
  ASSERT_EQ(pstSlot->u64LastUsedTokens, 0u);
  ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"used_tokens\":0"));
  ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"context_known\":true"));
  ASSERT_TRUE(NULL != strstr(stCap.acLastMetric, "\"context_source\":\"compacted\""));

  pstSlot->u64LastUsedTokens = 77000u;
  pstSlot->eState = BF_ACP_ST_READY;
  bf_acp_reset_conv_context(pstSlot->i64BotID, pstSlot->i64ConvID, 0u, NULL);
  ASSERT_EQ(pstSlot->u64LastUsedTokens, 0u);
  ASSERT_EQ(pstSlot->eState, BF_ACP_ST_DRAINING);

  pstSlot->bUsed = DM_FALSE;
  bf_api_acp_fini();
  bf_svc_push_fini();
  printf("[PASS] BF-474 context window & telemetry full chain (R1/R2/R3/R4/R5/R7)\n");
  return 0;
}

/* ========================================================================== */
/* 用例 9：BF-475 四家原生轮中插队协议、Handoff 防早退与原子 interrupt_and_send */
/* ========================================================================== */

typedef struct bf475_acp_chat_wait
{
  int iPending;
  int iRc;
  bf_chat_bot_create_out_st stBot;
  bf_chat_msg_send_out_st stSend;
  uint32 u32DispCnt;
  char acLastPrompt[256];
} bf475_acp_chat_wait_st;

static void bf475_acp_on_bot_create(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                                    dm_io void *pvUser)
{
  bf475_acp_chat_wait_st *pstW = (bf475_acp_chat_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stBot = *pstOut;
  }
  pstW->iPending--;
}

static void bf475_acp_on_msg_send(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                                  dm_io void *pvUser)
{
  bf475_acp_chat_wait_st *pstW = (bf475_acp_chat_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stSend = *pstOut;
  }
  pstW->iPending--;
}

static void bf475_acp_on_chat_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp,
                                       dm_io void *pvUser)
{
  bf475_acp_chat_wait_st *pstW = (bf475_acp_chat_wait_st *)pvUser;
  pstW->u32DispCnt++;
  if ((NULL != pstDisp) && (NULL != pstDisp->pcMergedPrompt))
  {
    (void)snprintf(pstW->acLastPrompt, sizeof(pstW->acLastPrompt), "%s", pstDisp->pcMergedPrompt);
  }
}

static bool_t bf475_trace_has_tx(dm_in int64 i64TurnID, dm_in const char *pcSub1,
                                 dm_in const char *pcSub2, dm_in const char *pcSub3)
{
  bf_acp_trace_item_st astT[64];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  memset(astT, 0, sizeof(astT));
  if (DM_OK != bf_acp_trace_list(i64TurnID, astT, 64u, &u32Cnt))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 != strcmp(astT[u32I].acDir, "tx"))
    {
      continue;
    }
    if ((NULL != pcSub1) && (NULL == strstr(astT[u32I].acFrame, pcSub1)))
    {
      continue;
    }
    if ((NULL != pcSub2) && (NULL == strstr(astT[u32I].acFrame, pcSub2)))
    {
      continue;
    }
    if ((NULL != pcSub3) && (NULL == strstr(astT[u32I].acFrame, pcSub3)))
    {
      continue;
    }
    return DM_TRUE;
  }
  return DM_FALSE;
}

static int test_bf475_acp_steer_protocols_and_interrupt(const char *pcSelfExe)
{
  char acTmp[256];
  char acDataDir[384];
  char acDbPath[448];
  bf_svc_proc_opt_st stProcOpt;
  bf_api_acp_hooks_st stHooks;
  bf_proc_spawn_opt_st stPSpawn;
  bf_proc_h hSink = BF_PROC_H_INVALID;
  const char *apcArgs[3];
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_prompt_req_st stReq;
  bf_acp_prompt_res_st stRes;
  bf_acp_update_ev_st stEv;
  acp_rpc_cap_st stRpcCap;
  char acLine[512];

  acp_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDataDir, sizeof(acDataDir), "%s/bf475_acp_steer_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 1000000ull));
  ASSERT_EQ(dm_fs_mkdir_p(acDataDir, 0755), DM_OK);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/bf475_acp.db", acDataDir);

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDataDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.bRecordUsageToM6 = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 1. agent.vendor.list 必须准确吐出 supports_steer 与 steer_mode */
  memset(&stRpcCap, 0, sizeof(stRpcCap));
  ASSERT_EQ(bf_acp_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_AGENT_VENDOR_LIST, "{}", 2u,
                                on_acp_rpc_done, &stRpcCap, NULL),
            DM_OK);
  ASSERT_EQ(stRpcCap.u32Calls, 1u);
  {
    dm_json_doc_t *pstDoc = dm_json_read(stRpcCap.acResp, strlen(stRpcCap.acResp), 0u, NULL);
    const dm_json_val_t *pstRoot = NULL;
    uint32 u32Idx = 0u;
    uint32 u32NativeSeen = 0u;
    uint32 u32NoneSeen = 0u;
    ASSERT_TRUE(NULL != pstDoc);
    pstRoot = dm_json_doc_root(pstDoc);
    for (u32Idx = 0u; u32Idx < 16u; u32Idx++)
    {
      char acPtrId[64];
      char acPtrSup[64];
      char acPtrMode[64];
      const char *pcID = NULL;
      const char *pcMode = NULL;
      bool_t bSup = DM_FALSE;
      (void)snprintf(acPtrId, sizeof(acPtrId), "/vendors/%u/id", (unsigned)u32Idx);
      pcID = dm_json_str(pstRoot, acPtrId, "");
      if ('\0' == pcID[0])
      {
        break;
      }
      (void)snprintf(acPtrSup, sizeof(acPtrSup), "/vendors/%u/supports_steer", (unsigned)u32Idx);
      (void)snprintf(acPtrMode, sizeof(acPtrMode), "/vendors/%u/steer_mode", (unsigned)u32Idx);
      bSup = dm_json_bool(pstRoot, acPtrSup, DM_FALSE);
      pcMode = dm_json_str(pstRoot, acPtrMode, "");
      if ((0 == strcmp(pcID, "agy")) || (0 == strcmp(pcID, "claude")) ||
          (0 == strcmp(pcID, "codex")) || (0 == strcmp(pcID, "opencode")))
      {
        ASSERT_EQ(bSup, DM_TRUE);
        ASSERT_STR_EQ(pcMode, "native");
        u32NativeSeen++;
      }
      else if ((0 == strcmp(pcID, "gemini")) || (0 == strcmp(pcID, "deepseek")))
      {
        ASSERT_EQ(bSup, DM_FALSE);
        ASSERT_STR_EQ(pcMode, "none");
        u32NoneSeen++;
      }
    }
    ASSERT_EQ(u32NativeSeen, 4u);
    ASSERT_EQ(u32NoneSeen, 2u);
    dm_json_doc_free(pstDoc);
  }

  /* 拉起轻量 stdin sink 子进程承接 proc_write（记录真实 TX 帧） */
  apcArgs[0] = pcSelfExe;
  apcArgs[1] = "--mock-sink";
  apcArgs[2] = NULL;
  memset(&stPSpawn, 0, sizeof(stPSpawn));
  stPSpawn.pcLabel = "bf475_sink";
  stPSpawn.pcProgram = pcSelfExe;
  stPSpawn.ppcArgs = apcArgs;
  stPSpawn.pcCwd = acDataDir;
  stPSpawn.u8Kind = BF_PROC_OWNED;
  ASSERT_EQ(proc_spawn_managed(&stPSpawn, &hSink), DM_OK);

  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = hSink;
  pstProc->u32AttachedSlots = 1u;

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->bHandshakeDone = DM_TRUE;
  pstSlot->hProc = hSink;
  pstSlot->i64ProjID = 10;
  pstSlot->i64ConvID = 200;
  pstSlot->i64BotID = 300;

  /* 2. Codex: turn/steer (threadId + expectedTurnId + input) + mismatch 自动降级 turn/start */
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "codex");
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "codex");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "thr_bf475");
  bf_str_copy(pstSlot->acActiveCodexTurnID, sizeof(pstSlot->acActiveCodexTurnID), "ct_old");
  pstSlot->stCaps.bCapSteer = DM_TRUE;
  pstSlot->i64ActiveTurnID = 9001;
  pstSlot->u32ActiveTurns = 1u;
  pstProc->u32ActiveTurns = 1u;

  memset(&stReq, 0, sizeof(stReq));
  memset(&stRes, 0, sizeof(stRes));
  stReq.u32SlotID = 1u;
  stReq.i64ProjID = 10;
  stReq.i64ConvID = 200;
  stReq.i64BotID = 300;
  stReq.i64TurnID = 9001;
  stReq.pcText = "codex steer payload";
  ASSERT_EQ(bf_acp_send_steer(&stReq, &stRes), DM_OK);
  ASSERT_TRUE(stRes.u64RpcReqID > 0u);
  ASSERT_EQ(pstSlot->u64SteerReqID, stRes.u64RpcReqID);
  ASSERT_EQ(bf475_trace_has_tx(9001, "\"method\":\"turn/steer\"", "\"expectedTurnId\":\"ct_old\"",
                               "codex steer payload"),
            DM_TRUE);

  /* 2a. 防撞车守卫：原轮活跃（u32ActiveTurns==1 且未收到 turn/completed）时 steer 报错绝不强发
   * turn/start */
  (void)snprintf(acLine, sizeof(acLine),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"error\":{\"code\":-32002,"
                 "\"message\":\"cannot steer during active /review\"}}",
                 (unsigned long long)stRes.u64RpcReqID);
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, acLine, strlen(acLine)), DM_OK);
  ASSERT_EQ(pstSlot->u64SteerReqID, 0u);
  ASSERT_EQ(pstSlot->u32ActiveTurns, 1u);
  ASSERT_EQ(bf475_trace_has_tx(9001, "\"method\":\"turn/start\"", "\"threadId\":\"thr_bf475\"",
                               "codex steer payload"),
            DM_FALSE);

  /* 2b. 真实乱序：原轮 turn/completed 先到（暂缓结单），随后 mismatch error 触发降级 turn/start */
  memset(&stRes, 0, sizeof(stRes));
  ASSERT_EQ(bf_acp_send_steer(&stReq, &stRes), DM_OK);
  ASSERT_TRUE(stRes.u64RpcReqID > 0u);
  {
    const char *pcDoneFirst =
        "{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\",\"params\":{"
        "\"threadId\":\"thr_bf475\",\"turn\":{\"id\":\"ct_old\",\"status\":\"completed\"}}}";
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcDoneFirst, strlen(pcDoneFirst)), DM_OK);
    ASSERT_EQ(pstSlot->bSteerDeferredTurnDone, DM_TRUE);
    ASSERT_EQ(pstSlot->u32ActiveTurns, 0u);
  }
  (void)snprintf(acLine, sizeof(acLine),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"error\":{\"code\":-32001,"
                 "\"message\":\"expectedTurnId mismatch\"}}",
                 (unsigned long long)stRes.u64RpcReqID);
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, acLine, strlen(acLine)), DM_OK);
  ASSERT_EQ(pstSlot->u64SteerReqID, 0u);
  ASSERT_EQ(pstSlot->bSteerDeferredTurnDone, DM_FALSE);
  ASSERT_EQ(pstSlot->u32ActiveTurns, 1u);
  ASSERT_EQ(bf475_trace_has_tx(9001, "\"method\":\"turn/start\"", "\"threadId\":\"thr_bf475\"",
                               "codex steer payload"),
            DM_TRUE);

  /* Codex 早到插队（acActiveCodexTurnID 尚空）：先缓存，待 turn/start 响应到后自动补发 turn/steer
   */
  pstSlot->acActiveCodexTurnID[0] = '\0';
  stReq.pcText = "codex early steer";
  memset(&stRes, 0, sizeof(stRes));
  ASSERT_EQ(bf_acp_send_steer(&stReq, &stRes), DM_OK);
  ASSERT_EQ(pstSlot->u8SteerPendingKind, 1u);
  ASSERT_EQ(pstSlot->u64SteerReqID, 0u);
  (void)snprintf(acLine, sizeof(acLine),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"turn\":{\"id\":\"ct_new\"}}}",
                 (unsigned long long)pstSlot->u64PromptReqID);
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, acLine, strlen(acLine)), DM_OK);
  ASSERT_STR_EQ(pstSlot->acActiveCodexTurnID, "ct_new");
  ASSERT_EQ(bf475_trace_has_tx(9001, "\"method\":\"turn/steer\"", "\"expectedTurnId\":\"ct_new\"",
                               "codex early steer"),
            DM_TRUE);
  bf_acp__slot_clear_prompt_reqs(pstSlot);

  /* 3. OpenCode: 握手读 _meta.steering.supported + _session/steering + promptRequired 降级 */
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "opencode");
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "opencode");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "oc_sess_bf475");
  pstSlot->i64ActiveTurnID = 9002;
  pstSlot->u32ActiveTurns = 1u;
  pstProc->u32ActiveTurns = 1u;
  pstProc->eState = BF_ACP_ST_HANDSHAKING;
  pstProc->u64InitReqID = 7001u;
  pstProc->stCaps.bCapSteer = DM_FALSE;
  {
    const char *pcInitFalse =
        "{\"jsonrpc\":\"2.0\",\"id\":7001,\"result\":{\"protocolVersion\":1,"
        "\"agentCapabilities\":{\"_meta\":{\"steering\":{\"supported\":false}}}}}";
    const char *pcInitTrue =
        "{\"jsonrpc\":\"2.0\",\"id\":7002,\"result\":{\"protocolVersion\":1,"
        "\"agentCapabilities\":{\"_meta\":{\"steering\":{\"supported\":true}}}}}";
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcInitFalse, strlen(pcInitFalse)), DM_OK);
    ASSERT_EQ(pstProc->stCaps.bCapSteer, DM_FALSE);
    pstSlot->stCaps.bCapSteer = pstProc->stCaps.bCapSteer;
    stReq.i64TurnID = 9002;
    stReq.pcText = "oc blocked";
    ASSERT_EQ(bf_acp_send_steer(&stReq, NULL), DM_UNSUPPORTED);

    pstProc->eState = BF_ACP_ST_HANDSHAKING;
    pstProc->u64InitReqID = 7002u;
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcInitTrue, strlen(pcInitTrue)), DM_OK);
    ASSERT_EQ(pstProc->stCaps.bCapSteer, DM_TRUE);
  }
  pstSlot->stCaps.bCapSteer = DM_TRUE;
  pstSlot->eState = BF_ACP_ST_READY;
  /* 真实乱序：原 session/prompt(7701) end_turn 先到（暂缓结单），再收 promptRequired -> 降级发
   * session/prompt */
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 7701u, pstSlot->i64ConvID,
                                           pstSlot->i64ActiveTurnID, 0, 0),
            DM_TRUE);
  stReq.pcText = "opencode steer payload";
  memset(&stRes, 0, sizeof(stRes));
  ASSERT_EQ(bf_acp_send_steer(&stReq, &stRes), DM_OK);
  ASSERT_EQ(bf475_trace_has_tx(9002, "\"method\":\"_session/steering\"",
                               "\"sessionId\":\"oc_sess_bf475\"", "opencode steer payload"),
            DM_TRUE);
  {
    const char *pcOcEndFirst =
        "{\"jsonrpc\":\"2.0\",\"id\":7701,\"result\":{\"stopReason\":\"end_turn\"}}";
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcOcEndFirst, strlen(pcOcEndFirst)), DM_OK);
    ASSERT_EQ(pstSlot->bSteerDeferredTurnDone, DM_TRUE);
    ASSERT_EQ(pstSlot->u32ActiveTurns, 0u);
  }
  (void)snprintf(acLine, sizeof(acLine),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"outcome\":\"promptRequired\"}}",
                 (unsigned long long)stRes.u64RpcReqID);
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, acLine, strlen(acLine)), DM_OK);
  ASSERT_EQ(pstSlot->u64SteerReqID, 0u);
  ASSERT_EQ(pstSlot->bSteerDeferredTurnDone, DM_FALSE);
  ASSERT_EQ(bf475_trace_has_tx(9002, "\"method\":\"session/prompt\"",
                               "\"sessionId\":\"oc_sess_bf475\"", "opencode steer payload"),
            DM_TRUE);
  bf_acp__slot_clear_prompt_reqs(pstSlot);

  /* 4. AGY / Claude: 并发 session/prompt + 前条 handoff end_turn 不早退且累加 usage */
  {
    bf_acp_vendor_caps_st stAgyCaps;
    memset(&stAgyCaps, 0, sizeof(stAgyCaps));
    ASSERT_EQ(bf_acp_vendor_mux_caps_get("agy", &stAgyCaps), DM_OK);
    ASSERT_EQ(stAgyCaps.eSteerMode, BF_ACP_STEER_CONCURRENT_PROMPT);
    bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");
    bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
    bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "agy_sess_bf543");
    pstSlot->stCaps.bCapSteer = DM_TRUE;
    pstSlot->i64ActiveTurnID = 9003;
    pstSlot->u32ActiveTurns = 1u;
    pstProc->u32ActiveTurns = 1u;
    bf_acp__slot_clear_prompt_reqs(pstSlot);
    ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 8701u, pstSlot->i64ConvID,
                                             pstSlot->i64ActiveTurnID, 0, 0),
              DM_TRUE);
    ASSERT_EQ(pstSlot->u32PromptRouteCount, 1u);
    stReq.i64TurnID = 9003;
    stReq.pcText = "agy concurrent steer";
    memset(&stRes, 0, sizeof(stRes));
    ASSERT_EQ(bf_acp_send_steer(&stReq, &stRes), DM_OK);
    ASSERT_EQ(pstSlot->u32PromptRouteCount, 2u);
    ASSERT_EQ(pstSlot->astPromptRoutes[0].u64ReqID, 8701u);
    ASSERT_EQ(pstSlot->astPromptRoutes[1].u64ReqID, stRes.u64RpcReqID);
    ASSERT_EQ(
        bf475_trace_has_tx(9003, "\"method\":\"session/prompt\"", "agy concurrent steer", NULL),
        DM_TRUE);
    bf_acp__slot_clear_prompt_reqs(pstSlot);
  }
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "claude");
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "claude");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "claude_sess_bf475");
  pstSlot->stCaps.bCapSteer = DM_TRUE;
  pstSlot->i64ActiveTurnID = 9003;
  pstSlot->u32ActiveTurns = 1u;
  pstProc->u32ActiveTurns = 1u;
  bf_acp__telemetry_on_prompt_start(pstSlot);
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 8801u, pstSlot->i64ConvID,
                                           pstSlot->i64ActiveTurnID, 0, 0),
            DM_TRUE);
  ASSERT_EQ(pstSlot->u32PromptRouteCount, 1u);

  stReq.i64TurnID = 9003;
  stReq.pcText = "claude concurrent steer";
  memset(&stRes, 0, sizeof(stRes));
  ASSERT_EQ(bf_acp_send_steer(&stReq, &stRes), DM_OK);
  ASSERT_EQ(pstSlot->u32PromptRouteCount, 2u);
  ASSERT_EQ(pstSlot->u32ActiveTurns, 2u);
  ASSERT_EQ(pstSlot->astPromptRoutes[0].u64ReqID, 8801u);
  ASSERT_EQ(pstSlot->astPromptRoutes[1].u64ReqID, stRes.u64RpcReqID);
  ASSERT_EQ(
      bf475_trace_has_tx(9003, "\"method\":\"session/prompt\"", "claude concurrent steer", NULL),
      DM_TRUE);

  /* 前一条 8801 end_turn 到达 -> 累加 usage，不产生 TURN_DONE */
  {
    const char *pcHandoffDone =
        "{\"jsonrpc\":\"2.0\",\"id\":8801,\"result\":{\"stopReason\":\"end_turn\","
        "\"usage\":{\"inputTokens\":1000,\"outputTokens\":200,\"cachedReadTokens\":500}}}";
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcHandoffDone, strlen(pcHandoffDone), &stEv), DM_OK);
    ASSERT_EQ(stEv.eKind, BF_ACP_U_UNKNOWN);
    ASSERT_EQ(pstSlot->u32PromptRouteCount, 1u);
    ASSERT_EQ(pstSlot->u64HandoffRawIn, 1000u);
    ASSERT_EQ(pstSlot->u64HandoffRawOut, 200u);
    ASSERT_EQ(pstSlot->u64HandoffRawCacheRead, 500u);
  }
  /* 后一条 stRes.u64RpcReqID end_turn 到达 -> 真正结单并合并两段 usage */
  (void)snprintf(acLine, sizeof(acLine),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"stopReason\":\"end_turn\","
                 "\"usage\":{\"inputTokens\":300,\"outputTokens\":150,\"cachedReadTokens\":100}}}",
                 (unsigned long long)stRes.u64RpcReqID);
  ASSERT_EQ(bf_acp_decode_update_line(1u, acLine, strlen(acLine), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_TURN_DONE);
  ASSERT_EQ(pstSlot->u32PromptRouteCount, 0u);
  ASSERT_EQ(stEv.u64InputTokens, 1300u);
  ASSERT_EQ(stEv.u64OutputTokens, 350u);
  ASSERT_EQ(stEv.u64CacheReadTokens, 600u);

  /* 5. 远端执行机 bf_acp_steer_remote_turn 精确路由到 origin_device_id + origin_turn_id */
  pstSlot->u32ActiveTurns = 1u;
  pstProc->u32ActiveTurns = 1u;
  pstSlot->i64ActiveTurnID = 9004;
  memset(&g_astAcpRunners[0], 0, sizeof(g_astAcpRunners[0]));
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].u32SlotID = 1u;
  g_astAcpRunners[0].i64ProjID = 10;
  g_astAcpRunners[0].i64ConvID = 200;
  g_astAcpRunners[0].i64BotID = 300;
  g_astAcpRunners[0].i64TurnID = 9004;
  g_astAcpRunners[0].i64OriginTurnID = 777;
  bf_str_copy(g_astAcpRunners[0].acOriginDeviceID, sizeof(g_astAcpRunners[0].acOriginDeviceID),
              "dev-origin-bf475");
  ASSERT_EQ(
      bf_acp_steer_remote_turn("dev-origin-bf475", "", 777, "", "remote steer text", "[]", NULL),
      DM_OK);
  ASSERT_EQ(bf475_trace_has_tx(9004, "\"method\":\"session/prompt\"", "remote steer text", NULL),
            DM_TRUE);
  memset(&g_astAcpRunners[0], 0, sizeof(g_astAcpRunners[0]));
  bf_acp__slot_clear_prompt_reqs(pstSlot);

  /* 6. Gemini/DeepSeek 非原生引擎返回 DM_UNSUPPORTED + interrupt_and_send 原子屏障 */
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "gemini");
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "gemini");
  pstSlot->stCaps.bCapSteer = DM_FALSE;
  pstSlot->u32ActiveTurns = 1u;
  pstProc->u32ActiveTurns = 1u;
  ASSERT_EQ(bf_acp_send_steer(&stReq, NULL), DM_UNSUPPORTED);

  /* 原子 interrupt_and_send：cancel 落库 + 等 cancel_settled 才派发目标 msgB，绝不误发 msgA */
  {
    bf_biz_chat_hooks_st stChatHooks;
    bf475_acp_chat_wait_st stCW;
    bf_chat_bot_create_in_st stBIn;
    bf_chat_msg_send_in_st stMIn;
    int64 i64BotID = 0;
    int64 i64ConvID = 0;
    int64 i64Turn1 = 0;
    int64 i64MsgB = 0;
    int iSpin = 0;

    memset(&stCW, 0, sizeof(stCW));
    memset(&stChatHooks, 0, sizeof(stChatHooks));
    stChatHooks.pcLocalDeviceID = "local";
    stChatHooks.pfOnDispatch = bf475_acp_on_chat_dispatch;
    stChatHooks.pvUser = &stCW;

    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
    ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
    dm_set_init_phase(DM_FALSE);

    memset(&stBIn, 0, sizeof(stBIn));
    stBIn.i64ProjID = 10;
    stBIn.pcName = "BF475IntBot";
    stBIn.pcVendor = "deepseek";
    stBIn.pcExecDeviceID = "local";
    stCW.iPending = 1;
    ASSERT_EQ(bf_chat_bot_create(&stBIn, bf475_acp_on_bot_create, &stCW), DM_OK);
    while (stCW.iPending > 0)
    {
      run_loop_ms(10u);
    }
    ASSERT_EQ(stCW.iRc, DM_OK);
    i64BotID = stCW.stBot.i64BotID;
    i64ConvID = stCW.stBot.i64DmConvID;

    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = i64ConvID;
    stMIn.pcBodyText = "turn 1 running";
    stCW.iPending = 1;
    ASSERT_EQ(bf_chat_msg_send(&stMIn, bf475_acp_on_msg_send, &stCW), DM_OK);
    while (stCW.iPending > 0)
    {
      run_loop_ms(10u);
    }
    i64Turn1 = stCW.stSend.i64TurnID;
    ASSERT_EQ(stCW.u32DispCnt, 1u);

    stMIn.pcBodyText = "queued A should stay";
    stCW.iPending = 1;
    ASSERT_EQ(bf_chat_msg_send(&stMIn, bf475_acp_on_msg_send, &stCW), DM_OK);
    while (stCW.iPending > 0)
    {
      run_loop_ms(10u);
    }
    ASSERT_EQ(stCW.stSend.eQueueState, BF_QSTATE_QUEUED);

    stMIn.pcBodyText = "target B interrupt send";
    stCW.iPending = 1;
    ASSERT_EQ(bf_chat_msg_send(&stMIn, bf475_acp_on_msg_send, &stCW), DM_OK);
    while (stCW.iPending > 0)
    {
      run_loop_ms(10u);
    }
    ASSERT_EQ(stCW.stSend.eQueueState, BF_QSTATE_QUEUED);
    i64MsgB = stCW.stSend.i64MsgID;

    /* 模拟槽位正在 cancel 排空中：bCancellingTurn=TRUE 阻挡提前派发 */
    pstSlot->i64BotID = i64BotID;
    pstSlot->i64ConvID = i64ConvID;
    pstSlot->i64ActiveTurnID = i64Turn1;
    pstSlot->bCancellingTurn = DM_TRUE;
    ASSERT_EQ(bf_acp_arm_preempt_for_human(i64Turn1, i64BotID, i64ConvID, i64MsgB, DM_FALSE, NULL),
              DM_OK);
    for (iSpin = 0; iSpin < 15; iSpin++)
    {
      run_loop_ms(10u);
    }
    /* DB 取消已完成，但槽位尚未 settle -> 绝不提前派发 */
    ASSERT_EQ(stCW.u32DispCnt, 1u);

    /* 槽位 cancel_settled -> BF-676: DM 会话按 conv_seq ASC 原子合领历史 QUEUED A 与 target B */
    pstSlot->bCancellingTurn = DM_FALSE;
    pstSlot->u32ActiveTurns = 0u;
    (void)bf_acp__steer_on_cancel_settled(i64BotID, i64ConvID);
    for (iSpin = 0; (iSpin < 50) && (stCW.u32DispCnt < 2u); iSpin++)
    {
      run_loop_ms(10u);
    }
    ASSERT_EQ(stCW.u32DispCnt, 2u);
    {
      const char *pcPosA = strstr(stCW.acLastPrompt, "queued A should stay");
      const char *pcPosB = strstr(stCW.acLastPrompt, "target B interrupt send");
      ASSERT_TRUE((NULL != pcPosA) && (NULL != pcPosB) && (pcPosA < pcPosB));
    }

    bf_biz_chat_fini();
    dm_db_close();
  }

  (void)proc_kill(hSink);
  pstSlot->bUsed = DM_FALSE;
  pstSlot->hProc = BF_PROC_H_INVALID;
  pstProc->bUsed = DM_FALSE;
  pstProc->hProc = BF_PROC_H_INVALID;
  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_svc_push_fini();
  bf_svc_proc_fini();
  run_loop_ms(50u);
  (void)dm_fs_rm_rf(acDataDir);
  printf("[PASS] BF-475 ACP steer protocols (Codex/OpenCode/AGY/remote) & interrupt_and_send\n");
  return 0;
}

/* ========================================================================== */
/* 用例 10：BF-475 P1-1 回归（真实 runner 挂载：原轮先结单 -> mismatch/promptRequired ->
 * 降级完整回复+前轮usage保留） */
/* ========================================================================== */

typedef struct bf475_p1_hist_cap
{
  int iPending;
  int iRc;
  uint32 u32Cnt;
  char aacBodies[16][256];
} bf475_p1_hist_cap_st;

typedef struct bf475_p1_upd_cap
{
  uint32 u32TurnDoneCnt;
  bf_acp_update_ev_st stLastDone;
} bf475_p1_upd_cap_st;

static void bf475_p1_on_hist(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs,
                             dm_in uint32 u32Count, dm_in bool_t bHasMore,
                             dm_in const bf_chat_conv_telemetry_st *pstTel, dm_io void *pvUser)
{
  bf475_p1_hist_cap_st *pstH = (bf475_p1_hist_cap_st *)pvUser;
  uint32 u32I = 0u;
  (void)bHasMore;
  (void)pstTel;
  pstH->iRc = iRc;
  pstH->u32Cnt = (u32Count < 16u) ? u32Count : 16u;
  for (u32I = 0u; u32I < pstH->u32Cnt; u32I++)
  {
    (void)snprintf(pstH->aacBodies[u32I], sizeof(pstH->aacBodies[u32I]), "%s",
                   (NULL != pastMsgs[u32I].pcBodyText) ? pastMsgs[u32I].pcBodyText : "");
  }
  pstH->iPending--;
}

static void bf475_p1_on_upd(dm_in const bf_acp_update_ev_st *pstEv, dm_io void *pvUser)
{
  bf475_p1_upd_cap_st *pstU = (bf475_p1_upd_cap_st *)pvUser;
  if ((NULL != pstEv) && (BF_ACP_U_TURN_DONE == pstEv->eKind))
  {
    pstU->u32TurnDoneCnt++;
    pstU->stLastDone = *pstEv;
  }
}

static int test_bf475_p1_deferred_steer_fallback_preserves_runner_and_usage(const char *pcSelfExe)
{
  char acTmp[256];
  char acDataDir[384];
  char acDbPath[448];
  bf_svc_proc_opt_st stProcOpt;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stAcpHooks;
  bf_proc_spawn_opt_st stPSpawn;
  bf_proc_h hSink = BF_PROC_H_INVALID;
  const char *apcArgs[3];
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf475_acp_chat_wait_st stCW;
  bf475_p1_upd_cap_st stUpd;
  bf475_p1_hist_cap_st stHist;
  bf_chat_bot_create_in_st stBIn;
  bf_chat_msg_send_in_st stMIn;
  bf_acp_prompt_req_st stReq;
  bf_acp_prompt_res_st stRes;
  char acLine[512];
  int iSpin = 0;

  acp_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDataDir, sizeof(acDataDir), "%s/bf475_p1_runner_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 1000000ull));
  ASSERT_EQ(dm_fs_mkdir_p(acDataDir, 0755), DM_OK);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/bf475_p1.db", acDataDir);

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDataDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);

  memset(&stCW, 0, sizeof(stCW));
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "local";
  stChatHooks.pfOnDispatch = bf475_acp_on_chat_dispatch;
  stChatHooks.pvUser = &stCW;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stUpd, 0, sizeof(stUpd));
  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.pfOnUpdate = bf475_p1_on_upd;
  stAcpHooks.pvUser = &stUpd;
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  stAcpHooks.bRecordUsageToM6 = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);

  apcArgs[0] = pcSelfExe;
  apcArgs[1] = "--mock-sink";
  apcArgs[2] = NULL;
  memset(&stPSpawn, 0, sizeof(stPSpawn));
  stPSpawn.pcLabel = "bf475_p1_sink";
  stPSpawn.pcProgram = pcSelfExe;
  stPSpawn.ppcArgs = apcArgs;
  stPSpawn.pcCwd = acDataDir;
  stPSpawn.u8Kind = BF_PROC_OWNED;
  ASSERT_EQ(proc_spawn_managed(&stPSpawn, &hSink), DM_OK);

  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = hSink;
  pstProc->u32AttachedSlots = 1u;

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->bHandshakeDone = DM_TRUE;
  pstSlot->hProc = hSink;

  /* ---- 1. Codex 真实 runner 回归：turn/completed 先到 -> mismatch -> turn/start -> delta + done
   * ---- */
  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 10;
  stBIn.pcName = "BF475P1Codex";
  stBIn.pcVendor = "codex";
  stBIn.pcExecDeviceID = "local";
  stCW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, bf475_acp_on_bot_create, &stCW), DM_OK);
  while (stCW.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stCW.iRc, DM_OK);

  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stCW.stBot.i64DmConvID;
  stMIn.pcBodyText = "codex initial prompt";
  stCW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, bf475_acp_on_msg_send, &stCW), DM_OK);
  while (stCW.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stCW.iRc, DM_OK);

  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "codex");
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "codex");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "thr_p1_codex");
  bf_str_copy(pstSlot->acActiveCodexTurnID, sizeof(pstSlot->acActiveCodexTurnID), "ct_p1_1");
  pstSlot->stCaps.bCapSteer = DM_TRUE;
  pstSlot->i64ProjID = 10;
  pstSlot->i64BotID = stCW.stBot.i64BotID;
  pstSlot->i64ConvID = stCW.stBot.i64DmConvID;
  pstSlot->i64ActiveTurnID = stCW.stSend.i64TurnID;
  pstSlot->u32ActiveTurns = 1u;
  pstProc->u32ActiveTurns = 1u;
  bf_acp__telemetry_on_prompt_start(pstSlot);

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u32SlotID = 1u;
  pstRun->i64ProjID = 10;
  pstRun->i64BotID = stCW.stBot.i64BotID;
  pstRun->i64ConvID = stCW.stBot.i64DmConvID;
  pstRun->i64TurnID = stCW.stSend.i64TurnID;
  pstRun->i64OriginConvID = stCW.stBot.i64DmConvID;
  pstRun->i64OriginBotID = stCW.stBot.i64BotID;
  pstRun->i64OriginTurnID = stCW.stSend.i64TurnID;
  bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "codex");

  /* 前半段流式输出 + 用量上报 */
  {
    const char *pcDelta1 =
        "{\"jsonrpc\":\"2.0\",\"method\":\"item/agentMessage/delta\",\"params\":{"
        "\"threadId\":\"thr_p1_codex\",\"delta\":\"Codex half 1\"}}";
    const char *pcUsage1 =
        "{\"jsonrpc\":\"2.0\",\"method\":\"thread/tokenUsage/updated\",\"params\":{"
        "\"threadId\":\"thr_p1_codex\",\"tokenUsage\":{\"last\":{\"inputTokens\":400,"
        "\"outputTokens\":80,\"totalTokens\":480},\"modelContextWindow\":400000}}}";
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcDelta1, strlen(pcDelta1)), DM_OK);
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcUsage1, strlen(pcUsage1)), DM_OK);
    ASSERT_TRUE((NULL != pstRun->pcReplyBuf) && (0 == strcmp(pstRun->pcReplyBuf, "Codex half 1")));
  }

  /* 发起轮中 steer */
  memset(&stReq, 0, sizeof(stReq));
  memset(&stRes, 0, sizeof(stRes));
  stReq.u32SlotID = 1u;
  stReq.i64ProjID = 10;
  stReq.i64ConvID = stCW.stBot.i64DmConvID;
  stReq.i64BotID = stCW.stBot.i64BotID;
  stReq.i64TurnID = stCW.stSend.i64TurnID;
  stReq.pcText = "codex steer after completion race";
  ASSERT_EQ(bf_acp_send_steer(&stReq, &stRes), DM_OK);

  /* 原轮 turn/completed 先到：必须挂起结单，保活 pstRun，并累加前轮 usage */
  {
    const char *pcDone1 =
        "{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\",\"params\":{"
        "\"threadId\":\"thr_p1_codex\",\"turn\":{\"id\":\"ct_p1_1\",\"status\":\"completed\"}}}";
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcDone1, strlen(pcDone1)), DM_OK);
    ASSERT_EQ(pstSlot->bSteerDeferredTurnDone, DM_TRUE);
    ASSERT_EQ(pstRun->bUsed, DM_TRUE);
    ASSERT_EQ(pstRun->bFinished, DM_FALSE);
    ASSERT_EQ(stUpd.u32TurnDoneCnt, 0u);
    ASSERT_EQ(pstSlot->u64HandoffRawIn, 400u);
    ASSERT_EQ(pstSlot->u64HandoffRawOut, 80u);
  }

  /* 随后 mismatch 到达：落盘前半段，降级重发 turn/start，保留 u64Handoff*，pstRun 保持存活 */
  (void)snprintf(acLine, sizeof(acLine),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"error\":{\"code\":-32001,"
                 "\"message\":\"expectedTurnId mismatch\"}}",
                 (unsigned long long)stRes.u64RpcReqID);
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, acLine, strlen(acLine)), DM_OK);
  ASSERT_EQ(pstSlot->bSteerDeferredTurnDone, DM_FALSE);
  ASSERT_EQ(pstSlot->u32ActiveTurns, 1u);
  ASSERT_EQ(pstSlot->u64HandoffRawIn, 400u);
  ASSERT_EQ(pstSlot->u64HandoffRawOut, 80u);
  ASSERT_EQ(pstRun->bUsed, DM_TRUE);
  ASSERT_EQ(pstRun->bFinished, DM_FALSE);
  ASSERT_EQ(pstRun->bHasFlushedSegment, DM_TRUE);
  ASSERT_EQ(pstRun->uReplyLen, 0u);

  /* fallback 新轮产出 delta + usage + turn/completed -> 完整复用活着的 pstRun 落库且合并两段 usage
   */
  {
    const char *pcDelta2 =
        "{\"jsonrpc\":\"2.0\",\"method\":\"item/agentMessage/delta\",\"params\":{"
        "\"threadId\":\"thr_p1_codex\",\"delta\":\"Codex fallback reply\"}}";
    const char *pcUsage2 =
        "{\"jsonrpc\":\"2.0\",\"method\":\"thread/tokenUsage/updated\",\"params\":{"
        "\"threadId\":\"thr_p1_codex\",\"tokenUsage\":{\"last\":{\"inputTokens\":250,"
        "\"outputTokens\":60,\"totalTokens\":310},\"modelContextWindow\":400000}}}";
    const char *pcDone2 =
        "{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\",\"params\":{"
        "\"threadId\":\"thr_p1_codex\",\"turn\":{\"id\":\"ct_p1_2\",\"status\":\"completed\"}}}";
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcDelta2, strlen(pcDelta2)), DM_OK);
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcUsage2, strlen(pcUsage2)), DM_OK);
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcDone2, strlen(pcDone2)), DM_OK);
  }
  for (iSpin = 0; (iSpin < 40) && (DM_TRUE == pstRun->bUsed); iSpin++)
    run_loop_ms(10u);
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  ASSERT_EQ(stUpd.u32TurnDoneCnt, 1u);
  ASSERT_EQ(stUpd.stLastDone.u64InputTokens, 650u);
  ASSERT_EQ(stUpd.stLastDone.u64OutputTokens, 140u);

  memset(&stHist, 0, sizeof(stHist));
  stHist.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history_ex(stCW.stBot.i64DmConvID, 0, 16, bf475_p1_on_hist, &stHist),
            DM_OK);
  while (stHist.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stHist.iRc, DM_OK);
  ASSERT_TRUE(stHist.u32Cnt >= 3u);
  ASSERT_STR_EQ(stHist.aacBodies[1], "Codex half 1");
  ASSERT_STR_EQ(stHist.aacBodies[2], "Codex fallback reply");

  /* ---- 2. OpenCode 真实 runner 回归：end_turn 先到 -> promptRequired -> session/prompt ->
   * 完整回复+usage ---- */
  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 10;
  stBIn.pcName = "BF475P1OpenCode";
  stBIn.pcVendor = "opencode";
  stBIn.pcExecDeviceID = "local";
  stCW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, bf475_acp_on_bot_create, &stCW), DM_OK);
  while (stCW.iPending > 0)
    run_loop_ms(10u);

  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stCW.stBot.i64DmConvID;
  stMIn.pcBodyText = "oc initial prompt";
  stCW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, bf475_acp_on_msg_send, &stCW), DM_OK);
  while (stCW.iPending > 0)
    run_loop_ms(10u);

  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "opencode");
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "opencode");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "oc_p1_sess");
  pstSlot->stCaps.bCapSteer = DM_TRUE;
  pstSlot->i64BotID = stCW.stBot.i64BotID;
  pstSlot->i64ConvID = stCW.stBot.i64DmConvID;
  pstSlot->i64ActiveTurnID = stCW.stSend.i64TurnID;
  pstSlot->u32ActiveTurns = 1u;
  pstProc->u32ActiveTurns = 1u;
  bf_acp__telemetry_on_prompt_start(pstSlot);
  bf_acp__slot_clear_prompt_reqs(pstSlot);
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 9101u, pstSlot->i64ConvID,
                                           pstSlot->i64ActiveTurnID, 0, 0),
            DM_TRUE);

  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u32SlotID = 1u;
  pstRun->i64ProjID = 10;
  pstRun->i64BotID = stCW.stBot.i64BotID;
  pstRun->i64ConvID = stCW.stBot.i64DmConvID;
  pstRun->i64TurnID = stCW.stSend.i64TurnID;
  pstRun->i64OriginConvID = stCW.stBot.i64DmConvID;
  pstRun->i64OriginBotID = stCW.stBot.i64BotID;
  pstRun->i64OriginTurnID = stCW.stSend.i64TurnID;
  bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "opencode");

  {
    const char *pcOcChunk1 = "{\"jsonrpc\":\"2.0\",\"method\":\"session/"
                             "update\",\"params\":{\"sessionId\":\"oc_p1_sess\","
                             "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{"
                             "\"text\":\"OC half 1\"}}}}";
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcOcChunk1, strlen(pcOcChunk1)), DM_OK);
  }
  stReq.i64ConvID = stCW.stBot.i64DmConvID;
  stReq.i64BotID = stCW.stBot.i64BotID;
  stReq.i64TurnID = stCW.stSend.i64TurnID;
  stReq.pcText = "oc steer after end_turn race";
  memset(&stRes, 0, sizeof(stRes));
  ASSERT_EQ(bf_acp_send_steer(&stReq, &stRes), DM_OK);

  {
    const char *pcOcDone1 =
        "{\"jsonrpc\":\"2.0\",\"id\":9101,\"result\":{\"stopReason\":\"end_turn\","
        "\"usage\":{\"inputTokens\":500,\"outputTokens\":100}}}";
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcOcDone1, strlen(pcOcDone1)), DM_OK);
    ASSERT_EQ(pstSlot->bSteerDeferredTurnDone, DM_TRUE);
    ASSERT_EQ(pstRun->bUsed, DM_TRUE);
    ASSERT_EQ(pstRun->bFinished, DM_FALSE);
    ASSERT_EQ(pstSlot->u64HandoffRawIn, 500u);
    ASSERT_EQ(pstSlot->u64HandoffRawOut, 100u);
  }
  (void)snprintf(acLine, sizeof(acLine),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"outcome\":\"promptRequired\"}}",
                 (unsigned long long)stRes.u64RpcReqID);
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, acLine, strlen(acLine)), DM_OK);
  ASSERT_EQ(pstSlot->u32ActiveTurns, 1u);
  ASSERT_EQ(pstSlot->u64HandoffRawIn, 500u);
  ASSERT_EQ(pstSlot->u64HandoffRawOut, 100u);
  ASSERT_EQ(pstRun->bUsed, DM_TRUE);
  ASSERT_EQ(pstRun->bFinished, DM_FALSE);

  {
    uint64 u64FbReqID = pstSlot->u64PromptReqID;
    const char *pcOcChunk2 = "{\"jsonrpc\":\"2.0\",\"method\":\"session/"
                             "update\",\"params\":{\"sessionId\":\"oc_p1_sess\","
                             "\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
                             "\"content\":{\"text\":\"OC fallback reply\"}}}}";
    ASSERT_TRUE(u64FbReqID > 0u);
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcOcChunk2, strlen(pcOcChunk2)), DM_OK);
    (void)snprintf(acLine, sizeof(acLine),
                   "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"stopReason\":\"end_turn\","
                   "\"usage\":{\"inputTokens\":120,\"outputTokens\":30}}}",
                   (unsigned long long)u64FbReqID);
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, acLine, strlen(acLine)), DM_OK);
  }
  for (iSpin = 0; (iSpin < 40) && (DM_TRUE == pstRun->bUsed); iSpin++)
    run_loop_ms(10u);
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  ASSERT_EQ(stUpd.u32TurnDoneCnt, 2u);
  ASSERT_EQ(stUpd.stLastDone.u64InputTokens, 620u);
  ASSERT_EQ(stUpd.stLastDone.u64OutputTokens, 130u);

  memset(&stHist, 0, sizeof(stHist));
  stHist.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history_ex(stCW.stBot.i64DmConvID, 0, 16, bf475_p1_on_hist, &stHist),
            DM_OK);
  while (stHist.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stHist.iRc, DM_OK);
  ASSERT_TRUE(stHist.u32Cnt >= 3u);
  ASSERT_STR_EQ(stHist.aacBodies[1], "OC half 1");
  ASSERT_STR_EQ(stHist.aacBodies[2], "OC fallback reply");

  /* ---- 3. 极端乱序兜底：原轮先结单 + steer 回执意外报成功 -> 立即补收口不卡死 ---- */
  stMIn.pcBodyText = "extreme ooo prompt";
  stCW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, bf475_acp_on_msg_send, &stCW), DM_OK);
  while (stCW.iPending > 0)
    run_loop_ms(10u);

  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "codex");
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "codex");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "thr_p1_ooo");
  bf_str_copy(pstSlot->acActiveCodexTurnID, sizeof(pstSlot->acActiveCodexTurnID), "ct_ooo");
  pstSlot->i64ActiveTurnID = stCW.stSend.i64TurnID;
  pstSlot->u32ActiveTurns = 1u;
  pstProc->u32ActiveTurns = 1u;
  bf_acp__telemetry_on_prompt_start(pstSlot);
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u32SlotID = 1u;
  pstRun->i64ProjID = 10;
  pstRun->i64BotID = stCW.stBot.i64BotID;
  pstRun->i64ConvID = stCW.stBot.i64DmConvID;
  pstRun->i64TurnID = stCW.stSend.i64TurnID;
  pstRun->i64OriginConvID = stCW.stBot.i64DmConvID;
  pstRun->i64OriginBotID = stCW.stBot.i64BotID;
  pstRun->i64OriginTurnID = stCW.stSend.i64TurnID;
  bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "codex");

  stReq.i64TurnID = stCW.stSend.i64TurnID;
  stReq.pcText = "ooo steer";
  memset(&stRes, 0, sizeof(stRes));
  ASSERT_EQ(bf_acp_send_steer(&stReq, &stRes), DM_OK);
  {
    const char *pcOooDone =
        "{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\",\"params\":{"
        "\"threadId\":\"thr_p1_ooo\",\"turn\":{\"id\":\"ct_ooo\",\"status\":\"completed\"}}}";
    ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcOooDone, strlen(pcOooDone)), DM_OK);
    ASSERT_EQ(pstSlot->bSteerDeferredTurnDone, DM_TRUE);
    ASSERT_EQ(pstRun->bUsed, DM_TRUE);
  }
  (void)snprintf(acLine, sizeof(acLine),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"turnId\":\"ct_ooo\"}}",
                 (unsigned long long)stRes.u64RpcReqID);
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, acLine, strlen(acLine)), DM_OK);
  for (iSpin = 0; (iSpin < 40) && (DM_TRUE == pstRun->bUsed); iSpin++)
    run_loop_ms(10u);
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  ASSERT_EQ(stUpd.u32TurnDoneCnt, 3u);

  (void)proc_kill(hSink);
  pstSlot->bUsed = DM_FALSE;
  pstSlot->hProc = BF_PROC_H_INVALID;
  pstProc->bUsed = DM_FALSE;
  pstProc->hProc = BF_PROC_H_INVALID;
  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_biz_chat_fini();
  dm_db_close();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  run_loop_ms(50u);
  (void)dm_fs_rm_rf(acDataDir);
  printf("[PASS] BF-475 P1-1 deferred steer fallback preserves runner, replies & combined usage\n");
  return 0;
}

/* ========================================================================== */
/* 用例 11：BF-551 并发 prompt 分段刷盘 + turn_segment_reset + 防空正文幽灵气泡 */
/* ========================================================================== */

typedef struct bf503_hist_cap
{
  int iPending;
  int iRc;
  uint32 u32Cnt;
  int64 ai64IDs[16];
  int64 ai64Seqs[16];
  int64 ai64FedTurnIDs[16];
  int64 ai64ReplyTo[16];
  char aacSenders[16][16];
  char aacKinds[16][16];
  char aacBodies[16][256];
  char aacThinking[16][256];
  char aacBlocks[16][1024];
  char aacCards[16][256];
} bf503_hist_cap_st;

typedef struct bf551_push_cap
{
  uint32 u32SegResetCount;
  char acLastSegResetJson[512];
} bf551_push_cap_st;

static bf551_push_cap_st g_stBf551Push;

static int bf551_on_chat_push(dm_in uint16 u16TopicID, dm_in const char *pcKey,
                              dm_in const char *pcJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)pcKey;
  (void)u32Len;
  (void)pvUser;
  if ((BF_CHAT_TOPIC_TURN_STREAM == u16TopicID) && (NULL != pcJson) &&
      (NULL != strstr(pcJson, "\"reason\":\"segment_reset\"")))
  {
    g_stBf551Push.u32SegResetCount++;
    bf_str_copy(g_stBf551Push.acLastSegResetJson, sizeof(g_stBf551Push.acLastSegResetJson), pcJson);
  }
  return DM_OK;
}

static void bf503_on_hist(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs,
                          dm_in uint32 u32Count, dm_in bool_t bHasMore,
                          dm_in const bf_chat_conv_telemetry_st *pstTel, dm_io void *pvUser)
{
  bf503_hist_cap_st *pstH = (bf503_hist_cap_st *)pvUser;
  uint32 u32I = 0u;
  (void)bHasMore;
  (void)pstTel;
  pstH->iRc = iRc;
  pstH->u32Cnt = (u32Count < 16u) ? u32Count : 16u;
  for (u32I = 0u; u32I < pstH->u32Cnt; u32I++)
  {
    pstH->ai64IDs[u32I] = pastMsgs[u32I].i64ID;
    pstH->ai64Seqs[u32I] = pastMsgs[u32I].i64ConvSeq;
    pstH->ai64FedTurnIDs[u32I] = pastMsgs[u32I].i64FedTurnID;
    pstH->ai64ReplyTo[u32I] = pastMsgs[u32I].i64ReplyToMsgID;
    bf_str_copy(pstH->aacSenders[u32I], sizeof(pstH->aacSenders[0]), pastMsgs[u32I].acSenderType);
    bf_str_copy(pstH->aacKinds[u32I], sizeof(pstH->aacKinds[0]), pastMsgs[u32I].acMsgKind);
    bf_str_copy(pstH->aacBodies[u32I], sizeof(pstH->aacBodies[0]),
                (NULL != pastMsgs[u32I].pcBodyText) ? pastMsgs[u32I].pcBodyText : "");
    bf_str_copy(pstH->aacThinking[u32I], sizeof(pstH->aacThinking[0]),
                (NULL != pastMsgs[u32I].pcThinkingText) ? pastMsgs[u32I].pcThinkingText : "");
    bf_str_copy(pstH->aacBlocks[u32I], sizeof(pstH->aacBlocks[0]),
                (NULL != pastMsgs[u32I].pcBlocksJson) ? pastMsgs[u32I].pcBlocksJson : "");
    bf_str_copy(pstH->aacCards[u32I], sizeof(pstH->aacCards[0]),
                (NULL != pastMsgs[u32I].pcCardJson) ? pastMsgs[u32I].pcCardJson : "");
  }
  pstH->iPending--;
}

static int test_bf503_steer_flush_thinking_tool_blocks_order(const char *pcSelfExe)
{
  char acTmp[256];
  char acDataDir[384];
  char acDbPath[448];
  char acLine[512];
  bf_svc_proc_opt_st stProcOpt;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stAcpHooks;
  bf_proc_spawn_opt_st stPSpawn;
  bf_proc_h hSink = BF_PROC_H_INVALID;
  const char *apcArgs[3];
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf475_acp_chat_wait_st stCW;
  bf503_hist_cap_st stHist;
  bf_chat_bot_create_in_st stBIn;
  bf_chat_msg_send_in_st stMIn;
  int64 i64ConvID = 0;
  int64 i64BotID = 0;
  int64 i64Turn1 = 0;
  int64 i64Turn2 = 0;
  uint64 u64Id2 = 0u;
  const char *apcPreSteerLines[] = {
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s503\","
      "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"text\":\"Analyzing "
      "logs...\"}}}}",
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s503\","
      "\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"tc503\",\"title\":\"read_"
      "file\","
      "\"status\":\"in_progress\",\"detail\":\"core.log\"}}}",
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s503\","
      "\"update\":{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tc503\","
      "\"status\":\"completed\",\"detail\":\"core.log:1-40\"}}}",
  };
  const char *pcSeg1Chunk =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s503\","
      "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\","
      "\"text\":\"Segment 1 full answer\"}}}}";
  const char *pcSeg2Chunk =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s503\","
      "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\","
      "\"text\":\"Segment 2 fresh answer\"}}}}";
  const char *pcPreReplyChunk =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s503\","
      "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\","
      "\"text\":\"Pre-steer reply body\"}}}}";
  const char *pcPostReplyChunk =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s503\","
      "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\","
      "\"text\":\"Post-steer reply body\"}}}}";
  uint32 u32I = 0u;

  memset(&g_stBf551Push, 0, sizeof(g_stBf551Push));
  acp_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDataDir, sizeof(acDataDir), "%s/bf503_steer_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 1000000ull));
  ASSERT_EQ(dm_fs_mkdir_p(acDataDir, 0755), DM_OK);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/bf503.db", acDataDir);

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDataDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);

  memset(&stCW, 0, sizeof(stCW));
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "local";
  stChatHooks.pfPushEmit = bf551_on_chat_push;
  stChatHooks.pfOnDispatch = bf475_acp_on_chat_dispatch;
  stChatHooks.pfCanSteer = bf_acp_can_steer_bot;
  stChatHooks.pfFlushPartial = bf_acp_flush_partial_for_steer;
  stChatHooks.pfOnSteer = bf_acp_on_chat_steer;
  stChatHooks.pvUser = &stCW;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  stAcpHooks.bRecordUsageToM6 = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);

  apcArgs[0] = pcSelfExe;
  apcArgs[1] = "--mock-sink";
  apcArgs[2] = NULL;
  memset(&stPSpawn, 0, sizeof(stPSpawn));
  stPSpawn.pcLabel = "bf503_sink";
  stPSpawn.pcProgram = pcSelfExe;
  stPSpawn.ppcArgs = apcArgs;
  stPSpawn.pcCwd = acDataDir;
  stPSpawn.u8Kind = BF_PROC_OWNED;
  ASSERT_EQ(proc_spawn_managed(&stPSpawn, &hSink), DM_OK);

  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = hSink;
  pstProc->u32AttachedSlots = 1u;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->bHandshakeDone = DM_TRUE;
  pstSlot->hProc = hSink;
  pstSlot->stCaps.bCapSteer = DM_TRUE;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "s503");

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 10;
  stBIn.pcName = "BF551Agy";
  stBIn.pcVendor = "agy";
  stBIn.pcExecDeviceID = "local";
  stCW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, bf475_acp_on_bot_create, &stCW), DM_OK);
  while (stCW.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stCW.iRc, DM_OK);
  i64BotID = stCW.stBot.i64BotID;
  i64ConvID = stCW.stBot.i64DmConvID;

  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64ConvID;
  stMIn.i64TargetBotID = i64BotID;
  stMIn.pcBodyText = "initial question";
  stCW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, bf475_acp_on_msg_send, &stCW), DM_OK);
  while (stCW.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stCW.iRc, DM_OK);
  i64Turn1 = stCW.stSend.i64TurnID;

  pstSlot->i64ProjID = 10;
  pstSlot->i64BotID = i64BotID;
  pstSlot->i64ConvID = i64ConvID;
  pstSlot->i64ActiveTurnID = i64Turn1;
  pstSlot->u32ActiveTurns = 1u;
  pstProc->u32ActiveTurns = 1u;
  bf_acp__telemetry_on_prompt_start(pstSlot);
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 9101u, pstSlot->i64ConvID,
                                           pstSlot->i64ActiveTurnID, 0, 0),
            DM_TRUE);

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u32SlotID = 1u;
  pstRun->i64ProjID = 10;
  pstRun->i64BotID = i64BotID;
  pstRun->i64ConvID = i64ConvID;
  pstRun->i64TurnID = i64Turn1;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  bf_acp__stream_state_on_runner_start(pstRun);

  /* 1. 空态（0 reply / 0 thinking / 0 blocks）插队预刷绝不产生空壳 assistant 气泡 */
  bf_acp_flush_partial_for_steer(i64ConvID, i64BotID, NULL);
  memset(&stHist, 0, sizeof(stHist));
  stHist.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history_ex(i64ConvID, 0, 16u, bf503_on_hist, &stHist), DM_OK);
  while (stHist.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stHist.u32Cnt, 1u);

  /* 2. BF-551 情形 A：仅产生 thinking + tool blocks（uReplyLen==0）时用户插队，
   *    硬门禁阻止落盘空正文幽灵气泡，且思考/工具块保留在内存中 */
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(apcPreSteerLines); u32I++)
  {
    ASSERT_EQ(
        bf_acp__proc_decode_line(pstProc, apcPreSteerLines[u32I], strlen(apcPreSteerLines[u32I])),
        DM_OK);
  }
  ASSERT_EQ(pstRun->uReplyLen, 0u);
  ASSERT_EQ(pstRun->u32BlockCount, 2u);
  ASSERT_TRUE(pstSlot->uThinkingLen > 0u);

  stMIn.pcBodyText = "steer focus on BF-551";
  stMIn.eDeliveryMode = BF_DELIVERY_AUTO;
  stCW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, bf475_acp_on_msg_send, &stCW), DM_OK);
  while (stCW.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stCW.iRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stCW.stSend.acActualDeliveryMode, "steered"));
  ASSERT_EQ(pstSlot->u32PromptRouteCount, 2u);
  ASSERT_EQ(pstSlot->astPromptRoutes[0].u64ReqID, 9101u);
  u64Id2 = pstSlot->astPromptRoutes[1].u64ReqID;
  ASSERT_TRUE(u64Id2 > 0u);

  /* BF-554 (S0 核准口径): 思考/工具期插队落盘紧凑 msg_kind='turn_trace' 过程折痕（0 空壳 text
   * 气泡）， 顺序为 [U1, trace1, U2]，内存思考/块缓冲清零且游标不推进 */
  memset(&stHist, 0, sizeof(stHist));
  stHist.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history_ex(i64ConvID, 0, 16u, bf503_on_hist, &stHist), DM_OK);
  while (stHist.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stHist.iRc, DM_OK);
  /* BF-623 S-1: [U1, trace1, U2] 后可紧跟已预建的段 2 streaming 占位（conv_seq 严格在 U2 之后） */
  ASSERT_TRUE((3u == stHist.u32Cnt) || (4u == stHist.u32Cnt));
  ASSERT_TRUE(0 == strcmp(stHist.aacSenders[0], "human"));
  ASSERT_TRUE(0 == strcmp(stHist.aacSenders[1], "bot"));
  ASSERT_TRUE(0 == strcmp(stHist.aacKinds[1], "turn_trace"));
  ASSERT_TRUE(0 == strcmp(stHist.aacBodies[1], ""));
  ASSERT_EQ(stHist.ai64ReplyTo[1], 0);
  ASSERT_TRUE(NULL != strstr(stHist.aacThinking[1], "Analyzing logs..."));
  ASSERT_TRUE(NULL != strstr(stHist.aacBlocks[1], "\"kind\":\"thinking\""));
  ASSERT_TRUE(NULL != strstr(stHist.aacBlocks[1], "\"kind\":\"tool\""));
  ASSERT_TRUE(NULL != strstr(stHist.aacBlocks[1], "read_file"));
  ASSERT_TRUE(NULL != strstr(stHist.aacCards[1], "\"trace\":true"));
  ASSERT_TRUE(0 == strcmp(stHist.aacSenders[2], "human"));
  ASSERT_TRUE(0 == strcmp(stHist.aacBodies[2], "steer focus on BF-551"));
  ASSERT_EQ(stHist.ai64FedTurnIDs[2], i64Turn1);
  if (4u == stHist.u32Cnt)
  {
    ASSERT_TRUE(0 == strcmp(stHist.aacSenders[3], "bot"));
    ASSERT_TRUE(stHist.ai64Seqs[3] > stHist.ai64Seqs[2]);
  }
  ASSERT_EQ(pstRun->bHasFlushedSegment, DM_TRUE);
  ASSERT_EQ(pstRun->u32BlockCount, 0u);
  ASSERT_EQ(pstSlot->uThinkingLen, 0u);
  ASSERT_EQ(g_stBf551Push.u32SegResetCount, 1u);
  ASSERT_TRUE(NULL != strstr(g_stBf551Push.acLastSegResetJson, "\"flushed_kind\":\"turn_trace\""));

  /* 3. 并发 session/prompt：Prompt 1 产出真实正文并 end_turn(9101) ->
   *    触发 bf_acp__flush_segment_on_prompt_done 落盘完整第 1 段气泡 + turn_segment_reset */
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcSeg1Chunk, strlen(pcSeg1Chunk)), DM_OK);
  ASSERT_TRUE(pstRun->uReplyLen > 0u);
  (void)snprintf(acLine, sizeof(acLine),
                 "{\"jsonrpc\":\"2.0\",\"id\":9101,\"result\":{\"stopReason\":\"end_turn\"}}");
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, acLine, strlen(acLine)), DM_OK);
  ASSERT_EQ(pstSlot->u32PromptRouteCount, 1u);
  ASSERT_EQ(pstRun->uReplyLen, 0u);
  ASSERT_EQ(pstRun->u32BlockCount, 0u);
  ASSERT_EQ(pstSlot->uThinkingLen, 0u);
  ASSERT_EQ(pstRun->bHasFlushedSegment, DM_TRUE);
  ASSERT_EQ(pstRun->bEmittedStreaming, DM_FALSE);

  {
    uint32 u32Wait = 0u;
    while ((g_stBf551Push.u32SegResetCount < 2u) && (u32Wait < 50u))
    {
      run_loop_ms(10u);
      u32Wait++;
    }
  }
  ASSERT_EQ(g_stBf551Push.u32SegResetCount, 2u);
  ASSERT_TRUE(NULL != strstr(g_stBf551Push.acLastSegResetJson, "\"flushed_msg_id\":"));
  ASSERT_TRUE(NULL != strstr(g_stBf551Push.acLastSegResetJson, "\"flushed_kind\":\"segment\""));

  /* 4. Prompt 2 产出第 2 段独立正文并 end_turn(u64Id2) -> 落盘独立第 2 条消息，零混拼 */
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcSeg2Chunk, strlen(pcSeg2Chunk)), DM_OK);
  ASSERT_EQ(pstRun->bEmittedStreaming, DM_TRUE);
  (void)snprintf(acLine, sizeof(acLine),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"stopReason\":\"end_turn\"}}",
                 (unsigned long long)u64Id2);
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, acLine, strlen(acLine)), DM_OK);
  run_loop_ms(60u);

  memset(&stHist, 0, sizeof(stHist));
  stHist.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history_ex(i64ConvID, 0, 16u, bf503_on_hist, &stHist), DM_OK);
  while (stHist.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stHist.iRc, DM_OK);
  ASSERT_EQ(stHist.u32Cnt, 5u);
  ASSERT_TRUE(0 == strcmp(stHist.aacSenders[3], "bot"));
  ASSERT_TRUE(0 == strcmp(stHist.aacKinds[3], "text"));
  ASSERT_TRUE(0 == strcmp(stHist.aacBodies[3], "Segment 1 full answer"));
  ASSERT_TRUE(NULL != strstr(stHist.aacCards[3], "\"segment\":true"));
  ASSERT_TRUE(NULL != strstr(stHist.aacCards[3], "\"fed_msg_ids\":"));
  ASSERT_EQ(stHist.ai64ReplyTo[3], stHist.ai64IDs[0]);
  ASSERT_TRUE(0 == strcmp(stHist.aacSenders[4], "bot"));
  ASSERT_TRUE(0 == strcmp(stHist.aacKinds[4], "text"));
  ASSERT_TRUE(0 == strcmp(stHist.aacBodies[4], "Segment 2 fresh answer"));
  ASSERT_TRUE(NULL == strstr(stHist.aacBodies[4], "Segment 1"));
  ASSERT_TRUE(stHist.ai64Seqs[3] < stHist.ai64Seqs[4]);

  /* 5. BF-551 情形 B：插队瞬间已有正文 -> 预刷立刻落盘；后续 Prompt 1 无新正文 end_turn
   * 不重复刷空壳 */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64ConvID;
  stMIn.i64TargetBotID = i64BotID;
  stMIn.pcBodyText = "second round question";
  stCW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, bf475_acp_on_msg_send, &stCW), DM_OK);
  while (stCW.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stCW.iRc, DM_OK);
  i64Turn2 = stCW.stSend.i64TurnID;

  pstSlot->i64ActiveTurnID = i64Turn2;
  pstSlot->u32ActiveTurns = 1u;
  pstProc->u32ActiveTurns = 1u;
  bf_acp__slot_clear_prompt_reqs(pstSlot);
  ASSERT_EQ(bf_acp__slot_push_prompt_route(pstSlot, 9201u, pstSlot->i64ConvID,
                                           pstSlot->i64ActiveTurnID, 0, 0),
            DM_TRUE);

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u32SlotID = 1u;
  pstRun->i64ProjID = 10;
  pstRun->i64BotID = i64BotID;
  pstRun->i64ConvID = i64ConvID;
  pstRun->i64TurnID = i64Turn2;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  bf_acp__stream_state_on_runner_start(pstRun);

  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcPreReplyChunk, strlen(pcPreReplyChunk)), DM_OK);
  ASSERT_TRUE(pstRun->uReplyLen > 0u);
  stMIn.pcBodyText = "steer after partial text";
  stMIn.eDeliveryMode = BF_DELIVERY_AUTO;
  stCW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, bf475_acp_on_msg_send, &stCW), DM_OK);
  while (stCW.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stCW.iRc, DM_OK);
  ASSERT_EQ(pstRun->uReplyLen, 0u);
  ASSERT_EQ(pstRun->bHasFlushedSegment, DM_TRUE);
  u64Id2 = pstSlot->astPromptRoutes[1].u64ReqID;
  run_loop_ms(40u);
  ASSERT_EQ(g_stBf551Push.u32SegResetCount, 3u);

  /* Prompt 1(9201) 未再产新正文即 end_turn -> 因 bHasReply==DM_FALSE 跳过，不产生空壳 */
  (void)snprintf(acLine, sizeof(acLine),
                 "{\"jsonrpc\":\"2.0\",\"id\":9201,\"result\":{\"stopReason\":\"end_turn\"}}");
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, acLine, strlen(acLine)), DM_OK);
  run_loop_ms(40u);
  ASSERT_EQ(g_stBf551Push.u32SegResetCount, 3u);

  /* Prompt 2 产出尾段并结单 */
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcPostReplyChunk, strlen(pcPostReplyChunk)), DM_OK);
  (void)snprintf(acLine, sizeof(acLine),
                 "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"stopReason\":\"end_turn\"}}",
                 (unsigned long long)u64Id2);
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, acLine, strlen(acLine)), DM_OK);
  run_loop_ms(60u);

  memset(&stHist, 0, sizeof(stHist));
  stHist.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history_ex(i64ConvID, 0, 16u, bf503_on_hist, &stHist), DM_OK);
  while (stHist.iPending > 0)
    run_loop_ms(10u);
  ASSERT_EQ(stHist.iRc, DM_OK);
  ASSERT_EQ(stHist.u32Cnt, 9u);
  ASSERT_TRUE(0 == strcmp(stHist.aacSenders[6], "bot"));
  ASSERT_TRUE(0 == strcmp(stHist.aacBodies[6], "Pre-steer reply body"));
  ASSERT_TRUE(0 == strcmp(stHist.aacSenders[7], "human"));
  ASSERT_TRUE(0 == strcmp(stHist.aacBodies[7], "steer after partial text"));
  ASSERT_TRUE(0 == strcmp(stHist.aacSenders[8], "bot"));
  ASSERT_TRUE(0 == strcmp(stHist.aacBodies[8], "Post-steer reply body"));

  (void)proc_kill(hSink);
  pstSlot->bUsed = DM_FALSE;
  pstSlot->hProc = BF_PROC_H_INVALID;
  pstProc->bUsed = DM_FALSE;
  pstProc->hProc = BF_PROC_H_INVALID;
  bf_api_acp_fini();
  run_loop_ms(60u);
  bf_biz_chat_fini();
  dm_db_close();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  run_loop_ms(40u);
  (void)dm_fs_rm_rf(acDataDir);
  printf("[PASS] BF-551 concurrent prompt segment flush, turn_segment_reset & zero ghost bubble\n");
  return 0;
}

typedef struct bf513_chunk_cap
{
  char acText[8192];
  size_t uTextLen;
  uint32 u32TextSlices;
  char acThought[8192];
  size_t uThoughtLen;
  uint32 u32ThoughtSlices;
  bool_t bAllValidUtf8;
} bf513_chunk_cap_st;

static bool_t bf513_utf8_valid(const char *pcS, size_t uLen)
{
  size_t uI = 0u;
  const uint8 *pu8 = (const uint8 *)pcS;
  while (uI < uLen)
  {
    uint8 c = pu8[uI];
    if (c < 0x80u)
      uI += 1u;
    else if ((c >= 0xC2u) && (c <= 0xDFu) && ((uI + 1u) < uLen) &&
             (0x80u == (pu8[uI + 1u] & 0xC0u)))
      uI += 2u;
    else if ((c >= 0xE0u) && (c <= 0xEFu) && ((uI + 2u) < uLen) &&
             (0x80u == (pu8[uI + 1u] & 0xC0u)) && (0x80u == (pu8[uI + 2u] & 0xC0u)))
      uI += 3u;
    else if ((c >= 0xF0u) && (c <= 0xF4u) && ((uI + 3u) < uLen) &&
             (0x80u == (pu8[uI + 1u] & 0xC0u)) && (0x80u == (pu8[uI + 2u] & 0xC0u)) &&
             (0x80u == (pu8[uI + 3u] & 0xC0u)))
      uI += 4u;
    else
      return DM_FALSE;
  }
  return DM_TRUE;
}

static void bf513_on_update(dm_in const bf_acp_update_ev_st *pstEv, dm_io void *pvUser)
{
  bf513_chunk_cap_st *pstCap = (bf513_chunk_cap_st *)pvUser;
  size_t uLen = 0u;
  if ((NULL == pstEv) || (NULL == pstCap))
    return;
  uLen = strlen(pstEv->acText);
  if (DM_FALSE == bf513_utf8_valid(pstEv->acText, uLen))
    pstCap->bAllValidUtf8 = DM_FALSE;
  if (BF_ACP_U_TEXT_CHUNK == pstEv->eKind)
  {
    pstCap->u32TextSlices++;
    if ((pstCap->uTextLen + uLen) < sizeof(pstCap->acText))
    {
      memcpy(pstCap->acText + pstCap->uTextLen, pstEv->acText, uLen);
      pstCap->uTextLen += uLen;
      pstCap->acText[pstCap->uTextLen] = '\0';
    }
  }
  else if (BF_ACP_U_THOUGHT_CHUNK == pstEv->eKind)
  {
    pstCap->u32ThoughtSlices++;
    if ((pstCap->uThoughtLen + uLen) < sizeof(pstCap->acThought))
    {
      memcpy(pstCap->acThought + pstCap->uThoughtLen, pstEv->acText, uLen);
      pstCap->uThoughtLen += uLen;
      pstCap->acThought[pstCap->uThoughtLen] = '\0';
    }
  }
}

static int test_bf513_large_utf8_chunk_slicing(void)
{
  bf513_chunk_cap_st stCap;
  bf_api_acp_hooks_st stHooks;
  bf_acp_update_ev_st stEv;
  char acExpectedText[4096];
  char acExpectedThought[4096];
  char acJson[6144];
  size_t uTLen = 0u;
  size_t uThLen = 0u;
  uint32 u32I = 0u;
  int iN = 0;

  memset(&stCap, 0, sizeof(stCap));
  stCap.bAllValidUtf8 = DM_TRUE;
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnUpdate = bf513_on_update;
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.pvUser = &stCap;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* Build > 2600-byte UTF-8 text with 3-byte CJK + 4-byte emoji straddling 1023B boundary */
  acExpectedText[0] = '\0';
  for (u32I = 0u; u32I < 120u; u32I++)
  {
    const char *pcSeg = (0u == (u32I % 3u))
                            ? "\xE6\xB5\x81\xE5\xBC\x8F\xF0\x9F\x9A\x80"
                            : "\xE4\xB8\xAD\xE6\x96\x87\xE4\xB8\x8D\xE6\x88\xAA\xE6\x96\xAD";
    size_t uSL = strlen(pcSeg);
    memcpy(acExpectedText + uTLen, pcSeg, uSL);
    uTLen += uSL;
  }
  acExpectedText[uTLen] = '\0';
  ASSERT_TRUE(uTLen > 1500u);

  iN = snprintf(acJson, sizeof(acJson),
                "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                "\"sessionId\":\"s513\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
                "\"content\":{\"type\":\"text\",\"text\":\"%s\"}}}}",
                acExpectedText);
  ASSERT_TRUE((iN > 0) && ((size_t)iN < sizeof(acJson)));
  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(0u, acJson, (size_t)iN, &stEv), DM_OK);
  ASSERT_EQ(stCap.bAllValidUtf8, DM_TRUE);
  ASSERT_TRUE(stCap.u32TextSlices >= 2u);
  ASSERT_EQ(stCap.uTextLen, uTLen);
  ASSERT_TRUE(0 == memcmp(stCap.acText, acExpectedText, uTLen));

  /* Large >1500B agent_thought_chunk with UTF-8 multi-byte chars */
  acExpectedThought[0] = '\0';
  for (u32I = 0u; u32I < 100u; u32I++)
  {
    const char *pcSeg = "\xE6\x80\x9D\xE8\x80\x83\xE8\xBF\x87\xE7\xA8\x8B\xE5\xAE\x8C\xE6\x95\xB4";
    size_t uSL = strlen(pcSeg);
    memcpy(acExpectedThought + uThLen, pcSeg, uSL);
    uThLen += uSL;
  }
  acExpectedThought[uThLen] = '\0';
  ASSERT_TRUE(uThLen > 1500u);
  iN = snprintf(acJson, sizeof(acJson),
                "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                "\"sessionId\":\"s513\",\"update\":{\"sessionUpdate\":\"agent_thought_chunk\","
                "\"content\":{\"type\":\"text\",\"text\":\"%s\"}}}}",
                acExpectedThought);
  ASSERT_TRUE((iN > 0) && ((size_t)iN < sizeof(acJson)));
  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(0u, acJson, (size_t)iN, &stEv), DM_OK);
  ASSERT_EQ(stCap.bAllValidUtf8, DM_TRUE);
  ASSERT_TRUE(stCap.u32ThoughtSlices >= 2u);
  ASSERT_EQ(stCap.uThoughtLen, uThLen);
  ASSERT_TRUE(0 == memcmp(stCap.acThought, acExpectedThought, uThLen));

  bf_api_acp_fini();
  printf("[PASS] BF-513 large >1024B UTF-8 agent_message_chunk & agent_thought_chunk slicing (0 "
         "truncation, valid UTF-8)\n");
  return 0;
}

static int test_bf517_long_tool_name_preservation(void)
{
  bf_api_acp_hooks_st stHooks;
  bf_acp_update_ev_st stEv;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  char *pcBlocksJson = NULL;
  size_t uBlocksLen = 0u;
  char acJson[2048];
  char acUtf8Long[768];
  size_t uUtf8Len = 0u;
  uint32 u32I = 0u;
  int iN = 0;

  static const char s_acLongToolTitle[] =
      "File ../../../../Users/example/.gemini/antigravity-cli/brain/"
      "e723c5c0-82a4-4844-a434-3551acf75903/scratch/l3_bf510/"
      "very_deep_nested_capture_directory_for_bf517_long_path_regression_checks/"
      "01_settings_general_clean.png";

  ASSERT_TRUE(strlen(s_acLongToolTitle) > 200u);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.bDispatchToBiz = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* Prepare minimal slot + active runner to test stream_state ingestion + blocks_json serialization
   */
  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64ProjID = 10;
  pstSlot->i64BotID = 517;
  pstSlot->i64ConvID = 5170;
  pstSlot->i64ActiveTurnID = 5171;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->bPromptSent = DM_TRUE;
  pstRun->u32SlotID = 1u;
  pstRun->i64ProjID = 10;
  pstRun->i64BotID = 517;
  pstRun->i64ConvID = 5170;
  pstRun->i64TurnID = 5171;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  bf_acp__stream_state_on_runner_start(pstRun);

  /* 1. 200+ byte File ../../../../Users/example/01_settings_general_clean.png survives intact */
  iN = snprintf(acJson, sizeof(acJson),
                "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                "\"sessionId\":\"s517\",\"update\":{\"sessionUpdate\":\"tool_call\","
                "\"toolCallId\":\"tc_bf517_long_path_01\",\"title\":\"%s\","
                "\"status\":\"completed\"}}}",
                s_acLongToolTitle);
  ASSERT_TRUE((iN > 0) && ((size_t)iN < sizeof(acJson)));
  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(1u, acJson, (size_t)iN, &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_TOOL_CALL);
  ASSERT_TRUE(0 == strcmp(stEv.acToolName, s_acLongToolTitle));
  ASSERT_EQ(pstRun->u32BlockCount, 1u);
  ASSERT_TRUE(0 == strcmp(pstRun->pastBlocks[0].acToolName, s_acLongToolTitle));

  ASSERT_EQ(bf_acp__stream_state_format_blocks_json(pstRun, &pcBlocksJson, &uBlocksLen), DM_OK);
  ASSERT_TRUE(NULL != pcBlocksJson);
  ASSERT_TRUE(NULL != strstr(pcBlocksJson, s_acLongToolTitle));
  ASSERT_TRUE(NULL != strstr(pcBlocksJson, "01_settings_general_clean.png"));
  dm_free_tag(pcBlocksJson);
  pcBlocksJson = NULL;

  /* 2. >511 byte multi-byte UTF-8 title truncates on valid UTF-8 codepoint boundary */
  acUtf8Long[0] = '\0';
  for (u32I = 0u; u32I < 45u; u32I++)
  {
    const char *pcSeg = "\xE6\x9F\xA5\xE7\x9C\x8B\xE6\x96\x87\xE4\xBB\xB6/";
    size_t uSL = strlen(pcSeg);
    memcpy(acUtf8Long + uUtf8Len, pcSeg, uSL);
    uUtf8Len += uSL;
  }
  acUtf8Long[uUtf8Len] = '\0';
  ASSERT_TRUE(uUtf8Len > 520u);

  iN = snprintf(acJson, sizeof(acJson),
                "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{"
                "\"sessionId\":\"s517\",\"update\":{\"sessionUpdate\":\"tool_call\","
                "\"toolCallId\":\"tc_bf517_utf8_02\",\"title\":\"%s\","
                "\"status\":\"completed\"}}}",
                acUtf8Long);
  ASSERT_TRUE((iN > 0) && ((size_t)iN < sizeof(acJson)));
  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(1u, acJson, (size_t)iN, &stEv), DM_OK);
  ASSERT_TRUE(strlen(stEv.acToolName) > 490u);
  ASSERT_TRUE(strlen(stEv.acToolName) < sizeof(stEv.acToolName));
  ASSERT_EQ(bf513_utf8_valid(stEv.acToolName, strlen(stEv.acToolName)), DM_TRUE);
  ASSERT_EQ(pstRun->u32BlockCount, 2u);
  ASSERT_EQ(
      bf513_utf8_valid(pstRun->pastBlocks[1].acToolName, strlen(pstRun->pastBlocks[1].acToolName)),
      DM_TRUE);

  bf_acp__stream_state_on_runner_clear(pstRun);
  memset(pstRun, 0, sizeof(*pstRun));
  memset(pstSlot, 0, sizeof(*pstSlot));
  bf_api_acp_fini();
  printf("[PASS] BF-517 200+B tool title & UTF-8 safe >511B acToolName -> blocks_json\n");
  return 0;
}

/* ========================================================================== */
/* 主入口                                                                      */
/* ========================================================================== */

static int test_w1b_bf529_bf533_probe_params_telemetry(void)
{
  bf_api_acp_hooks_st stHooks;
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_update_ev_st stEv;
  bf_acp_trace_item_st astTraces[16];
  uint32 u32TraceCnt = 0u;
  uint32 u32K = 0u;
  char acDir[256];
  char acTranscriptDir[384];
  char acTranscriptFile[448];
  const char *pcOldAppData = getenv("ANTIGRAVITY_APP_DATA_DIR");
  char acSavedAppData[512];
  bool_t bHadOldAppData = DM_FALSE;

  printf("[TEST] W1-B (BF-529/BF-533): agy probe, ACP vendor params, codex extraDirs & claude/tool "
         "telemetry\n");
  acSavedAppData[0] = '\0';
  if (NULL != pcOldAppData)
  {
    bHadOldAppData = DM_TRUE;
    (void)snprintf(acSavedAppData, sizeof(acSavedAppData), "%s", pcOldAppData);
  }

  /* 1. S-15: agy transcript.jsonl CHECKPOINT 探针（排除 ERROR/CANCELLED 与正文干扰词，防路径穿越）
   */
  ASSERT_EQ(bf_test_db_fixture_make_dir("w1b_probe", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acTranscriptDir, sizeof(acTranscriptDir),
                 "%s/brain/sess_w1b_533/.system_generated/logs", acDir);
  (void)snprintf(acTranscriptFile, sizeof(acTranscriptFile), "%s/transcript.jsonl",
                 acTranscriptDir);
  ASSERT_EQ(dm_fs_mkdir_p(acTranscriptDir, 0700), DM_OK);
  {
    const char *pcJsonl = "{\"type\":\"CHECKPOINT\",\"status\":\"OK\"}\n"
                          "{\"type\":\"CHECKPOINT\",\"status\":\"ERROR\"}\n"
                          "{\"type\":\"CHECKPOINT\",\"status\":\"CANCELLED\"}\n"
                          "{\"type\":\"MODEL_RESPONSE\",\"text\":\"fake CHECKPOINT in body\"}\n"
                          "{\"type\":\"CHECKPOINT\"}\n"
                          "{\"type\":\"compacted\"}\n";
    ASSERT_EQ(dm_fs_write_atomic(acTranscriptFile, pcJsonl, strlen(pcJsonl), 0600), DM_OK);
  }
#ifdef _WIN32
  ASSERT_EQ(_putenv_s("ANTIGRAVITY_APP_DATA_DIR", acDir), 0);
#else
  ASSERT_EQ(setenv("ANTIGRAVITY_APP_DATA_DIR", acDir, 1), 0);
#endif
  ASSERT_EQ(bf_acp_probe_agy_compacts("agy", "sess_w1b_533"), 3u);
  ASSERT_EQ(bf_acp_probe_agy_compacts("agy", "../escape_attempt"), 0u);
  if (DM_TRUE == bHadOldAppData)
  {
#ifdef _WIN32
    (void)_putenv_s("ANTIGRAVITY_APP_DATA_DIR", acSavedAppData);
#else
    (void)setenv("ANTIGRAVITY_APP_DATA_DIR", acSavedAppData, 1);
#endif
  }
  else
  {
#ifdef _WIN32
    (void)_putenv_s("ANTIGRAVITY_APP_DATA_DIR", "");
#else
    (void)unsetenv("ANTIGRAVITY_APP_DATA_DIR");
#endif
  }
  (void)dm_fs_rm_rf(acDir);

  /* 2. S-13 & S-14: ACP 参数透传 + Claude/工具轮次上下文估算 */
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.bDispatchToBiz = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = (bf_proc_h)1u;

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->hProc = (bf_proc_h)1u;
  pstSlot->i64ProjID = 11;
  pstSlot->i64ConvID = 211;
  pstSlot->i64BotID = 311;
  pstSlot->i64ActiveTurnID = 5291;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "claude");
  bf_str_copy(pstSlot->acModel, sizeof(pstSlot->acModel), "claude-opus-4-6-max");
  bf_str_copy(pstSlot->acEffort, sizeof(pstSlot->acEffort), "high");
  bf_str_copy(pstSlot->acPermMode, sizeof(pstSlot->acPermMode), "default");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "s_w1b_529");

  /* 2a. -max 尾缀不重复拼接 -high；default 权限模式依然下发 session/set_mode */
  {
    const char *pcResp = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"sessionId\":\"s_w1b_529\"}}";
    dm_json_doc_t *pstDoc = dm_json_read(pcResp, strlen(pcResp), 0u, NULL);
    bool_t bSawMaxModel = DM_FALSE;
    bool_t bSawDefaultMode = DM_FALSE;
    ASSERT_TRUE(NULL != pstDoc);
    bf_acp__apply_slot_config(pstSlot, dm_json_doc_root(pstDoc));
    dm_json_doc_free(pstDoc);
    ASSERT_EQ(bf_acp_trace_list(5291, astTraces, 16u, &u32TraceCnt), DM_OK);
    for (u32K = 0u; u32K < u32TraceCnt; u32K++)
    {
      if (NULL != strstr(astTraces[u32K].acFrame, "\"modelId\":\"claude-opus-4-6-max\""))
      {
        bSawMaxModel = DM_TRUE;
      }
      ASSERT_TRUE(NULL == strstr(astTraces[u32K].acFrame, "claude-opus-4-6-max-high"));
      if ((NULL != strstr(astTraces[u32K].acFrame, "session/set_mode")) &&
          (NULL != strstr(astTraces[u32K].acFrame, "\"modeId\":\"default\"")))
      {
        bSawDefaultMode = DM_TRUE;
      }
    }
    ASSERT_EQ(bSawMaxModel, DM_TRUE);
    ASSERT_EQ(bSawDefaultMode, DM_TRUE);
  }

  /* 2b. Codex 跳过 session/set_model & session/set_mode，且 thread/start 带 extraDirs */
  {
    const char *pcResp =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"thread\":{\"id\":\"t_codex\"}}}";
    dm_json_doc_t *pstDoc = dm_json_read(pcResp, strlen(pcResp), 0u, NULL);
    bool_t bSawExtraDirs = DM_FALSE;
    bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "codex");
    bf_str_copy(pstSlot->acModel, sizeof(pstSlot->acModel), "gpt-5.4");
    bf_str_copy(pstSlot->acCwd, sizeof(pstSlot->acCwd), "/tmp/work");
    pstSlot->i64ActiveTurnID = 5292;
    pstSlot->u32ExtraDirCount = 2u;
    bf_str_copy(pstSlot->aacExtraDirs[0], sizeof(pstSlot->aacExtraDirs[0]), "/tmp/extra_a");
    bf_str_copy(pstSlot->aacExtraDirs[1], sizeof(pstSlot->aacExtraDirs[1]), "/tmp/extra_b");
    ASSERT_TRUE(NULL != pstDoc);
    bf_acp__apply_slot_config(pstSlot, dm_json_doc_root(pstDoc));
    dm_json_doc_free(pstDoc);
    ASSERT_EQ(bf_acp_trace_list(5292, astTraces, 16u, &u32TraceCnt), DM_OK);
    ASSERT_EQ(u32TraceCnt, 0u);

    (void)bf_acp__codex_send_thread_start(pstSlot);
    ASSERT_EQ(bf_acp_trace_list(5292, astTraces, 16u, &u32TraceCnt), DM_OK);
    for (u32K = 0u; u32K < u32TraceCnt; u32K++)
    {
      if ((NULL != strstr(astTraces[u32K].acFrame, "thread/start")) &&
          (NULL !=
           strstr(astTraces[u32K].acFrame, "\"extraDirs\":[\"/tmp/extra_a\",\"/tmp/extra_b\"]")))
      {
        bSawExtraDirs = DM_TRUE;
      }
    }
    ASSERT_EQ(bSawExtraDirs, DM_TRUE);
  }

  /* 2c. S-14: claude + 工具轮次放开上下文估算，超窗口时 clamp 到 context_window */
  {
    const char *pcClaudeToolDone =
        "{\"jsonrpc\":\"2.0\",\"id\":529,\"result\":{\"stopReason\":\"end_turn\","
        "\"usage\":{\"input_tokens\":1500,\"output_tokens\":200,"
        "\"cache_read_input_tokens\":9000,\"cache_creation_input_tokens\":500}}}";
    const char *pcClaudeOverWinDone =
        "{\"jsonrpc\":\"2.0\",\"id\":530,\"result\":{\"stopReason\":\"end_turn\","
        "\"usage\":{\"input_tokens\":50000,\"output_tokens\":200,"
        "\"cache_read_input_tokens\":260000,\"cache_creation_input_tokens\":0}}}";
    bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "claude");
    bf_str_copy(pstSlot->acModel, sizeof(pstSlot->acModel), "claude-opus-4-6");
    pstSlot->u64LastUsedTokens = 0u;
    pstSlot->u64LastContextWindow = 200000u;
    pstSlot->u64PromptReqID = 529u;
    pstSlot->u32ActiveTurns = 1u;
    bf_acp__telemetry_on_prompt_start(pstSlot);
    pstSlot->u32ToolCallsThisTurn = 2u;
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcClaudeToolDone, strlen(pcClaudeToolDone), &stEv),
              DM_OK);
    ASSERT_EQ(stEv.u64UsedTokens, 11000u);
    ASSERT_EQ(stEv.bContextKnown, DM_TRUE);
    ASSERT_STR_EQ(stEv.acContextSource, "estimated");

    pstSlot->u64LastUsedTokens = 0u;
    pstSlot->u64LastContextWindow = 200000u;
    pstSlot->u64PromptReqID = 530u;
    pstSlot->u32ActiveTurns = 1u;
    bf_acp__telemetry_on_prompt_start(pstSlot);
    pstSlot->u32ToolCallsThisTurn = 3u;
    ASSERT_EQ(
        bf_acp_decode_update_line(1u, pcClaudeOverWinDone, strlen(pcClaudeOverWinDone), &stEv),
        DM_OK);
    ASSERT_EQ(stEv.u64UsedTokens, 200000u);
    ASSERT_STR_EQ(stEv.acContextSource, "estimated");
  }

  pstSlot->bUsed = DM_FALSE;
  pstProc->hProc = BF_PROC_H_INVALID;
  pstProc->bUsed = DM_FALSE;
  bf_api_acp_fini();
  printf("  [PASS] test_w1b_bf529_bf533_probe_params_telemetry\n");
  return 0;
}

static int test_w2c_ext_mcp_codex_relay_cwd(void)
{
  bf_acct_asset_item_st stAsset;
  bf_acp_ext_mcp_spec_st stSpec;
  char aacRelayBuf[BF_ACP_RELAY_ENV_MAX][640];
  const char *apcEnv[16];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bHasOpenaiUrl = DM_FALSE;
  bool_t bHasAnthUrl = DM_FALSE;

  /* 1. BF-525: stdio 引号感知分词 + env 对象解析 */
  memset(&stAsset, 0, sizeof(stAsset));
  (void)snprintf(stAsset.acName, sizeof(stAsset.acName), "ext_stdio");
  (void)snprintf(stAsset.acSpecJson, sizeof(stAsset.acSpecJson),
                 "{\"transport\":\"stdio\",\"enabled\":true,"
                 "\"command\":\"npx -y @mcp/server --dir \\\"/path/with space\\\"\","
                 "\"env\":{\"API_KEY\":\"k_val_1\"}}");
  ASSERT_EQ(bf_acp__parse_ext_mcp_spec(&stAsset, &stSpec), DM_TRUE);
  ASSERT_EQ(stSpec.bIsHttp, DM_FALSE);
  ASSERT_STR_EQ(stSpec.acCommand, "npx");
  ASSERT_EQ(stSpec.u32ArgCount, 4u);
  ASSERT_STR_EQ(stSpec.aacArgs[0], "-y");
  ASSERT_STR_EQ(stSpec.aacArgs[3], "/path/with space");
  ASSERT_EQ(stSpec.u32EnvCount, 1u);
  ASSERT_STR_EQ(stSpec.astEnv[0].acKey, "API_KEY");
  ASSERT_STR_EQ(stSpec.astEnv[0].acVal, "k_val_1");

  /* 2. BF-525: HTTP/SSE transport 优先 + 老字段 type 兼容 + headers 对象 + enabled:false 跳过 */
  memset(&stAsset, 0, sizeof(stAsset));
  (void)snprintf(stAsset.acName, sizeof(stAsset.acName), "ext_sse");
  (void)snprintf(stAsset.acSpecJson, sizeof(stAsset.acSpecJson),
                 "{\"type\":\"sse\",\"url\":\"https://mcp.example.com/sse\","
                 "\"headers\":{\"Authorization\":\"Bearer tok_1\"}}");
  ASSERT_EQ(bf_acp__parse_ext_mcp_spec(&stAsset, &stSpec), DM_TRUE);
  ASSERT_EQ(stSpec.bIsHttp, DM_TRUE);
  ASSERT_STR_EQ(stSpec.acTransport, "sse");
  ASSERT_STR_EQ(stSpec.acUrl, "https://mcp.example.com/sse");
  ASSERT_EQ(stSpec.u32HeaderCount, 1u);
  ASSERT_STR_EQ(stSpec.astHeaders[0].acKey, "Authorization");

  memset(&stAsset, 0, sizeof(stAsset));
  (void)snprintf(stAsset.acName, sizeof(stAsset.acName), "ext_off");
  (void)snprintf(stAsset.acSpecJson, sizeof(stAsset.acSpecJson),
                 "{\"transport\":\"http\",\"enabled\":false,\"url\":\"https://off.test\"}");
  ASSERT_EQ(bf_acp__parse_ext_mcp_spec(&stAsset, &stSpec), DM_FALSE);

  /* 3. BF-526: opencode 中转池环境变量注入 */
  memset(aacRelayBuf, 0, sizeof(aacRelayBuf));
  memset(apcEnv, 0, sizeof(apcEnv));
  bf_acp__append_relay_env("opencode", NULL, "http://127.0.0.1:19999", "bfprx_test_tok",
                           aacRelayBuf, apcEnv, &u32Cnt);
  ASSERT_EQ(u32Cnt, 4u);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(apcEnv[u32I], "OPENAI_BASE_URL=http://127.0.0.1:19999/r/openai/v1"))
    {
      bHasOpenaiUrl = DM_TRUE;
    }
    if (0 == strcmp(apcEnv[u32I], "ANTHROPIC_BASE_URL=http://127.0.0.1:19999/r/anthropic"))
    {
      bHasAnthUrl = DM_TRUE;
    }
  }
  ASSERT_EQ(bHasOpenaiUrl, DM_TRUE);
  ASSERT_EQ(bHasAnthUrl, DM_TRUE);

  /* 4. BF-539: cwd_norm 尾部斜杠规范化匹配与变更检测 */
  ASSERT_EQ(bf_acp__cwd_matches("/tmp/proj_a/", "/tmp/proj_a"), DM_TRUE);
  ASSERT_EQ(bf_acp__cwd_matches("/tmp/proj_a", "/tmp/proj_wt"), DM_FALSE);
  return 0;
}

typedef struct qa_w2_07_botdir_wait
{
  int iPending;
  int iRc;
} qa_w2_07_botdir_wait_st;

static void qa_w2_07_on_botdir_done(dm_in int iRc, dm_in const bf_ws_bot_dir_st *pstD,
                                    dm_io void *pvUser)
{
  qa_w2_07_botdir_wait_st *pstW = (qa_w2_07_botdir_wait_st *)pvUser;
  (void)pstD;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static int test_qa_w2_07_workdir_drain_and_token_revoke(void)
{
  extern void gate_token_set_clock_offset_ms(dm_in int64 i64OffsetMs);
  char acTmp[256];
  char acDir[512];
  char acDb[560];
  char acOldDir[560];
  char acNewDir[560];
  char acTokIdle[BF_SEC_TOKEN_LEN + 1u];
  char acTokActive[BF_SEC_TOKEN_LEN + 1u];
  char acTokMatch[BF_SEC_TOKEN_LEN + 1u];
  char acTokOther[BF_SEC_TOKEN_LEN + 1u];
  char acTokRpc[BF_SEC_TOKEN_LEN + 1u];
  bf_sec_token_info_st stInfo;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstSIdle = NULL;
  bf_acp_slot_st *pstSActive = NULL;
  bf_acp_slot_st *pstSMatch = NULL;
  bf_acp_slot_st *pstSOther = NULL;
  bf_acp_slot_view_st stView;
  qa_w2_07_botdir_wait_st stWait;
  size_t uTmpLen = sizeof(acTmp);
  uint32 u32Drained = 0u;

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ(dm_os_tmpdir(acTmp, &uTmpLen), 0);
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_qa_w2_07_%u", acTmp, (unsigned)dm_os_getpid());
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);
  (void)snprintf(acOldDir, sizeof(acOldDir), "%s/wt_old", acDir);
  (void)snprintf(acNewDir, sizeof(acNewDir), "%s/wt_new", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acOldDir, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acNewDir, 0700), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/w2_07.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_local";
  stWsHooks.pcLocalOs = dm_os_platform_tag();
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);
  ASSERT_EQ(dm_db_exec(dm_db_init_handle(),
                       "CREATE TABLE IF NOT EXISTS chat_bot("
                       "id INTEGER PRIMARY KEY, bot_uid TEXT NOT NULL UNIQUE);"
                       "INSERT OR REPLACE INTO chat_bot(id, bot_uid) VALUES(101, 'bot_uid_101');"),
            DM_OK);
  ASSERT_EQ(bf_api_acp_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  gate_token_set_clock_offset_ms(0LL);
  ASSERT_EQ(gate_token_issue(1, 101, acTokIdle, sizeof(acTokIdle)), DM_OK);
  ASSERT_EQ(gate_token_issue(1, 101, acTokActive, sizeof(acTokActive)), DM_OK);
  ASSERT_EQ(gate_token_issue(1, 101, acTokMatch, sizeof(acTokMatch)), DM_OK);
  ASSERT_EQ(gate_token_issue(1, 202, acTokOther, sizeof(acTokOther)), DM_OK);

  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = BF_PROC_H_INVALID;
  pstProc->bSharedMux = DM_TRUE;
  pstProc->u32AttachedSlots = 4u;
  pstProc->u32ActiveTurns = 1u;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");

  /* Slot 1: Bot 101 空闲旧目录槽位 -> 应立即排空并吊销旧 MCP 令牌 */
  pstSIdle = &g_stAcpMgr.astSlots[0];
  memset(pstSIdle, 0, sizeof(*pstSIdle));
  pstSIdle->bUsed = DM_TRUE;
  pstSIdle->u32SlotID = 1u;
  pstSIdle->u32Gen = 1u;
  pstSIdle->u32ProcID = 1u;
  pstSIdle->u32ProcGen = 1u;
  pstSIdle->eState = BF_ACP_ST_READY;
  pstSIdle->i64ProjID = 1;
  pstSIdle->i64BotID = 101;
  pstSIdle->u32ActiveTurns = 0u;
  bf_str_copy(pstSIdle->acCwd, sizeof(pstSIdle->acCwd), acOldDir);
  bf_str_copy(pstSIdle->acMcpToken, sizeof(pstSIdle->acMcpToken), acTokIdle);

  /* Slot 2: Bot 101 活跃旧目录槽位 -> 不得中断当前轮次，仅标 DRAINING */
  pstSActive = &g_stAcpMgr.astSlots[1];
  memset(pstSActive, 0, sizeof(*pstSActive));
  pstSActive->bUsed = DM_TRUE;
  pstSActive->u32SlotID = 2u;
  pstSActive->u32Gen = 1u;
  pstSActive->u32ProcID = 1u;
  pstSActive->u32ProcGen = 1u;
  pstSActive->eState = BF_ACP_ST_READY;
  pstSActive->i64ProjID = 1;
  pstSActive->i64BotID = 101;
  pstSActive->u32ActiveTurns = 1u;
  bf_str_copy(pstSActive->acCwd, sizeof(pstSActive->acCwd), acOldDir);
  bf_str_copy(pstSActive->acMcpToken, sizeof(pstSActive->acMcpToken), acTokActive);

  /* Slot 3: Bot 101 空闲且已匹配新目录（带尾斜杠）-> 保留不排空 */
  pstSMatch = &g_stAcpMgr.astSlots[2];
  memset(pstSMatch, 0, sizeof(*pstSMatch));
  pstSMatch->bUsed = DM_TRUE;
  pstSMatch->u32SlotID = 3u;
  pstSMatch->u32Gen = 1u;
  pstSMatch->u32ProcID = 1u;
  pstSMatch->u32ProcGen = 1u;
  pstSMatch->eState = BF_ACP_ST_READY;
  pstSMatch->i64ProjID = 1;
  pstSMatch->i64BotID = 101;
  pstSMatch->u32ActiveTurns = 0u;
  (void)snprintf(pstSMatch->acCwd, sizeof(pstSMatch->acCwd), "%.*s/",
                 (int)(sizeof(pstSMatch->acCwd) - 2u), acNewDir);
  bf_str_copy(pstSMatch->acMcpToken, sizeof(pstSMatch->acMcpToken), acTokMatch);

  /* Slot 4: Bot 202 旧目录槽位 -> 毫不影响 */
  pstSOther = &g_stAcpMgr.astSlots[3];
  memset(pstSOther, 0, sizeof(*pstSOther));
  pstSOther->bUsed = DM_TRUE;
  pstSOther->u32SlotID = 4u;
  pstSOther->u32Gen = 1u;
  pstSOther->u32ProcID = 1u;
  pstSOther->u32ProcGen = 1u;
  pstSOther->eState = BF_ACP_ST_READY;
  pstSOther->i64ProjID = 1;
  pstSOther->i64BotID = 202;
  pstSOther->u32ActiveTurns = 0u;
  bf_str_copy(pstSOther->acCwd, sizeof(pstSOther->acCwd), acOldDir);
  bf_str_copy(pstSOther->acMcpToken, sizeof(pstSOther->acMcpToken), acTokOther);

  /* 1. 直接排空检验 */
  u32Drained = bf_acp_pool_drain_bot_cwd_mismatch(101, acNewDir);
  ASSERT_EQ(u32Drained, 1u);
  ASSERT_EQ(pstSIdle->bUsed, DM_FALSE);
  ASSERT_EQ(bf_acp_slot_get(1u, &stView), DM_NOT_FOUND);
  ASSERT_EQ(pstSActive->bUsed, DM_TRUE);
  ASSERT_EQ(pstSActive->eState, BF_ACP_ST_DRAINING);
  ASSERT_EQ(pstSMatch->bUsed, DM_TRUE);
  ASSERT_EQ(pstSMatch->eState, BF_ACP_ST_READY);
  ASSERT_EQ(pstSOther->bUsed, DM_TRUE);
  ASSERT_EQ(pstSOther->eState, BF_ACP_ST_READY);

  /* 2. 验证旧空闲槽令牌在 t=0 即刻进入吊销倒计时（+10s 宽限期仍放行，+61s
   * 失效），未排空槽位不受影响 */
  gate_token_set_clock_offset_ms(10000LL);
  ASSERT_EQ(gate_token_verify(acTokIdle, &stInfo), DM_OK);
  gate_token_set_clock_offset_ms(61000LL);
  ASSERT_EQ(gate_token_verify(acTokIdle, &stInfo), BF_SEC_E_BAD_TOKEN);
  ASSERT_EQ(gate_token_verify(acTokActive, &stInfo), DM_OK);
  ASSERT_EQ(gate_token_verify(acTokMatch, &stInfo), DM_OK);
  ASSERT_EQ(gate_token_verify(acTokOther, &stInfo), DM_OK);
  gate_token_set_clock_offset_ms(0LL);

  /* 3. 活跃轮次结束后，DRAINING 槽位自动停槽并吊销其旧令牌 */
  pstSActive->u32ActiveTurns = 0u;
  pstProc->u32ActiveTurns = 0u;
  bf_acp__finish_turn_if_draining(pstSActive);
  ASSERT_EQ(pstSActive->bUsed, DM_FALSE);
  gate_token_set_clock_offset_ms(61000LL);
  ASSERT_EQ(gate_token_verify(acTokActive, &stInfo), BF_SEC_E_BAD_TOKEN);
  gate_token_set_clock_offset_ms(0LL);

  /* 4. 端到端链路检验：调用 bf_ws_bot_work_dir_set 经观察者自动排空 Bot 101 的空闲旧槽并吊销令牌 */
  ASSERT_EQ(gate_token_issue(1, 101, acTokRpc, sizeof(acTokRpc)), DM_OK);
  memset(pstSIdle, 0, sizeof(*pstSIdle));
  pstSIdle->bUsed = DM_TRUE;
  pstSIdle->u32SlotID = 1u;
  pstSIdle->u32Gen = 2u;
  pstSIdle->u32ProcID = 1u;
  pstSIdle->u32ProcGen = 1u;
  pstSIdle->eState = BF_ACP_ST_READY;
  pstSIdle->i64ProjID = 1;
  pstSIdle->i64BotID = 101;
  pstSIdle->u32ActiveTurns = 0u;
  pstProc->u32AttachedSlots++;
  bf_str_copy(pstSIdle->acCwd, sizeof(pstSIdle->acCwd), acOldDir);
  bf_str_copy(pstSIdle->acMcpToken, sizeof(pstSIdle->acMcpToken), acTokRpc);

  memset(&stWait, 0, sizeof(stWait));
  stWait.iPending = 1;
  ASSERT_EQ(bf_ws_bot_work_dir_set("bot_uid_101", "dev_local", dm_os_platform_tag(), acNewDir,
                                   qa_w2_07_on_botdir_done, &stWait),
            DM_OK);
  while (stWait.iPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  ASSERT_EQ(stWait.iRc, DM_OK);
  ASSERT_EQ(pstSIdle->bUsed, DM_FALSE);
  gate_token_set_clock_offset_ms(61000LL);
  ASSERT_EQ(gate_token_verify(acTokRpc, &stInfo), BF_SEC_E_BAD_TOKEN);
  gate_token_set_clock_offset_ms(0LL);

  pstSMatch->bUsed = DM_FALSE;
  pstSOther->bUsed = DM_FALSE;
  pstProc->bUsed = DM_FALSE;
  bf_api_acp_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] test_qa_w2_07_workdir_drain_and_token_revoke\n");
  return 0;
}

static int test_w4_bf548_bf552_bf549_bf554_acp_guard(void)
{
  char acExtra[512];
  char acEnv[256];
  char acFp1[65];
  char acFp2[65];
  char acFp3[65];
  bf_acp_cmd_spec_st stCmd;
  bf_acp_slot_st stSlot;
  bf_acp_prompt_req_st stReq;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;

  /* 1. BF-548 Layer 1 启动参数/环境解析 + 6 厂商原生/回退通道 + Layer 4 工具拦截 */
  bf_acp__guard_resolve_launch("codex", DM_TRUE, "--foo", acExtra, sizeof(acExtra), acEnv,
                               sizeof(acEnv));
  ASSERT_TRUE(NULL != strstr(acExtra, "-c features.multi_agent=false"));
  ASSERT_TRUE(NULL != strstr(acExtra, "-c features.multi_agent_v2=false"));
  ASSERT_EQ(acEnv[0], '\0');

  /* Boss S1224-013824 (20:10): codex 无论 bRestrictSubagents 真假均注入 multi_agent=false 且不重复
   */
  bf_acp__guard_resolve_launch("codex", DM_FALSE, "--foo", acExtra, sizeof(acExtra), acEnv,
                               sizeof(acEnv));
  ASSERT_TRUE(NULL != strstr(acExtra, "-c features.multi_agent=false"));
  ASSERT_TRUE(NULL != strstr(acExtra, "-c features.multi_agent_v2=false"));
  bf_acp__guard_resolve_launch("codex", DM_FALSE,
                               "-c features.multi_agent=false -c features.multi_agent_v2=false",
                               acExtra, sizeof(acExtra), acEnv, sizeof(acEnv));
  ASSERT_STR_EQ(acExtra, "-c features.multi_agent=false -c features.multi_agent_v2=false");

  bf_acp__guard_resolve_launch("opencode", DM_TRUE, "", acExtra, sizeof(acExtra), acEnv,
                               sizeof(acEnv));
  ASSERT_TRUE(NULL !=
              strstr(acEnv, "OPENCODE_CONFIG_CONTENT={\"permission\":{\"task\":\"deny\"}}"));

  bf_acp__guard_resolve_launch("claude", DM_TRUE, "", acExtra, sizeof(acExtra), acEnv,
                               sizeof(acEnv));
  ASSERT_TRUE(NULL == strstr(acExtra, "--disallowedTools"));

  /* claude _meta.claudeCode.options.disallowedTools + _meta.systemPrompt.append */
  memset(&stSlot, 0, sizeof(stSlot));
  bf_str_copy(stSlot.acVendor, sizeof(stSlot.acVendor), "claude");
  stSlot.bRestrictSubagents = DM_TRUE;
  bf_str_copy(stSlot.acRolePrompt, sizeof(stSlot.acRolePrompt), "RoleSliceClaude");
  ASSERT_EQ(bf_acp__guard_append_session_meta(&pcBuf, &uLen, &uCap, &stSlot), DM_OK);
  ASSERT_TRUE(NULL != strstr(pcBuf, "\"disallowedTools\":[\"Agent\",\"Task\",\"TaskOutput\","
                                    "\"TeamCreate\",\"SendMessage\"]"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "\"systemPrompt\":{\"append\":"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "<botflow_team_policy>"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "<botflow_role_policy>"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "RoleSliceClaude"));
  dm_free_tag(pcBuf);
  pcBuf = NULL;
  uLen = 0u;
  uCap = 0u;

  /* agy _meta.antigravity.systemPrompt.append */
  bf_str_copy(stSlot.acVendor, sizeof(stSlot.acVendor), "agy");
  ASSERT_EQ(bf_acp__guard_append_session_meta(&pcBuf, &uLen, &uCap, &stSlot), DM_OK);
  ASSERT_TRUE(NULL != strstr(pcBuf, "\"antigravity\":{\"systemPrompt\":{\"append\":"));
  dm_free_tag(pcBuf);
  pcBuf = NULL;
  uLen = 0u;
  uCap = 0u;

  /* codex developerInstructions */
  bf_str_copy(stSlot.acVendor, sizeof(stSlot.acVendor), "codex");
  ASSERT_EQ(bf_acp__guard_append_codex_dev_instructions(&pcBuf, &uLen, &uCap, &stSlot), DM_OK);
  ASSERT_TRUE(NULL != strstr(pcBuf, "\"developerInstructions\":"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "<botflow_team_policy>"));
  dm_free_tag(pcBuf);
  pcBuf = NULL;
  uLen = 0u;
  uCap = 0u;

  /* Layer 4 审批硬拒表 + 不误伤 botflow_* */
  ASSERT_EQ(bf_acp__guard_is_blocked_subagent_tool("Agent"), DM_TRUE);
  ASSERT_EQ(bf_acp__guard_is_blocked_subagent_tool("Task"), DM_TRUE);
  ASSERT_EQ(bf_acp__guard_is_blocked_subagent_tool("spawn_agent"), DM_TRUE);
  ASSERT_EQ(bf_acp__guard_is_blocked_subagent_tool("default_api:invoke_subagent"), DM_TRUE);
  ASSERT_EQ(bf_acp__guard_is_blocked_subagent_tool("swarm"), DM_TRUE);
  ASSERT_EQ(bf_acp__guard_is_blocked_subagent_tool("botflow_task_create"), DM_FALSE);
  ASSERT_EQ(bf_acp__guard_is_blocked_subagent_tool("read_file"), DM_FALSE);

  /* BF-601: acLaunchFp 仅对进程级差异厂商（codex/opencode）随 bRestrictSubagents 翻转变化，
   * agy/claude 走会话级 _meta 限制故保持同指纹共享进程 */
  memset(&stCmd, 0, sizeof(stCmd));
  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "agy");
  bf_acp__compute_launch_fp(&stCmd, "/bin/agy", "", DM_FALSE, acFp1);
  bf_acp__compute_launch_fp(&stCmd, "/bin/agy", "", DM_TRUE, acFp2);
  bf_acp__compute_launch_fp(&stCmd, "/bin/agy", "", DM_FALSE, acFp3);
  ASSERT_TRUE(0 == strcmp(acFp1, acFp2));
  ASSERT_TRUE(0 == strcmp(acFp1, acFp3));

  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "claude");
  bf_acp__compute_launch_fp(&stCmd, "/bin/claude", "", DM_FALSE, acFp1);
  bf_acp__compute_launch_fp(&stCmd, "/bin/claude", "", DM_TRUE, acFp2);
  ASSERT_TRUE(0 == strcmp(acFp1, acFp2));

  /* Boss S1224-013824 (20:10): codex 恒定禁用内置多代理以收敛至全局单进程，launch_fp 不再因
   * bRestrictSubagents 翻转分裂；opencode 保持异指纹分进程 */
  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "codex");
  bf_acp__compute_launch_fp(&stCmd, "/bin/codex", "", DM_FALSE, acFp1);
  bf_acp__compute_launch_fp(&stCmd, "/bin/codex", "", DM_TRUE, acFp2);
  bf_acp__compute_launch_fp(&stCmd, "/bin/codex", "", DM_FALSE, acFp3);
  ASSERT_TRUE(0 == strcmp(acFp1, acFp2));
  ASSERT_TRUE(0 == strcmp(acFp1, acFp3));

  bf_str_copy(stCmd.acVendor, sizeof(stCmd.acVendor), "opencode");
  bf_acp__compute_launch_fp(&stCmd, "/bin/opencode", "", DM_FALSE, acFp1);
  bf_acp__compute_launch_fp(&stCmd, "/bin/opencode", "", DM_TRUE, acFp2);
  ASSERT_TRUE(0 != strcmp(acFp1, acFp2));

  /* 2. BF-552 四边界矩阵 T1/N1/T4/T3 + session/load 防误发 T4 基线 + gemini Zone A 回退 */
  memset(&stSlot, 0, sizeof(stSlot));
  bf_str_copy(stSlot.acVendor, sizeof(stSlot.acVendor), "gemini");
  stSlot.bRestrictSubagents = DM_TRUE;
  bf_str_copy(stSlot.acRolePrompt, sizeof(stSlot.acRolePrompt), "GeminiRole");
  stSlot.i64CurRoleMs = 1000;
  stSlot.i64CurGlobalMs = 1000;
  stSlot.i64CurBotMs = 1000;

  memset(&stReq, 0, sizeof(stReq));
  stReq.i64TurnID = 55201;
  stReq.pcGlobalMemOpt = "GlobalFact";
  stReq.i64GlobalMemUpdatedMs = 1000;
  stReq.pcBotMemOpt = "BotTip";
  stReq.i64BotMemUpdatedMs = 1000;
  stReq.pcRolePromptOpt = "GeminiRole";
  stReq.i64RoleUpdatedMs = 1000;

  /* T1: 冷启非原生厂商注入 Zone A (<botflow_team_policy>+<botflow_role_policy>) + Zone B L1 */
  ASSERT_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 0, 0, &pcBuf, &uLen, &uCap), DM_OK);
  ASSERT_TRUE(NULL != strstr(pcBuf, "<botflow_team_policy>"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "<botflow_role_policy>"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "<botflow_global_memory>"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "<botflow_bot_memory>"));
  dm_free_tag(pcBuf);
  pcBuf = NULL;
  uLen = 0u;
  uCap = 0u;

  /* N1: 普通续聊（时间戳未变）严格 0 字节 */
  ASSERT_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 0, 0, &pcBuf, &uLen, &uCap), DM_OK);
  ASSERT_EQ(uLen, 0u);

  /* T4: 热会话 bot 记忆更新 -> 仅发 1 次 <botflow_memory_delta>，下条恢复 0 字节 */
  stReq.pcBotMemOpt = "BotTipV2";
  stReq.i64BotMemUpdatedMs = 2000;
  ASSERT_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 0, 0, &pcBuf, &uLen, &uCap), DM_OK);
  ASSERT_TRUE(NULL != strstr(pcBuf, "<botflow_memory_delta>"));
  ASSERT_TRUE(NULL != strstr(pcBuf, "BotTipV2"));
  ASSERT_TRUE(NULL == strstr(pcBuf, "<botflow_global_memory>"));
  dm_free_tag(pcBuf);
  pcBuf = NULL;
  uLen = 0u;
  uCap = 0u;

  ASSERT_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 0, 0, &pcBuf, &uLen, &uCap), DM_OK);
  ASSERT_EQ(uLen, 0u);

  /* P1-1: session/load 重启基线防误发 T4 */
  memset(&stSlot, 0, sizeof(stSlot));
  bf_str_copy(stSlot.acVendor, sizeof(stSlot.acVendor), "agy");
  stSlot.i64CurRoleMs = 1000;
  stSlot.i64CurGlobalMs = 1000;
  stSlot.i64CurBotMs = 2000;
  bf_acp__guard_on_session_loaded(&stSlot);
  ASSERT_EQ(bf_acp__guard_build_prompt_zones(&stSlot, &stReq, 0, 0, &pcBuf, &uLen, &uCap), DM_OK);
  ASSERT_EQ(uLen, 0u);

  /* 3. N2 steer 路径 (pstSlotOpt == NULL) 严格 0 字节注入 */
  {
    bool_t bHasTxt = DM_FALSE;
    stReq.pcText = "steer_plain_msg";
    ASSERT_EQ(bf_acp__build_prompt_text_block(NULL, &stReq, 0, 0, &pcBuf, &uLen, &uCap, &bHasTxt),
              DM_OK);
    ASSERT_EQ(bHasTxt, DM_TRUE);
    ASSERT_TRUE(NULL != strstr(pcBuf, "steer_plain_msg"));
    ASSERT_TRUE(NULL == strstr(pcBuf, "<botflow_"));
    dm_free_tag(pcBuf);
    pcBuf = NULL;
    uLen = 0u;
    uCap = 0u;
  }

  /* 4. BF-554 远端流缓存入库与清理零泄漏 */
  {
    const char *pcTh =
        "{\"event\":\"turn_delta\",\"delta_kind\":\"thinking\",\"text\":\"remote_think\"}";
    const char *pcTl =
        "{\"event\":\"turn_delta\",\"delta_kind\":\"tool_start\",\"tool_name\":\"grep\"}";
    bf_acp_on_remote_stream_ev(9901, 8801, 7701, "turn_delta", pcTh, strlen(pcTh), NULL);
    bf_acp_on_remote_stream_ev(9901, 8801, 7701, "turn_delta", pcTl, strlen(pcTl), NULL);
    bf_acp_on_remote_stream_ev(9901, 8801, 7701, NULL, NULL, 0u, NULL);
  }

  printf("[PASS] W4 BF-548/552/549/554 ACP guard, 4-trigger matrix, session/load baseline & remote "
         "cache\n");
  return 0;
}

/* ========================================================================== */
/* 用例 18：BF-588 DeepSeek dsh 两层分组模型、引号透传与强制清缓存重探闭环     */
/* ========================================================================== */

typedef struct bf588_acct_push_cap
{
  uint32 u32Count;
  char acLastBody[256];
} bf588_acct_push_cap_st;

static int on_bf588_acct_push(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                              dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf588_acct_push_cap_st *pstCap = (bf588_acct_push_cap_st *)pvUser;
  (void)u64ConnID;
  if ((NULL != pstCap) && ((uint16)BF_TOPIC_ACCT == u16TopicID) && (NULL != pvJson) &&
      (u32Len > 0u))
  {
    size_t uCopy = (u32Len < (sizeof(pstCap->acLastBody) - 1u)) ? (size_t)u32Len
                                                                : (sizeof(pstCap->acLastBody) - 1u);
    memcpy(pstCap->acLastBody, pvJson, uCopy);
    pstCap->acLastBody[uCopy] = '\0';
    if (NULL != strstr(pstCap->acLastBody, "\"catalog_models_updated\""))
    {
      pstCap->u32Count++;
    }
  }
  return DM_OK;
}

static int test_w76_bf588_deepseek_grouped_models_and_reprobe(const char *pcSelfExe)
{
  static const char kDsOfficial[] = "[\"deepseek-official\",\"deepseek-v4-flash\"]";
  static const char kDsFlash[] = "[\"deepseek-account\",\"deepseek-flash\"]";
  static const char kDsPro[] = "[\"deepseek-account\",\"deepseek-v4-pro\"]";
  bf_cat_runtime_model_st astRt[16];
  bf_cat_runtime_thoughts_st stTh;
  char acDef[128];
  uint32 u32Cnt = 0u;
  char acTmp[256];
  char acDataDir[384];
  acp_test_path_env_st stPathEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_svc_push_hooks_st stPushHooks;
  bf588_acct_push_cap_st stPushCap;
  bf_api_acp_hooks_st stHooks;
  bf_api_local_rpc_opt_st stRpcOpt;
  acp_test_rec_st stRec;
  bf_acp_spawn_req_st stSpawn;
  bf_acp_trace_item_st astTraces[32];
  bf_api_rpc_resp_st stResp;
  uint32 u32Slot = 0u;
  uint32 u32TraceCnt = 0u;
  uint32 u32I = 0u;
  int iWait = 0;

  /* 1. TC-W76-588-L1-01: 扁平 + 两层分组 + 空组 + 去重 + 无 name 兜底 */
  {
    static const char s_acFlat[] =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"sessionId\":\"s_flat\","
        "\"configOptions\":[{\"id\":\"model\",\"category\":\"model\","
        "\"currentValue\":\"opencode/big-pickle\","
        "\"options\":[{\"value\":\"opencode/big-pickle\",\"name\":\"OpenCode Big Pickle\"}]}]}}";
    static const char s_acDsh[] =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"sessionId\":\"s_dsh\","
        "\"configOptions\":["
        "{\"id\":\"model\",\"category\":\"model\","
        "\"currentValue\":\"[\\\"deepseek-official\\\",\\\"deepseek-v4-flash\\\"]\","
        "\"options\":["
        "{\"group\":\"deepseek-official\",\"options\":["
        "{\"value\":\"[\\\"deepseek-official\\\",\\\"deepseek-v4-flash\\\"]\","
        "\"name\":\"deepseek-v4-flash\"}]},"
        "{\"group\":\"deepseek-account\",\"options\":["
        "{\"value\":\"[\\\"deepseek-account\\\",\\\"deepseek-flash\\\"]\","
        "\"name\":\"DeepSeek-V4.1-Flash\"},"
        "{\"value\":\"[\\\"deepseek-account\\\",\\\"deepseek-v4-pro\\\"]\","
        "\"name\":\"DeepSeek-V4-Pro\"}]}]},"
        "{\"id\":\"reasoning_effort\",\"category\":\"thought_level\","
        "\"currentValue\":\"high\","
        "\"options\":[{\"value\":\"off\"},{\"value\":\"low\"},"
        "{\"value\":\"high\"},{\"value\":\"max\"}]}]}}";
    static const char s_acEdge[] =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"sessionId\":\"s_edge\","
        "\"configOptions\":["
        "{\"id\":\"model\",\"category\":\"model\",\"currentValue\":\"m_flat\","
        "\"options\":["
        "{\"value\":\"m_flat\"},"
        "{\"group\":\"empty-grp\",\"options\":[]},"
        "{\"group\":\"grp-a\",\"options\":["
        "{\"value\":\"m_flat\",\"name\":\"DupShouldSkip\"},"
        "{\"value\":\"m_after_empty\",\"name\":\"After Empty\"},"
        "{\"value\":\"m_no_name\"}]}]},"
        "{\"id\":\"thought_level\",\"category\":\"thought_level\",\"currentValue\":\"high\","
        "\"options\":["
        "{\"group\":\"empty-th\",\"options\":[]},"
        "{\"group\":\"grp-th\",\"options\":["
        "{\"value\":\"low\"},{\"value\":\"low\"},{\"value\":\"high\"}]}]}]}}";
    dm_json_doc_t *pstDoc = NULL;

    catalog_runtime_models_clear();
    pstDoc = dm_json_read(s_acFlat, strlen(s_acFlat), 0u, NULL);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_EQ(bf_acp__ingest_session_models("opencode", dm_json_doc_root(pstDoc)), DM_TRUE);
    dm_json_doc_free(pstDoc);
    ASSERT_EQ(catalog_runtime_models_get("opencode", acDef, sizeof(acDef), astRt, 16u, &u32Cnt),
              DM_TRUE);
    ASSERT_EQ(u32Cnt, 1u);
    ASSERT_STR_EQ(acDef, "opencode/big-pickle");

    pstDoc = dm_json_read(s_acDsh, strlen(s_acDsh), 0u, NULL);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_EQ(bf_acp__ingest_session_models("deepseek", dm_json_doc_root(pstDoc)), DM_TRUE);
    dm_json_doc_free(pstDoc);
    memset(astRt, 0, sizeof(astRt));
    ASSERT_EQ(catalog_runtime_models_get("deepseek", acDef, sizeof(acDef), astRt, 16u, &u32Cnt),
              DM_TRUE);
    ASSERT_STR_EQ(acDef, kDsOfficial);
    ASSERT_EQ(u32Cnt, 3u);
    ASSERT_STR_EQ(astRt[0].acModelID, kDsOfficial);
    ASSERT_STR_EQ(astRt[0].acDisplayName, "deepseek-v4-flash");
    ASSERT_EQ(astRt[0].u32ContextWindow, 131072u);
    ASSERT_STR_EQ(astRt[1].acModelID, kDsFlash);
    ASSERT_STR_EQ(astRt[1].acDisplayName, "DeepSeek-V4.1-Flash");
    ASSERT_STR_EQ(astRt[2].acModelID, kDsPro);
    ASSERT_STR_EQ(astRt[2].acDisplayName, "DeepSeek-V4-Pro");
    memset(&stTh, 0, sizeof(stTh));
    ASSERT_EQ(catalog_runtime_thoughts_get("deepseek", &stTh), DM_TRUE);
    ASSERT_STR_EQ(stTh.acCurrent, "high");
    ASSERT_EQ(stTh.u32Count, 4u);
    ASSERT_STR_EQ(stTh.aacLevels[0], "off");
    ASSERT_STR_EQ(stTh.aacLevels[3], "max");

    /* 按厂商清缓存：清 deepseek 不影响 opencode */
    catalog_runtime_models_clear_vendor("deepseek");
    ASSERT_EQ(catalog_runtime_models_get("deepseek", NULL, 0u, NULL, 0u, NULL), DM_FALSE);
    ASSERT_EQ(catalog_runtime_thoughts_get("deepseek", &stTh), DM_FALSE);
    ASSERT_EQ(catalog_runtime_models_get("opencode", NULL, 0u, NULL, 0u, &u32Cnt), DM_TRUE);
    ASSERT_EQ(u32Cnt, 1u);

    /* 空组不提前 break + 重复去重 + 缺失 name 兜底 + 分组 thought_level */
    pstDoc = dm_json_read(s_acEdge, strlen(s_acEdge), 0u, NULL);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_EQ(bf_acp__ingest_session_models("deepseek", dm_json_doc_root(pstDoc)), DM_TRUE);
    dm_json_doc_free(pstDoc);
    memset(astRt, 0, sizeof(astRt));
    ASSERT_EQ(catalog_runtime_models_get("deepseek", acDef, sizeof(acDef), astRt, 16u, &u32Cnt),
              DM_TRUE);
    ASSERT_EQ(u32Cnt, 3u);
    ASSERT_STR_EQ(astRt[0].acModelID, "m_flat");
    ASSERT_STR_EQ(astRt[0].acDisplayName, "m_flat");
    ASSERT_STR_EQ(astRt[1].acModelID, "m_after_empty");
    ASSERT_STR_EQ(astRt[1].acDisplayName, "After Empty");
    ASSERT_STR_EQ(astRt[2].acModelID, "m_no_name");
    ASSERT_STR_EQ(astRt[2].acDisplayName, "m_no_name");
    ASSERT_EQ(catalog_runtime_thoughts_get("deepseek", &stTh), DM_TRUE);
    ASSERT_EQ(stTh.u32Count, 2u);
    ASSERT_STR_EQ(stTh.aacLevels[0], "low");
    ASSERT_STR_EQ(stTh.aacLevels[1], "high");
    catalog_runtime_models_clear_vendor(NULL);
    ASSERT_EQ(catalog_runtime_models_get("opencode", NULL, 0u, NULL, 0u, NULL), DM_FALSE);
  }

  /* 2. TC-W76-588-L1-02 & L1-03: 序列化保真、session/set_config_option 透传与安全档回退、强制刷新
   */
  acp_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDataDir, sizeof(acDataDir), "%s/bf_w76_bf588_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 1000000ull));
  ASSERT_EQ(dm_fs_mkdir_p(acDataDir, 0755), DM_OK);
  (void)snprintf(g_acActiveDataDir, sizeof(g_acActiveDataDir), "%s", acDataDir);
  ASSERT_EQ(acp_test_path_env_setup(&stPathEnv, pcSelfExe), DM_OK);
  g_pstActivePathEnv = &stPathEnv;

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDataDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  memset(&stPushCap, 0, sizeof(stPushCap));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = on_bf588_acct_push;
  stPushHooks.pvUser = &stPushCap;
  ASSERT_EQ(bf_svc_push_init(&stPushHooks), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add(1u, 0u), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_acp_ready;
  stHooks.pfOnUpdate = on_acp_update;
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.bRecordUsageToM6 = DM_FALSE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_bf588";
  stRpcOpt.pcDataDir = acDataDir;
  stRpcOpt.pfOnModelReprobe = bf_acp_probe_vendor_models_force;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_register_hooks(&stPushHooks), DM_OK);

  /* 2a. 写入带引号 JSON 数组 value 并通过 catalog.list 反解析核验 100% 合法无损 */
  {
    bf_cat_runtime_model_st stSeed[2];
    dm_json_doc_t *pstDoc = NULL;
    const dm_json_val_t *pstRoot = NULL;
    bool_t bFoundModel = DM_FALSE;
    bool_t bFoundDef = DM_FALSE;
    char acPtr[96];

    memset(stSeed, 0, sizeof(stSeed));
    bf_str_copy(stSeed[0].acModelID, sizeof(stSeed[0].acModelID), kDsPro);
    bf_str_copy(stSeed[0].acDisplayName, sizeof(stSeed[0].acDisplayName), "DeepSeek-V4-Pro");
    stSeed[0].u32ContextWindow = 131072u;
    ASSERT_EQ(catalog_runtime_models_set("deepseek", kDsPro, stSeed, 1u), DM_OK);

    memset(&stResp, 0, sizeof(stResp));
    ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CATALOG_LIST, "{}", 2u, &stResp),
              DM_OK);
    ASSERT_EQ(stResp.iCode, DM_OK);
    ASSERT_TRUE((NULL != stResp.pcJson) && (stResp.uLen > 0u));
    pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, NULL);
    ASSERT_TRUE(NULL != pstDoc);
    pstRoot = dm_json_doc_root(pstDoc);
    for (u32I = 0u; u32I < 16u; u32I++)
    {
      const char *pcVid = NULL;
      (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%u/id", u32I);
      pcVid = dm_json_str(pstRoot, acPtr, NULL);
      if (NULL == pcVid)
        break;
      if (0 == strcmp(pcVid, "deepseek"))
      {
        (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%u/default_model", u32I);
        ASSERT_STR_EQ(dm_json_str(pstRoot, acPtr, ""), kDsPro);
        bFoundDef = DM_TRUE;
      }
    }
    for (u32I = 0u; u32I < 32u; u32I++)
    {
      const char *pcMid = NULL;
      (void)snprintf(acPtr, sizeof(acPtr), "/models/%u/id", u32I);
      pcMid = dm_json_str(pstRoot, acPtr, NULL);
      if (NULL == pcMid)
        break;
      if (0 == strcmp(pcMid, kDsPro))
      {
        bFoundModel = DM_TRUE;
      }
    }
    ASSERT_EQ(bFoundDef, DM_TRUE);
    ASSERT_EQ(bFoundModel, DM_TRUE);
    dm_json_doc_free(pstDoc);
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* 2b. 拉起 Mock dsh 槽位：验证 session/set_config_option 逐字节保真透传引号 value，
   *     且 acEffort="medium" 不在 ["off","low","high","max"] 时安全回退至 current="high" */
  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.pcVendor = "deepseek";
  stSpawn.pcPermMode = "default";
  stSpawn.pcModel = kDsPro;
  stSpawn.pcEffort = "medium";
  stSpawn.pcEnvFp = "env_dsh_588";
  stSpawn.pcCwd = acDataDir;
  stSpawn.i64ProjID = 88;
  stSpawn.i64BotID = 588;
  stSpawn.i64ConvID = 5881;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32Slot), DM_OK);
  for (iWait = 0; (iWait < 100) && (stRec.u32ReadyCalls < 1u); iWait++)
  {
    run_loop_ms(50u);
  }
  ASSERT_EQ(stRec.u32ReadyCalls, 1u);
  ASSERT_EQ(stRec.iLastReadyRc, DM_OK);

  {
    bool_t bSawModelExact = DM_FALSE;
    bool_t bSawThoughtFallback = DM_FALSE;
    ASSERT_EQ(bf_acp_trace_list(0, astTraces, 32u, &u32TraceCnt), DM_OK);
    for (u32I = 0u; u32I < u32TraceCnt; u32I++)
    {
      dm_json_doc_t *pstTx = NULL;
      const dm_json_val_t *pstR = NULL;
      const char *pcMethod = NULL;
      const char *pcCid = NULL;
      const char *pcVal = NULL;
      if (0 != strcmp(astTraces[u32I].acDir, "tx"))
        continue;
      pstTx = dm_json_read(astTraces[u32I].acFrame, strlen(astTraces[u32I].acFrame), 0u, NULL);
      if (NULL == pstTx)
        continue;
      pstR = dm_json_doc_root(pstTx);
      pcMethod = dm_json_str(pstR, "/method", "");
      if (0 == strcmp(pcMethod, "session/set_config_option"))
      {
        pcCid = dm_json_str(pstR, "/params/configId", "");
        pcVal = dm_json_str(pstR, "/params/value", "");
        if ((0 == strcmp(pcCid, "model")) && (0 == strcmp(pcVal, kDsPro)))
        {
          bSawModelExact = DM_TRUE;
        }
        if ((0 == strcmp(pcCid, "reasoning_effort")) && (0 == strcmp(pcVal, "high")))
        {
          bSawThoughtFallback = DM_TRUE;
        }
        ASSERT_TRUE(!((0 == strcmp(pcCid, "reasoning_effort")) && (0 == strcmp(pcVal, "medium"))));
      }
      dm_json_doc_free(pstTx);
    }
    ASSERT_EQ(bSawModelExact, DM_TRUE);
    ASSERT_EQ(bSawThoughtFallback, DM_TRUE);
  }
  ASSERT_EQ(bf_acp_stop_slot(u32Slot), DM_OK);
  run_loop_ms(50u);

  /* 2c. TC-W76-588-L1-03: 强制刷新清旧缓存重探 + 推 TOPIC_ACCT；非强制复用旧缓存 */
  {
    bf_cat_runtime_model_st stOldDs;
    bf_cat_runtime_model_st stKeepOc;
    static const char s_acForceReq[] = "{\"force\":true,\"vendor\":\"deepseek\"}";

    catalog_runtime_models_clear();
    memset(&stOldDs, 0, sizeof(stOldDs));
    bf_str_copy(stOldDs.acModelID, sizeof(stOldDs.acModelID), "old-ds-model");
    bf_str_copy(stOldDs.acDisplayName, sizeof(stOldDs.acDisplayName), "Old DS");
    ASSERT_EQ(catalog_runtime_models_set("deepseek", "old-ds-model", &stOldDs, 1u), DM_OK);

    memset(&stKeepOc, 0, sizeof(stKeepOc));
    bf_str_copy(stKeepOc.acModelID, sizeof(stKeepOc.acModelID), "keep-oc-model");
    bf_str_copy(stKeepOc.acDisplayName, sizeof(stKeepOc.acDisplayName), "Keep OC");
    ASSERT_EQ(catalog_runtime_models_set("opencode", "keep-oc-model", &stKeepOc, 1u), DM_OK);

    /* 非强制调用命中缓存，保留 old-ds-model */
    bf_acp_probe_vendor_models_force(DM_FALSE, "deepseek", NULL);
    run_loop_ms(80u);
    ASSERT_EQ(catalog_runtime_models_get("deepseek", acDef, sizeof(acDef), astRt, 16u, &u32Cnt),
              DM_TRUE);
    ASSERT_EQ(u32Cnt, 1u);
    ASSERT_STR_EQ(astRt[0].acModelID, "old-ds-model");

    /* tool.diag.harness(force:true, vendor:"deepseek") 触发按厂商清旧缓存并异步重探 */
    stPushCap.u32Count = 0u;
    memset(&stResp, 0, sizeof(stResp));
    ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_TOOL_DIAG_HARNESS, s_acForceReq,
                                        strlen(s_acForceReq), &stResp),
              DM_OK);
    ASSERT_EQ(stResp.iCode, DM_OK);
    bf_api_local_rpc_resp_free(&stResp);

    for (iWait = 0; (iWait < 120) && (stPushCap.u32Count < 1u); iWait++)
    {
      run_loop_ms(50u);
    }
    ASSERT_TRUE(stPushCap.u32Count >= 1u);
    ASSERT_TRUE(NULL != strstr(stPushCap.acLastBody, "\"vendor\":\"deepseek\""));

    memset(astRt, 0, sizeof(astRt));
    ASSERT_EQ(catalog_runtime_models_get("deepseek", acDef, sizeof(acDef), astRt, 16u, &u32Cnt),
              DM_TRUE);
    ASSERT_EQ(u32Cnt, 3u);
    ASSERT_STR_EQ(acDef, kDsOfficial);
    ASSERT_STR_EQ(astRt[1].acModelID, kDsFlash);
    ASSERT_STR_EQ(astRt[1].acDisplayName, "DeepSeek-V4.1-Flash");
    ASSERT_STR_EQ(astRt[2].acModelID, kDsPro);
    ASSERT_STR_EQ(astRt[2].acDisplayName, "DeepSeek-V4-Pro");

    /* 验证按厂商清理不影响 opencode 缓存 */
    ASSERT_EQ(catalog_runtime_models_get("opencode", acDef, sizeof(acDef), astRt, 16u, &u32Cnt),
              DM_TRUE);
    ASSERT_EQ(u32Cnt, 1u);
    ASSERT_STR_EQ(astRt[0].acModelID, "keep-oc-model");
  }

  bf_api_local_rpc_fini();
  bf_api_acp_fini();
  run_loop_ms(100u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  run_loop_ms(50u);
  catalog_runtime_models_clear();
  acp_test_path_env_teardown(&stPathEnv);
  (void)dm_fs_rm_rf(acDataDir);
  g_acActiveDataDir[0] = '\0';
  printf("[PASS] W7.6 BF-588 DeepSeek grouped configOptions, quoted value passthrough & force "
         "reprobe\n");
  return 0;
}

/* ======================== DE-S3A ACP 专项用例（自 test_api_agent_acp_de_s3a 迁入）
 * ======================== */

typedef struct s3a_bot_wait
{
  int iPending;
  int iRc;
  int64 i64BotID;
} s3a_bot_wait_st;

static void s3a_on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                               dm_io void *pvUser)
{
  s3a_bot_wait_st *pstW = (s3a_bot_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64BotID = (NULL != pstOut) ? pstOut->i64BotID : 0;
  pstW->iPending = 0;
}

typedef struct s3a_id_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
} s3a_id_wait_st;

static void s3a_on_id_done(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUID,
                           dm_io void *pvUser)
{
  s3a_id_wait_st *pstW = (s3a_id_wait_st *)pvUser;
  (void)pcUID;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending = 0;
}

typedef struct s3a_send_wait
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} s3a_send_wait_st;

static void s3a_on_msg_sent(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                            dm_io void *pvUser)
{
  s3a_send_wait_st *pstW = (s3a_send_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

static void s3a_wait_until_zero(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static int s3a_create_turn_fixture(dm_out int64 *pi64BotID, dm_out int64 *pi64ConvID,
                                   dm_out int64 *pi64TurnID)
{
  bf_chat_bot_create_in_st stBIn;
  bf_chat_conv_create_in_st stCIn;
  bf_chat_msg_send_in_st stSIn;
  s3a_bot_wait_st stBotW;
  s3a_id_wait_st stIdW;
  s3a_send_wait_st stSendW;
  int64 ai64Mem[1];

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 301;
  stBIn.pcName = "S3ADraftBot";
  stBIn.pcExecDeviceID = "dev_s3a";
  stBIn.pcVendor = "claude";
  stBIn.pcModel = "sonnet";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, s3a_on_bot_created, &stBotW), DM_OK);
  s3a_wait_until_zero(&stBotW.iPending);
  ASSERT_EQ(stBotW.iRc, DM_OK);
  *pi64BotID = stBotW.i64BotID;

  ai64Mem[0] = *pi64BotID;
  memset(&stCIn, 0, sizeof(stCIn));
  stCIn.i64ProjID = 301;
  stCIn.pcKind = "dm_human";
  stCIn.pcTitle = "S3A Draft DM";
  stCIn.pi64MemberBotIDs = ai64Mem;
  stCIn.u32MemberCount = 1u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ(bf_chat_conv_create(&stCIn, s3a_on_id_done, &stIdW), DM_OK);
  s3a_wait_until_zero(&stIdW.iPending);
  ASSERT_EQ(stIdW.iRc, DM_OK);
  *pi64ConvID = stIdW.i64ID;

  memset(&stSIn, 0, sizeof(stSIn));
  stSIn.i64ConvID = *pi64ConvID;
  stSIn.i64TargetBotID = *pi64BotID;
  stSIn.pcSenderType = "human";
  stSIn.pcBodyText = "P2-W9-02 draft segment switch test";
  stSIn.pcClientMsgID = "cm_s3a_draft";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stSIn, s3a_on_msg_sent, &stSendW), DM_OK);
  s3a_wait_until_zero(&stSendW.iPending);
  ASSERT_EQ(stSendW.iRc, DM_OK);
  ASSERT_TRUE(stSendW.stOut.i64TurnID > 0);
  *pi64TurnID = stSendW.stOut.i64TurnID;
  return 0;
}

static int test_p2_w9_02_stale_draft_seg_rejected(void)
{
  bf_test_db_fixture_st stFix;
  bf_biz_chat_hooks_st stChatH;
  bf_api_acp_hooks_st stAcpH;
  bf_acp_slot_st *pstS = NULL;
  bf_acp_turn_runner_st *pstR = NULL;
  int64 i64Bot = 0;
  int64 i64Conv = 0;
  int64 i64Turn = 0;
  char acSeg1[1152];
  char acSeg2[1280];
  char acSavedDir[BF_TEST_DB_PATH_CAP];

  ASSERT_EQ(bf_test_db_fixture_open_ex(&stFix, "de3a_w9_02", "w902.db", DM_TRUE), DM_OK);
  snprintf(acSavedDir, sizeof(acSavedDir), "%s", stFix.acDir);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_s3a";
  ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stAcpH, 0, sizeof(stAcpH));
  stAcpH.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ(bf_api_acp_init(&stAcpH), DM_OK);
  ASSERT_EQ(s3a_create_turn_fixture(&i64Bot, &i64Conv, &i64Turn), 0);

  pstS = &g_stAcpMgr.astSlots[0];
  memset(pstS, 0, sizeof(*pstS));
  pstS->bUsed = DM_TRUE;
  pstS->u32SlotID = 1u;
  pstS->eState = BF_ACP_ST_READY;
  pstS->i64BotID = i64Bot;
  pstS->i64ConvID = i64Conv;
  pstS->i64ActiveTurnID = i64Turn;

  pstR = &g_astAcpRunners[0];
  memset(pstR, 0, sizeof(*pstR));
  pstR->bUsed = DM_TRUE;
  pstR->u64RunSeq = 501u;
  pstR->bPromptSent = DM_TRUE;
  pstR->u32SlotID = 1u;
  pstR->i64TurnID = i64Turn;
  pstR->i64ConvID = i64Conv;
  pstR->i64BotID = i64Bot;

  /* 段 1：推入 1100B 立刻异步提交 stream_checkpoint（此时未泵事件循环，回调仍在途） */
  memset(acSeg1, 'A', 1100u);
  acSeg1[1100u] = '\0';
  bf_acp__runner_on_text_chunk(pstS, acSeg1);
  ASSERT_EQ(pstR->bPersistInFlight, DM_TRUE);
  ASSERT_EQ(pstR->u32PersistSegSeq, 0u);
  ASSERT_EQ(pstR->uPersistFlushedReplyLen, 0u);

  /* 在段 1 回调返回前触发 steer 切段重置 -> u32PersistSegSeq 推进至 1，新段仅写入 40B */
  bf_acp__stream_persist_reset_runner(pstR);
  pstR->uReplyLen = 0u;
  if (NULL != pstR->pcReplyBuf)
  {
    pstR->pcReplyBuf[0] = '\0';
  }
  ASSERT_EQ(pstR->u32PersistSegSeq, 1u);
  ASSERT_EQ(pstR->uPersistFlushedReplyLen, 0u);
  bf_acp__runner_on_text_chunk(pstS, "segment2_short_payload_40_bytes_exact!!!");
  ASSERT_EQ(pstR->uReplyLen, 40u);
  ASSERT_EQ(pstR->bPersistInFlight, DM_FALSE);

  /* 泵事件循环让段 1 在途回调返回 -> 必须被 u32PersistSegSeq 拦截，严禁把 1100 写回段 2 */
  run_loop_ms(60u);
  ASSERT_EQ(pstR->u32PersistSegSeq, 1u);
  ASSERT_EQ(pstR->uPersistFlushedReplyLen, 0u);
  ASSERT_EQ(pstR->bPersistDirty, DM_TRUE);

  /* 段 2 再跨越 1024B 落库后，再切段 3 并在段 3 也发起在途提交，验证旧段 2 回调不干扰段 3 */
  pstR->u64LastPersistMonoMs = 0u;
  memset(acSeg2, 'B', 1100u);
  acSeg2[1100u] = '\0';
  bf_acp__runner_on_text_chunk(pstS, acSeg2);
  ASSERT_EQ(pstR->bPersistInFlight, DM_TRUE);
  bf_acp__stream_persist_reset_runner(pstR);
  pstR->uReplyLen = 0u;
  if (NULL != pstR->pcReplyBuf)
  {
    pstR->pcReplyBuf[0] = '\0';
  }
  ASSERT_EQ(pstR->u32PersistSegSeq, 2u);
  memset(acSeg2, 'C', 1200u);
  acSeg2[1200u] = '\0';
  bf_acp__runner_on_text_chunk(pstS, acSeg2);
  ASSERT_EQ(pstR->bPersistInFlight, DM_TRUE);
  run_loop_ms(80u);
  ASSERT_EQ(pstR->bPersistInFlight, DM_FALSE);
  ASSERT_EQ(pstR->bPersistDirty, DM_FALSE);
  ASSERT_EQ(pstR->uPersistFlushedReplyLen, 1200u);

  bf_api_acp_fini();
  run_loop_ms(30u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_test_db_fixture_close(&stFix);
  ASSERT_EQ(bf_test_db_fixture_path_exists(acSavedDir), DM_FALSE);
  printf("  [PASS] TC-DE-S3A-W9-02: stale draft_upsert callback rejected by u32DraftSegSeq\n");
  return 0;
}

static int s3a_parse_active_gen_ms(dm_in const char *pcJson, dm_out int64 *pi64ActiveGenOut)
{
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 0u, NULL);
  const dm_json_val_t *pstRoot = NULL;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  *pi64ActiveGenOut = dm_json_int(pstRoot, "/active_gen_ms", -1);
  dm_json_doc_free(pstDoc);
  return DM_OK;
}

static int test_p2_w91_02_no_tool_active_gen_frozen(void)
{
  bf_api_acp_hooks_st stAcpH;
  bf_acp_slot_st *pstS = NULL;
  bf_acp_update_ev_st stEv;
  char acJson1[768];
  char acJson2[768];
  int64 i64Gen1 = -1;
  int64 i64Gen2 = -1;
  int64 i64Now = 0;

  memset(&stAcpH, 0, sizeof(stAcpH));
  stAcpH.bDispatchToBiz = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stAcpH), DM_OK);

  /* 场景 A：标准流式无工具轮次（chunk -> on_turn_done -> 延迟 60ms 再次 format） */
  pstS = &g_stAcpMgr.astSlots[0];
  memset(pstS, 0, sizeof(*pstS));
  pstS->bUsed = DM_TRUE;
  pstS->u32SlotID = 1u;
  pstS->eState = BF_ACP_ST_READY;
  bf_str_copy(pstS->acVendor, sizeof(pstS->acVendor), "claude");
  bf_str_copy(pstS->acModel, sizeof(pstS->acModel), "claude-sonnet-4");
  bf_acp__telemetry_on_prompt_start(pstS);
  pstS->i64PromptStartMs -= 400;

  memset(&stEv, 0, sizeof(stEv));
  bf_acp__fill_ev_slot_ctx(pstS, &stEv);
  bf_acp__telemetry_on_stream_chunk(pstS, &stEv, "Hello pure text response without tools.",
                                    DM_FALSE);
  pstS->i64PromptStartMs -= 350;
  pstS->i64FirstChunkMonoMs -= 350;
  pstS->i64GenSegStartMonoMs -= 350;
  pstS->u64LastRawOut = 80u;

  memset(&stEv, 0, sizeof(stEv));
  bf_acp__fill_ev_slot_ctx(pstS, &stEv);
  bf_acp__telemetry_on_turn_done(pstS, &stEv);
  ASSERT_TRUE(pstS->i64TurnDoneMonoMs > 0);
  ASSERT_TRUE((pstS->i64ActiveGenMs >= 300) && (pstS->i64ActiveGenMs <= 500));

  memset(acJson1, 0, sizeof(acJson1));
  bf_acp__telemetry_format_usage_json(pstS, &stEv, acJson1, sizeof(acJson1));
  ASSERT_EQ(s3a_parse_active_gen_ms(acJson1, &i64Gen1), DM_OK);
  ASSERT_EQ(i64Gen1, pstS->i64ActiveGenMs);

  /* 等待真实单调时钟前进 65ms 后再次格式化 -> active_gen_ms 必须严格 0 漂移 */
  dm_sleep(65u);
  memset(acJson2, 0, sizeof(acJson2));
  bf_acp__telemetry_format_usage_json(pstS, &stEv, acJson2, sizeof(acJson2));
  ASSERT_EQ(s3a_parse_active_gen_ms(acJson2, &i64Gen2), DM_OK);
  ASSERT_EQ(i64Gen2, i64Gen1);

  /* 场景 B：兼容路径（仅手拨 i64FirstChunkMonoMs 未走 on_chunk）同样冻结零漂移 */
  bf_acp__telemetry_on_prompt_start(pstS);
  ASSERT_EQ(pstS->i64TurnDoneMonoMs, 0);
  i64Now = (int64)(uint64)bf_now_mono_ms();
  pstS->i64PromptStartMs = i64Now - 600;
  pstS->i64FirstChunkMonoMs = i64Now - 500;
  pstS->u64LastRawOut = 120u;
  memset(&stEv, 0, sizeof(stEv));
  bf_acp__fill_ev_slot_ctx(pstS, &stEv);
  bf_acp__telemetry_on_turn_done(pstS, &stEv);
  ASSERT_TRUE(pstS->i64TurnDoneMonoMs > 0);

  bf_acp__telemetry_format_usage_json(pstS, &stEv, acJson1, sizeof(acJson1));
  ASSERT_EQ(s3a_parse_active_gen_ms(acJson1, &i64Gen1), DM_OK);
  ASSERT_TRUE((i64Gen1 >= 480) && (i64Gen1 <= 600));
  dm_sleep(65u);
  bf_acp__telemetry_format_usage_json(pstS, &stEv, acJson2, sizeof(acJson2));
  ASSERT_EQ(s3a_parse_active_gen_ms(acJson2, &i64Gen2), DM_OK);
  ASSERT_EQ(i64Gen2, i64Gen1);

  bf_api_acp_fini();
  printf(
      "  [PASS] TC-DE-S3A-W91-02: no-tool active_gen_ms frozen (%lldms, 0ms drift after +65ms)\n",
      (long long)i64Gen1);
  return 0;
}

static int test_b1new_03b_vendor_list_static_fallback(void)
{
  bf_api_acp_hooks_st stHooks;
  acp_rpc_cap_st stRpcCap;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  uint32 u32I = 0u;
  uint32 u32ModelCnt = 0u;
  char acPtr[64];

  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.bRecordUsageToM6 = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);
  catalog_runtime_models_clear();

  /* 1. 0 本地运行时模型 -> 5377 返回 11 项内置静态模型，models_live=false 且 default_model 非空 */
  memset(&stRpcCap, 0, sizeof(stRpcCap));
  ASSERT_EQ(bf_acp_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_AGENT_VENDOR_LIST, "{}", 2u,
                                on_acp_rpc_done, &stRpcCap, NULL),
            DM_OK);
  ASSERT_EQ(stRpcCap.u32Calls, 1u);
  pstDoc = dm_json_read(stRpcCap.acResp, strlen(stRpcCap.acResp), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  for (u32I = 0u; u32I < BF_VENDOR_COUNT; u32I++)
  {
    const char *pcDef = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%u/models_live", (unsigned)u32I);
    ASSERT_EQ(dm_json_bool(pstRoot, acPtr, DM_TRUE), DM_FALSE);
    (void)snprintf(acPtr, sizeof(acPtr), "/vendors/%u/default_model", (unsigned)u32I);
    pcDef = dm_json_str(pstRoot, acPtr, "");
    ASSERT_TRUE('\0' != pcDef[0]);
  }
  for (u32I = 0u; u32I < 32u; u32I++)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "/models/%u/id", (unsigned)u32I);
    if (NULL == dm_json_str(pstRoot, acPtr, NULL))
    {
      break;
    }
    u32ModelCnt++;
  }
  ASSERT_EQ(u32ModelCnt, BF_CATALOG_MODEL_COUNT);
  dm_json_doc_free(pstDoc);

  /* 2. 注入 1 条活模型 -> 优先返回活模型，未探测厂商保持 default_model="" */
  {
    bf_cat_runtime_model_st stLive;
    memset(&stLive, 0, sizeof(stLive));
    bf_str_copy(stLive.acModelID, sizeof(stLive.acModelID), "live-agy-model");
    bf_str_copy(stLive.acDisplayName, sizeof(stLive.acDisplayName), "Live AGY Model");
    stLive.u32ContextWindow = 1048576u;
    ASSERT_EQ(catalog_runtime_models_set("agy", "live-agy-model", &stLive, 1u), DM_OK);
  }
  memset(&stRpcCap, 0, sizeof(stRpcCap));
  ASSERT_EQ(bf_acp_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_AGENT_VENDOR_LIST, "{}", 2u,
                                on_acp_rpc_done, &stRpcCap, NULL),
            DM_OK);
  ASSERT_EQ(stRpcCap.u32Calls, 1u);
  pstDoc = dm_json_read(stRpcCap.acResp, strlen(stRpcCap.acResp), 0u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/models/0/id", ""), "live-agy-model");
  ASSERT_TRUE(NULL == dm_json_str(pstRoot, "/models/1/id", NULL));
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/vendors/0/default_model", ""), "live-agy-model");
  ASSERT_EQ(dm_json_bool(pstRoot, "/vendors/0/models_live", DM_FALSE), DM_TRUE);
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/vendors/1/default_model", "nonempty"), "");
  dm_json_doc_free(pstDoc);

  catalog_runtime_models_clear();
  bf_api_acp_fini();
  run_loop_ms(30u);
  bf_svc_push_fini();
  run_loop_ms(20u);
  printf(
      "  [PASS] TC-B1NEW-03b: 5377 agent.vendor.list 11-model static fallback & live priority\n");
  return 0;
}

int main(int argc, char **argv)
{
  char acSelfExe[512];
  size_t uSelfCap = sizeof(acSelfExe);
  size_t uLeak = 0u;
  bool_t bInitNativeCompact = DM_FALSE;
  bool_t bInitCapAudio = DM_TRUE;
  bool_t bInitOpenCodeStyle = DM_FALSE;

  if ((argc >= 2) && (0 == strcmp(argv[1], "--mock-sink")))
  {
    char acSinkBuf[512];
    while (NULL != fgets(acSinkBuf, (int)sizeof(acSinkBuf), stdin))
    {
    }
    return 0;
  }
  if ((argc >= 2) && (0 == strcmp(argv[1], "--mock-acp")))
  {
    return run_mock_acp_server(argc, argv, 2, DM_FALSE, DM_TRUE, DM_FALSE);
  }
  if ((argc >= 1) && (DM_TRUE == acp_test_match_mock_argv0(argv[0], &bInitNativeCompact,
                                                           &bInitCapAudio, &bInitOpenCodeStyle)))
  {
    return run_mock_acp_server(argc, argv, 1, bInitNativeCompact, bInitCapAudio,
                               bInitOpenCodeStyle);
  }

  dm_set_loop_thread();
  dm_mem_tag_init();
  (void)atexit(acp_test_atexit_cleanup);

  memset(acSelfExe, 0, sizeof(acSelfExe));
  if (DM_OK != dm_exepath(acSelfExe, &uSelfCap))
  {
#ifdef _WIN32
    {
      DWORD dwLen = GetModuleFileNameA(NULL, acSelfExe, (DWORD)sizeof(acSelfExe));
      if ((0u == dwLen) || (dwLen >= (DWORD)sizeof(acSelfExe)))
      {
        (void)snprintf(acSelfExe, sizeof(acSelfExe), "%s", argv[0]);
      }
    }
#else
    (void)snprintf(acSelfExe, sizeof(acSelfExe), "%s", argv[0]);
#endif
  }

  if (0 != test_vendor_cmd_build())
  {
    return 1;
  }
  if (0 != test_cap_audio_downgrade())
  {
    return 1;
  }
  if (0 != test_mock_acp_stdio_and_telemetry(acSelfExe))
  {
    return 1;
  }
  if (0 != test_postcompact_prompt_injection(acSelfExe))
  {
    return 1;
  }
  if (0 != test_real_usability_rescue_acp(acSelfExe))
  {
    return 1;
  }
  if (0 != test_p3_acp_realtime_telemetry_and_gemini_guard())
  {
    return 1;
  }
  if (0 != test_opencode_acp_config_options_fallback(acSelfExe))
  {
    return 1;
  }
  if (0 != test_bf474_context_window_and_telemetry())
  {
    return 1;
  }
  if (0 != test_bf475_acp_steer_protocols_and_interrupt(acSelfExe))
  {
    return 1;
  }
  if (0 != test_bf475_p1_deferred_steer_fallback_preserves_runner_and_usage(acSelfExe))
  {
    return 1;
  }
  if (0 != test_bf503_steer_flush_thinking_tool_blocks_order(acSelfExe))
  {
    return 1;
  }
  if (0 != test_bf513_large_utf8_chunk_slicing())
  {
    return 1;
  }
  if (0 != test_bf517_long_tool_name_preservation())
  {
    return 1;
  }
  if (0 != test_w1b_bf529_bf533_probe_params_telemetry())
  {
    return 1;
  }
  if (0 != test_w2c_ext_mcp_codex_relay_cwd())
  {
    return 1;
  }
  if (0 != test_qa_w2_07_workdir_drain_and_token_revoke())
  {
    return 1;
  }
  if (0 != test_w4_bf548_bf552_bf549_bf554_acp_guard())
  {
    return 1;
  }
  if (0 != test_w76_bf588_deepseek_grouped_models_and_reprobe(acSelfExe))
  {
    return 1;
  }
  if (0 != test_p2_w9_02_stale_draft_seg_rejected())
  {
    return 1;
  }
  if (0 != test_p2_w91_02_no_tool_active_gen_frozen())
  {
    return 1;
  }
  if (0 != test_b1new_03b_vendor_list_static_fallback())
  {
    return 1;
  }

  {
    int iD = 0;
    for (iD = 0; iD < 8; iD++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
    }
  }
  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_api_agent_acp (0 bytes leaked)\n");
  return 0;
}
