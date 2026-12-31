/**
 ******************************************************************************
 * @file    test_api_agent_acp_mux.c
 * @brief   BF-277 专项全量单元测试：
 *          1. 5 家 Harness 能力矩阵（agy/claude/codex/gemini/deepseek）；
 *          2. 单进程多 sessionId 并发多路复用与交错分流零串流验证；
 *          3. 非多路复用厂商（gemini/deepseek）安全退化独立进程；
 *          4. 进程级硬边界（perm_mode skip/env_fp/extra_flags）拆进程 + 轻 Toast 通知；
 *          5. 切会话 session/load（含 codex 省略 sessionId 响应）+ 失败不杀共享进程降级；
 *          6. 真实 SQLite 崩溃/重启灾难自愈闭环（session/load 恢复 + SQLite 历史摘要回退）；
 *          7. 上下文黄金水位治理（警戒去抖 + 临界 handoff_summary 持久化交接）与 0 字节泄漏。
 ******************************************************************************
 */

#include <dm.h>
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

#include <signal.h>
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
/* 自举多路复用 Mock ACP 服务端（--mock-mux-acp）                              */
/* ========================================================================== */

typedef struct pending_prompt
{
  bool_t bUsed;
  uint64 u64Id;
  char acSessId[128];
  char acText[2048];
} pending_prompt_st;

static void mock_emit_prompt_reply(const pending_prompt_st *pstP, const char *pcTag,
                                   bool_t bEchoPrompt)
{
  char acBuf[4096];
  {
    /* 转义换行与引号，兼容 [CHANNEL ...] 与 [SESSION_RECOVERY_CONTEXT] 多行 prompt */
    size_t uI = 0u;
    size_t uO = 0u;
    char acEsc[2048];
    for (uI = 0u; ('\0' != pstP->acText[uI]) && (uO + 3u < sizeof(acEsc)); uI++)
    {
      char c = pstP->acText[uI];
      if ('"' == c || '\\' == c)
      {
        acEsc[uO++] = '\\';
        acEsc[uO++] = c;
      }
      else if ('\n' == c)
      {
        acEsc[uO++] = '\\';
        acEsc[uO++] = 'n';
      }
      else if ((unsigned char)c >= 0x20u)
      {
        acEsc[uO++] = c;
      }
    }
    acEsc[uO] = '\0';
    (void)snprintf(
        acBuf, sizeof(acBuf),
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"%s\","
        "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\","
        "\"text\":\"%s[%s]:%s\"}}}}\n",
        pstP->acSessId, (DM_TRUE == bEchoPrompt) ? "ECHO" : "REPLY", pcTag, acEsc);
  }
  fputs(acBuf, stdout);
  printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"stopReason\":\"end_turn\"}}\n",
         (unsigned long long)pstP->u64Id);
  fflush(stdout);
}

static int run_mock_mux_server(int argc, char **argv)
{
  bool_t bLoadCap = DM_TRUE;
  bool_t bOmitLoadSid = DM_FALSE;
  bool_t bEchoPrompt = DM_FALSE;
  bool_t bInterleave2 = DM_FALSE;
  bool_t bReplayOnLoad = DM_FALSE;
  bool_t bBf371Mode = DM_FALSE;
  uint64 u64Bf371RunningId = 0u;
  char acBf371RunningSess[128];
  const char *pcCrashMarker = NULL;
  const char *pcDelayEofMarker = NULL;
  const char *pcVendorTag = "mux";
  uint32 u32SessSeq = 0u;
  pending_prompt_st stHeld;
  char acLine[16384];
  int i = 0;

  memset(&stHeld, 0, sizeof(stHeld));
  memset(acBf371RunningSess, 0, sizeof(acBf371RunningSess));
  (void)setvbuf(stdout, NULL, _IONBF, 0);
  for (i = 2; i < argc; i++)
  {
    if (0 == strcmp(argv[i], "--no-load"))
    {
      bLoadCap = DM_FALSE;
    }
    else if (0 == strcmp(argv[i], "--omit-load-sid"))
    {
      bOmitLoadSid = DM_TRUE;
    }
    else if (0 == strcmp(argv[i], "--echo-prompt"))
    {
      bEchoPrompt = DM_TRUE;
    }
    else if (0 == strcmp(argv[i], "--interleave-2"))
    {
      bInterleave2 = DM_TRUE;
    }
    else if (0 == strcmp(argv[i], "--replay-on-load"))
    {
      bReplayOnLoad = DM_TRUE;
    }
    else if (0 == strcmp(argv[i], "--bf371-perm-cancel"))
    {
      bBf371Mode = DM_TRUE;
    }
    else if (0 == strcmp(argv[i], "--ignore-term"))
    {
      (void)signal(SIGTERM, SIG_IGN);
    }
    else if (0 == strcmp(argv[i], "--stall-stdin"))
    {
      int iWait = 0;
      for (iWait = 0; iWait < 300; iWait++)
      {
        dm_sleep(100u);
      }
      return 0;
    }
    else if ((0 == strcmp(argv[i], "--tag")) && ((i + 1) < argc))
    {
      pcVendorTag = argv[++i];
    }
    else if ((0 == strcmp(argv[i], "--crash-marker")) && ((i + 1) < argc))
    {
      pcCrashMarker = argv[++i];
    }
    else if ((0 == strcmp(argv[i], "--delay-eof-marker")) && ((i + 1) < argc))
    {
      pcDelayEofMarker = argv[++i];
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
      printf(
          "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"protocolVersion\":1,"
          "\"agentCapabilities\":{\"loadSession\":%s,\"extraDirs\":true,"
          "\"promptCapabilities\":{\"image\":true,\"audio\":false,\"embeddedContext\":true}}}}\n",
          (unsigned long long)u64ID, (DM_TRUE == bLoadCap) ? "true" : "false");
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "initialized"))
    {
      /* Codex app-server client initialized notification (no response) */
    }
    else if (0 == strcmp(pcMethod, "thread/start"))
    {
      u32SessSeq++;
      printf("{\"id\":%llu,\"result\":{\"thread\":{\"id\":\"%s_thread_%u\"}}}\n",
             (unsigned long long)u64ID, pcVendorTag, u32SessSeq);
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "thread/resume"))
    {
      const char *pcReqTid = dm_json_str(pstRoot, "/params/threadId", "");
      if (NULL != strstr(pcReqTid, "expired_"))
      {
        printf("{\"id\":%llu,\"error\":{\"code\":-32001,\"message\":\"thread expired\"}}\n",
               (unsigned long long)u64ID);
      }
      else
      {
        printf("{\"id\":%llu,\"result\":{\"thread\":{\"id\":\"%s\"}}}\n", (unsigned long long)u64ID,
               pcReqTid);
      }
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "turn/start"))
    {
      const char *pcTid = dm_json_str(pstRoot, "/params/threadId", "");
      const char *pcTxt = dm_json_str(pstRoot, "/params/input/0/text", "");
      printf("{\"id\":%llu,\"result\":{\"turn\":{\"id\":\"turn_codex_1\",\"status\":\"inProgress\"}"
             "}}\n",
             (unsigned long long)u64ID);
      if (NULL != strstr(pcTxt, "APPROVE_CMD"))
      {
        printf("{\"id\":701,\"method\":\"item/commandExecution/requestApproval\",\"params\":{"
               "\"threadId\":\"%s\",\"turnId\":\"turn_codex_1\",\"itemId\":\"cmd_1\","
               "\"command\":\"ls -la\",\"cwd\":\"/tmp\",\"startedAtMs\":1700000000000}}\n",
               pcTid);
        fflush(stdout);
        continue;
      }
      printf("{\"method\":\"item/reasoning/summaryTextDelta\",\"params\":{"
             "\"threadId\":\"%s\",\"turnId\":\"turn_codex_1\",\"itemId\":\"rs_1\","
             "\"summaryIndex\":0,\"delta\":\"Codex thinking step.\"}}\n",
             pcTid);
      printf("{\"method\":\"item/agentMessage/delta\",\"params\":{"
             "\"threadId\":\"%s\",\"turnId\":\"turn_codex_1\",\"itemId\":\"msg_1\","
             "\"delta\":\"CODEX_OK:%s\"}}\n",
             pcTid, pcTxt);
      printf("{\"method\":\"thread/tokenUsage/updated\",\"params\":{"
             "\"threadId\":\"%s\",\"turnId\":\"turn_codex_1\",\"tokenUsage\":{"
             "\"modelContextWindow\":400000,"
             "\"last\":{\"inputTokens\":120,\"outputTokens\":45,\"cachedInputTokens\":20,"
             "\"reasoningOutputTokens\":15,\"totalTokens\":165},"
             "\"total\":{\"inputTokens\":120,\"outputTokens\":45,\"cachedInputTokens\":20,"
             "\"reasoningOutputTokens\":15,\"totalTokens\":165}}}}\n",
             pcTid);
      printf("{\"method\":\"turn/completed\",\"params\":{"
             "\"threadId\":\"%s\",\"turn\":{\"id\":\"turn_codex_1\",\"status\":\"completed\"}}}\n",
             pcTid);
      fflush(stdout);
    }
    else if (('\0' == pcMethod[0]) && (u64ID == 701u))
    {
      const char *pcDec = dm_json_str(pstRoot, "/result/decision", "");
      printf("{\"method\":\"item/agentMessage/delta\",\"params\":{"
             "\"threadId\":\"codex_thread_1\",\"turnId\":\"turn_codex_1\",\"itemId\":\"msg_2\","
             "\"delta\":\"DECISION:%s\"}}\n",
             pcDec);
      printf("{\"method\":\"turn/completed\",\"params\":{"
             "\"threadId\":\"codex_thread_1\",\"turn\":{\"id\":\"turn_codex_1\","
             "\"status\":\"completed\"}}}\n");
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "session/new"))
    {
      u32SessSeq++;
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"%s_sess_%u\"}}\n",
             (unsigned long long)u64ID, pcVendorTag, u32SessSeq);
      fflush(stdout);
    }
    else if (0 == strcmp(pcMethod, "session/load"))
    {
      const char *pcReqSid = dm_json_str(pstRoot, "/params/sessionId", "");
      if (NULL != strstr(pcReqSid, "expired_"))
      {
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,"
               "\"error\":{\"code\":-32001,\"message\":\"session expired\"}}\n",
               (unsigned long long)u64ID);
      }
      else if (DM_TRUE == bOmitLoadSid)
      {
        /* 模拟实测 codex-acp 2.7.0：session/load 成功响应不回显 sessionId 字段 */
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"models\":"
               "{\"availableModels\":[]}}}\n",
               (unsigned long long)u64ID);
      }
      else
      {
        if (DM_TRUE == bReplayOnLoad)
        {
          printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
                 "\"%s\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{"
                 "\"type\":\"text\",\"text\":\"OLD_HISTORY_LEAK\"}}}}\n",
                 pcReqSid);
          printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
                 "\"%s\",\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"old_tc\","
                 "\"title\":\"old_tool\",\"status\":\"completed\"}}}\n",
                 pcReqSid);
          printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
                 "\"%s\",\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":95000,"
                 "\"size\":100000}}}\n",
                 pcReqSid);
        }
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"sessionId\":\"%s\"}}\n",
               (unsigned long long)u64ID, pcReqSid);
      }
      fflush(stdout);
    }
    else if ((0 == strcmp(pcMethod, "session/close")) ||
             (0 == strcmp(pcMethod, "thread/unsubscribe")))
    {
      printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{}}\n", (unsigned long long)u64ID);
      fflush(stdout);
    }
    else if ((DM_TRUE == bBf371Mode) && (0 == strcmp(pcMethod, "session/cancel")))
    {
      if (u64Bf371RunningId > 0u)
      {
        /* 模拟真实 ACP CLI cancel 耗时 160ms 落停；落停前若抢发同 session prompt 会报 being
         * cancelled */
        dm_sleep(160u);
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"stopReason\":\"cancelled\"}}\n",
               (unsigned long long)u64Bf371RunningId);
        fflush(stdout);
        u64Bf371RunningId = 0u;
        acBf371RunningSess[0] = '\0';
      }
    }
    else if ((DM_TRUE == bBf371Mode) && ('\0' == pcMethod[0]) && (u64ID == 901u))
    {
      const char *pcOutcome = dm_json_str(pstRoot, "/result/outcome/outcome", "");
      if (u64Bf371RunningId > 0u)
      {
        printf("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":"
               "\"%s\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{"
               "\"type\":\"text\",\"text\":\"PERM901:%s\"}}}}\n",
               acBf371RunningSess, pcOutcome);
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"stopReason\":\"end_turn\"}}\n",
               (unsigned long long)u64Bf371RunningId);
        fflush(stdout);
        u64Bf371RunningId = 0u;
        acBf371RunningSess[0] = '\0';
      }
    }
    else if ((DM_TRUE == bBf371Mode) && ('\0' == pcMethod[0]) && (u64ID == 902u))
    {
      /* 等待随后的 session/cancel 来收口 u64Bf371RunningId */
    }
    else if (0 == strcmp(pcMethod, "session/prompt"))
    {
      const char *pcSid = dm_json_str(pstRoot, "/params/sessionId", "");
      const char *pcTxt = dm_json_str(pstRoot, "/params/prompt/0/text", "");
      if ((DM_TRUE == bBf371Mode) && (u64Bf371RunningId > 0u) &&
          (0 == strcmp(acBf371RunningSess, pcSid)))
      {
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"error\":{\"code\":-32000,"
               "\"message\":\"the running prompt is being cancelled\"}}\n",
               (unsigned long long)u64ID);
        fflush(stdout);
        dm_json_doc_free(pstDoc);
        continue;
      }
      if ((DM_TRUE == bBf371Mode) && (NULL != strstr(pcTxt, "READ_MANAGED_ATTACH:")))
      {
        const char *pcPath = strstr(pcTxt, "READ_MANAGED_ATTACH:") + 20u;
        u64Bf371RunningId = u64ID;
        (void)snprintf(acBf371RunningSess, sizeof(acBf371RunningSess), "%s", pcSid);
        printf("{\"jsonrpc\":\"2.0\",\"id\":901,\"method\":\"session/request_permission\","
               "\"params\":{\"sessionId\":\"%s\",\"toolCall\":{\"title\":\"Read file\","
               "\"kind\":\"read\",\"rawInput\":{\"file_path\":\"%s\"}},"
               "\"options\":[{\"optionId\":\"opt_once\",\"kind\":\"allow_once\"},"
               "{\"optionId\":\"opt_always\",\"kind\":\"allow_always\"},"
               "{\"optionId\":\"opt_reject\",\"kind\":\"reject_once\"}]}}\n",
               pcSid, pcPath);
        fflush(stdout);
        dm_json_doc_free(pstDoc);
        continue;
      }
      if ((DM_TRUE == bBf371Mode) && (NULL != strstr(pcTxt, "PERM_THEN_CANCEL:")))
      {
        const char *pcPath = strstr(pcTxt, "PERM_THEN_CANCEL:") + 17u;
        char acEsc[1024];
        size_t uSi = 0u;
        size_t uDi = 0u;
        for (uSi = 0u; ('\0' != pcPath[uSi]) && (uDi + 2u < sizeof(acEsc)); uSi++)
        {
          if (('\\' == pcPath[uSi]) || ('"' == pcPath[uSi]))
          {
            acEsc[uDi++] = '\\';
          }
          acEsc[uDi++] = pcPath[uSi];
        }
        acEsc[uDi] = '\0';
        u64Bf371RunningId = u64ID;
        (void)snprintf(acBf371RunningSess, sizeof(acBf371RunningSess), "%s", pcSid);
        printf("{\"jsonrpc\":\"2.0\",\"id\":902,\"method\":\"session/request_permission\","
               "\"params\":{\"sessionId\":\"%s\",\"toolCall\":{\"title\":\"read\","
               "\"kind\":\"read\",\"rawInput\":{\"file_path\":\"%s\"}},"
               "\"options\":[{\"optionId\":\"opt_once\",\"kind\":\"allow_once\"},"
               "{\"optionId\":\"opt_always\",\"kind\":\"allow_always\"},"
               "{\"optionId\":\"opt_reject\",\"kind\":\"reject_once\"}]}}\n",
               pcSid, acEsc);
        fflush(stdout);
        dm_json_doc_free(pstDoc);
        continue;
      }
      if (NULL != pcCrashMarker)
      {
        FILE *pfM = fopen(pcCrashMarker, "r");
        if (NULL != pfM)
        {
          (void)fclose(pfM);
          (void)remove(pcCrashMarker);
          dm_json_doc_free(pstDoc);
          return 1; /* 模拟共享进程处理 prompt 时突然崩溃退出 */
        }
      }
      if ((DM_TRUE == bInterleave2) && (DM_FALSE == stHeld.bUsed))
      {
        stHeld.bUsed = DM_TRUE;
        stHeld.u64Id = u64ID;
        (void)snprintf(stHeld.acSessId, sizeof(stHeld.acSessId), "%s", pcSid);
        (void)snprintf(stHeld.acText, sizeof(stHeld.acText), "%s", pcTxt);
      }
      else if ((DM_TRUE == bInterleave2) && (DM_TRUE == stHeld.bUsed))
      {
        pending_prompt_st stCur;
        memset(&stCur, 0, sizeof(stCur));
        stCur.u64Id = u64ID;
        (void)snprintf(stCur.acSessId, sizeof(stCur.acSessId), "%s", pcSid);
        (void)snprintf(stCur.acText, sizeof(stCur.acText), "%s", pcTxt);
        /* 故意乱序交错回包：先吐第二个 session 的分片，再吐第一个，再交错结束，检验零串流！ */
        printf(
            "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"%s\","
            "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\","
            "\"text\":\"B1:%s\"}}}}\n",
            stCur.acSessId, stCur.acText);
        printf(
            "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"%s\","
            "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\","
            "\"text\":\"A1:%s\"}}}}\n",
            stHeld.acSessId, stHeld.acText);
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"stopReason\":\"end_turn\"}}\n",
               (unsigned long long)stCur.u64Id);
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{\"stopReason\":\"end_turn\"}}\n",
               (unsigned long long)stHeld.u64Id);
        fflush(stdout);
        memset(&stHeld, 0, sizeof(stHeld));
      }
      else
      {
        pending_prompt_st stCur;
        memset(&stCur, 0, sizeof(stCur));
        stCur.u64Id = u64ID;
        (void)snprintf(stCur.acSessId, sizeof(stCur.acSessId), "%s", pcSid);
        (void)snprintf(stCur.acText, sizeof(stCur.acText), "%s", pcTxt);
        mock_emit_prompt_reply(&stCur, pcVendorTag, bEchoPrompt);
      }
    }
    else if (0 == strcmp(pcMethod, "session/set_mode") ||
             0 == strcmp(pcMethod, "session/set_model") ||
             0 == strcmp(pcMethod, "session/set_config_option"))
    {
      if (u64ID > 0u)
      {
        printf("{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":{}}\n", (unsigned long long)u64ID);
        fflush(stdout);
      }
    }
    dm_json_doc_free(pstDoc);
  }
  if (NULL != pcDelayEofMarker)
  {
    FILE *pfD = fopen(pcDelayEofMarker, "r");
    if (NULL != pfD)
    {
      (void)fclose(pfD);
      (void)remove(pcDelayEofMarker);
      dm_sleep(300u);
    }
  }
  return 0;
}

/* ========================================================================== */
/* 测试公共辅助（事件循环、临时目录、PATH 隔离、推送捕获）                      */
/* ========================================================================== */

static void on_stop_timer(dm_in dm_timer_st *pstT)
{
  (void)pstT;
  dm_stop(dm_default_loop());
}

static void run_loop_ms(uint32 u32Ms)
{
  dm_timer_st stT;
  memset(&stT, 0, sizeof(stT));
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_stop_timer, u32Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_timer_stop(&stT);
  dm_close((dm_handle_st *)&stT, NULL);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct mux_path_env
{
  char acBinDir[384];
  char *pcOrigPath;
  bool_t bHadOrigPath;
} mux_path_env_st;

static int write_wrapper(const char *pcDir, const char *pcName, const char *pcSelf,
                         const char *pcFlags)
{
  char acPath[512];
  char acScript[2048];
  int iN = 0;

#ifdef _WIN32
  (void)snprintf(acPath, sizeof(acPath), "%s/%s.cmd", pcDir, pcName);
  iN = snprintf(acScript, sizeof(acScript), "@echo off\r\n\"%s\" --mock-mux-acp %s %%*\r\n", pcSelf,
                (NULL != pcFlags) ? pcFlags : "");
#else
  (void)snprintf(acPath, sizeof(acPath), "%s/%s", pcDir, pcName);
  iN = snprintf(acScript, sizeof(acScript), "#!/bin/sh\nexec \"%s\" --mock-mux-acp %s \"$@\"\n",
                pcSelf, (NULL != pcFlags) ? pcFlags : "");
#endif
  if ((iN <= 0) || ((size_t)iN >= sizeof(acScript)))
  {
    return DM_OVERFLOW;
  }
  return dm_fs_write_atomic(acPath, acScript, (size_t)iN, 0755);
}

static int setup_path_env(mux_path_env_st *pstEnv, const char *pcBaseDir, const char *pcSelf,
                          const char *pcAgyFlags, const char *pcClaudeFlags,
                          const char *pcCodexFlags, const char *pcGeminiFlags,
                          const char *pcDshFlags)
{
  size_t uCap = 32768u;
  size_t uLen = uCap;
  size_t uDirLen = 0u;
  size_t uOldLen = 0u;
  char *pcNewPath = NULL;

  memset(pstEnv, 0, sizeof(*pstEnv));
  (void)snprintf(pstEnv->acBinDir, sizeof(pstEnv->acBinDir), "%s/bin", pcBaseDir);
  ASSERT_EQ(dm_fs_mkdir_p(pstEnv->acBinDir, 0755), DM_OK);
  ASSERT_EQ(write_wrapper(pstEnv->acBinDir, "agy", pcSelf, pcAgyFlags), DM_OK);
  ASSERT_EQ(write_wrapper(pstEnv->acBinDir, "claude-agent-acp", pcSelf, pcClaudeFlags), DM_OK);
  ASSERT_EQ(write_wrapper(pstEnv->acBinDir, "codex", pcSelf, pcCodexFlags), DM_OK);
  ASSERT_EQ(write_wrapper(pstEnv->acBinDir, "gemini", pcSelf, pcGeminiFlags), DM_OK);
  ASSERT_EQ(write_wrapper(pstEnv->acBinDir, "dsh", pcSelf, pcDshFlags), DM_OK);

  pstEnv->pcOrigPath = (char *)dm_calloc_tag(1u, uCap, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstEnv->pcOrigPath);
  if (0 == dm_os_getenv("PATH", pstEnv->pcOrigPath, &uLen))
  {
    pstEnv->bHadOrigPath = DM_TRUE;
  }
  uDirLen = strlen(pstEnv->acBinDir);
  uOldLen = (DM_TRUE == pstEnv->bHadOrigPath) ? strlen(pstEnv->pcOrigPath) : 0u;
  pcNewPath = (char *)dm_malloc_tag(uDirLen + 2u + uOldLen + 1u, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pcNewPath);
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
  return 0;
}

static void teardown_path_env(mux_path_env_st *pstEnv)
{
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
}

typedef struct mux_rec
{
  uint32 u32ReadyCalls;
  uint32 u32TurnDoneCalls;
  uint32 u32Slot1Chunks;
  uint32 u32Slot2Chunks;
  char acSlot1Text[512];
  char acSlot2Text[512];
  uint32 u32Slot1Id;
  uint32 u32Slot2Id;
  uint32 u32BoundaryNotices;
  uint32 u32RecoveringNotices;
  uint32 u32RecoveredNotices;
  uint32 u32WatermarkWarnNotices;
  uint32 u32WatermarkHandoffNotices;
  uint32 u32LeakChunks;
} mux_rec_st;

static void on_mux_ready(dm_in uint32 u32SlotID, dm_in int iRc, dm_in const bf_acp_caps_st *pstCaps,
                         dm_in const char *pcNativeSessID, dm_io void *pvUser)
{
  mux_rec_st *pstR = (mux_rec_st *)pvUser;
  (void)u32SlotID;
  (void)iRc;
  (void)pstCaps;
  (void)pcNativeSessID;
  pstR->u32ReadyCalls++;
}

static void on_mux_update(dm_in const bf_acp_update_ev_st *pstEv, dm_io void *pvUser)
{
  mux_rec_st *pstR = (mux_rec_st *)pvUser;
  if (BF_ACP_U_TEXT_CHUNK == pstEv->eKind)
  {
    if (NULL != strstr(pstEv->acText, "OLD_HISTORY_LEAK"))
    {
      pstR->u32LeakChunks++;
    }
    if (pstEv->u32SlotID == pstR->u32Slot1Id)
    {
      pstR->u32Slot1Chunks++;
      (void)snprintf(pstR->acSlot1Text, sizeof(pstR->acSlot1Text), "%.*s",
                     (int)(sizeof(pstR->acSlot1Text) - 1u), pstEv->acText);
    }
    else if (pstEv->u32SlotID == pstR->u32Slot2Id)
    {
      pstR->u32Slot2Chunks++;
      (void)snprintf(pstR->acSlot2Text, sizeof(pstR->acSlot2Text), "%.*s",
                     (int)(sizeof(pstR->acSlot2Text) - 1u), pstEv->acText);
    }
  }
  else if (BF_ACP_U_TURN_DONE == pstEv->eKind)
  {
    pstR->u32TurnDoneCalls++;
  }
}

static int on_mux_push_emit(dm_in uint16 u16TopicID, dm_in const char *pcKey,
                            dm_in const char *pcJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  mux_rec_st *pstR = (mux_rec_st *)pvUser;
  (void)u16TopicID;
  (void)pcKey;
  (void)u32Len;
  if (NULL != pcJson)
  {
    if (NULL != strstr(pcJson, "ACP_PROC_RESTART_BOUNDARY"))
    {
      pstR->u32BoundaryNotices++;
    }
    if (NULL != strstr(pcJson, "ACP_PROC_RECOVERING"))
    {
      pstR->u32RecoveringNotices++;
    }
    if (NULL != strstr(pcJson, "ACP_PROC_RECOVERED"))
    {
      pstR->u32RecoveredNotices++;
    }
    if (NULL != strstr(pcJson, "ACP_WATERMARK_WARN"))
    {
      pstR->u32WatermarkWarnNotices++;
    }
    if (NULL != strstr(pcJson, "ACP_WATERMARK_HANDOFF"))
    {
      pstR->u32WatermarkHandoffNotices++;
    }
  }
  return DM_OK;
}

/* ========================================================================== */
/* Test 1: 5 家 Harness 特异性能力矩阵                                         */
/* ========================================================================== */

static int test_five_vendor_capability_matrix(void)
{
  bf_acp_vendor_caps_st stC;

  ASSERT_EQ(bf_acp_vendor_mux_caps_get("agy", &stC), DM_OK);
  ASSERT_EQ(stC.bSupportsMux, DM_TRUE);
  ASSERT_EQ(stC.bSupportsSessionLoad, DM_TRUE);
  ASSERT_TRUE(stC.u32MaxMuxSessions >= 4u);

  ASSERT_EQ(bf_acp_vendor_mux_caps_get("claude", &stC), DM_OK);
  ASSERT_EQ(stC.bSupportsMux, DM_TRUE);
  ASSERT_EQ(stC.bSupportsSessionLoad, DM_TRUE);

  ASSERT_EQ(bf_acp_vendor_mux_caps_get("codex", &stC), DM_OK);
  ASSERT_EQ(stC.bSupportsMux, DM_TRUE);
  ASSERT_EQ(stC.bSupportsSessionLoad, DM_TRUE);
  ASSERT_EQ(stC.bSupportsSessionClose, DM_TRUE);

  ASSERT_EQ(bf_acp_vendor_mux_caps_get("gemini", &stC), DM_OK);
  ASSERT_EQ(stC.bSupportsMux, DM_FALSE);
  ASSERT_EQ(stC.u32MaxMuxSessions, 1u);

  ASSERT_EQ(bf_acp_vendor_mux_caps_get("deepseek", &stC), DM_OK);
  ASSERT_EQ(stC.bSupportsMux, DM_FALSE);
  ASSERT_EQ(stC.bSupportsSessionLoad, DM_FALSE);
  ASSERT_EQ(stC.u32MaxMuxSessions, 1u);

  ASSERT_EQ(bf_acp_vendor_mux_caps_get("opencode", &stC), DM_OK);
  ASSERT_EQ(stC.bSupportsMux, DM_TRUE);
  ASSERT_EQ(stC.bSupportsSessionLoad, DM_TRUE);
  ASSERT_EQ(stC.bSupportsSessionClose, DM_TRUE);
  ASSERT_EQ(stC.u32MaxMuxSessions, 64u);

  ASSERT_EQ(bf_acp_vendor_mux_caps_get("unknown_vendor", &stC), BF_CAT_E_VENDOR_UNKNOWN);
  printf("  [PASS] BF-277 Test 1: 5-vendor capability matrix\n");
  return 0;
}

/* ========================================================================== */
/* Test 2~5: 多 sessionId 并发零串流 + 非 mux 退化 + 硬边界拆进程 + session/load */
/* ========================================================================== */

static void mux_test_tmpdir(char *pcBuf, size_t uCap)
{
  size_t uLen = 0u;
  size_t uEnvCap = uCap;

  if ((NULL == pcBuf) || (0u == uCap))
  {
    return;
  }
  pcBuf[0] = '\0';
  if ((0 != dm_os_tmpdir(pcBuf, &uEnvCap)) || ('\0' == pcBuf[0]))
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

static int test_mux_concurrent_boundaries_and_session_load(const char *pcSelfExe)
{
  char acTmp[192];
  char acDir[256];
  mux_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stHooks;
  mux_rec_st stRec;
  bf_acp_spawn_req_st stSpawn;
  bf_acp_prompt_req_st stPrompt;
  bf_acp_slot_view_st stV1, stV2, stV3, stV4;
  uint32 u32S1 = 0u, u32S2 = 0u, u32STurbo = 0u, u32SFlag = 0u, u32SEnv = 0u;
  uint32 u32D1 = 0u, u32D2 = 0u, u32G1 = 0u, u32G2 = 0u;
  uint32 u32CodexLoad = 0u, u32AgyExpired = 0u;
  int iW = 0;

  mux_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf277_mux_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 10000000ull));
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  ASSERT_EQ(setup_path_env(&stEnv, acDir, pcSelfExe, "--tag agy --interleave-2", "--tag claude",
                           "--tag codex --omit-load-sid", "--tag gemini", "--tag dsh --no-load"),
            0);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_test";
  stChatHooks.pfPushEmit = on_mux_push_emit;
  stChatHooks.pvUser = &stRec;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_mux_ready;
  stHooks.pfOnUpdate = on_mux_update;
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 2A. 同一共享进程下两个不同 Bot 并发 acquire_slot -> 共享同一 OS 进程 (hProc/u32ProcID 相同) */
  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.pcVendor = "agy";
  stSpawn.pcPermMode = "default";
  stSpawn.pcEnvFp = "fp_1";
  stSpawn.pcCwd = acDir;
  stSpawn.i64ProjID = 1;
  stSpawn.i64BotID = 101;
  stSpawn.i64ConvID = 1001;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32S1), DM_OK);

  stSpawn.i64BotID = 102;
  stSpawn.i64ConvID = 1002;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32S2), DM_OK);
  ASSERT_TRUE(u32S1 != u32S2);

  for (iW = 0; (iW < 80) && (stRec.u32ReadyCalls < 2u); iW++)
  {
    run_loop_ms(40u);
  }
  ASSERT_EQ(stRec.u32ReadyCalls, 2u);
  ASSERT_EQ(bf_acp_slot_get(u32S1, &stV1), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32S2, &stV2), DM_OK);
  ASSERT_EQ(stV1.bSharedMux, DM_TRUE);
  ASSERT_EQ(stV2.bSharedMux, DM_TRUE);
  ASSERT_EQ(stV1.u32ProcID, stV2.u32ProcID);
  ASSERT_EQ(stV1.hProc, stV2.hProc);
  ASSERT_TRUE(0 != strcmp(stV1.acNativeSessID, stV2.acNativeSessID));

  /* 2B. 单进程并发发 2 个 Prompt，Mock 乱序交错回包 -> 精准分流，零串流！ */
  stRec.u32Slot1Id = u32S1;
  stRec.u32Slot2Id = u32S2;
  memset(&stPrompt, 0, sizeof(stPrompt));
  stPrompt.u32SlotID = u32S1;
  stPrompt.i64ProjID = 1;
  stPrompt.i64BotID = 101;
  stPrompt.i64ConvID = 1001;
  stPrompt.i64TurnID = 5001;
  stPrompt.pcText = "ALPHA_PAYLOAD";
  ASSERT_EQ(bf_acp_send_prompt(&stPrompt, NULL), DM_OK);

  stPrompt.u32SlotID = u32S2;
  stPrompt.i64BotID = 102;
  stPrompt.i64ConvID = 1002;
  stPrompt.i64TurnID = 5002;
  stPrompt.pcText = "BETA_PAYLOAD";
  ASSERT_EQ(bf_acp_send_prompt(&stPrompt, NULL), DM_OK);

  for (iW = 0; (iW < 80) && (stRec.u32TurnDoneCalls < 2u); iW++)
  {
    run_loop_ms(40u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCalls, 2u);
  ASSERT_EQ(stRec.u32Slot1Chunks, 1u);
  ASSERT_EQ(stRec.u32Slot2Chunks, 1u);
  ASSERT_STR_EQ(stRec.acSlot1Text, "A1:ALPHA_PAYLOAD");
  ASSERT_STR_EQ(stRec.acSlot2Text, "B1:BETA_PAYLOAD");
  ASSERT_EQ(bf_acp_slot_get(u32S1, &stV1), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32S2, &stV2), DM_OK);
  ASSERT_EQ(stV1.u32ActiveTurns, 0u);
  ASSERT_EQ(stV2.u32ActiveTurns, 0u);
  printf("  [PASS] BF-277 Test 2: single-process multi-sessionId interleaved zero-crosstalk mux\n");

  /* 3. 非多路复用厂商（deepseek / gemini）严格退化为每 session 独立进程 */
  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.pcVendor = "deepseek";
  stSpawn.pcPermMode = "default";
  stSpawn.pcEnvFp = "fp_1";
  stSpawn.pcCwd = acDir;
  stSpawn.i64ProjID = 1;
  stSpawn.i64BotID = 201;
  stSpawn.i64ConvID = 2001;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32D1), DM_OK);
  stSpawn.i64BotID = 202;
  stSpawn.i64ConvID = 2002;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32D2), DM_OK);

  stSpawn.pcVendor = "gemini";
  stSpawn.i64BotID = 203;
  stSpawn.i64ConvID = 2003;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32G1), DM_OK);
  stSpawn.i64BotID = 204;
  stSpawn.i64ConvID = 2004;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32G2), DM_OK);

  for (iW = 0; (iW < 80) && (stRec.u32ReadyCalls < 6u); iW++)
  {
    run_loop_ms(40u);
  }
  ASSERT_EQ(bf_acp_slot_get(u32D1, &stV1), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32D2, &stV2), DM_OK);
  ASSERT_EQ(stV1.bSharedMux, DM_FALSE);
  ASSERT_EQ(stV2.bSharedMux, DM_FALSE);
  ASSERT_TRUE(stV1.u32ProcID != stV2.u32ProcID);
  ASSERT_TRUE(stV1.hProc != stV2.hProc);

  ASSERT_EQ(bf_acp_slot_get(u32G1, &stV3), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32G2, &stV4), DM_OK);
  ASSERT_EQ(stV3.bSharedMux, DM_FALSE);
  ASSERT_EQ(stV4.bSharedMux, DM_FALSE);
  ASSERT_TRUE(stV3.u32ProcID != stV4.u32ProcID);
  printf(
      "  [PASS] BF-277 Test 3: non-mux vendors (deepseek/gemini) degrade to isolated processes\n");

  /* 4. 硬边界拆进程（turbo / extra_flags / env_fp）+ 轻 Toast 通知 */
  ASSERT_EQ(bf_acp_slot_get(u32S1, &stV1), DM_OK);
  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.pcVendor = "agy";
  stSpawn.pcPermMode = "turbo";
  stSpawn.pcEnvFp = "fp_1";
  stSpawn.pcCwd = acDir;
  stSpawn.i64ProjID = 1;
  stSpawn.i64BotID = 101;
  stSpawn.i64ConvID = 1003;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32STurbo), DM_OK);
  ASSERT_TRUE(stRec.u32BoundaryNotices >= 1u);

  stSpawn.pcPermMode = "default";
  stSpawn.pcExtraFlags = "--tag agy-extra";
  stSpawn.i64BotID = 103;
  stSpawn.i64ConvID = 1004;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SFlag), DM_OK);

  stSpawn.pcExtraFlags = NULL;
  stSpawn.pcEnvFp = "fp_proxy_2";
  stSpawn.i64BotID = 104;
  stSpawn.i64ConvID = 1005;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SEnv), DM_OK);

  for (iW = 0; (iW < 80) && (stRec.u32ReadyCalls < 9u); iW++)
  {
    run_loop_ms(40u);
  }
  ASSERT_EQ(bf_acp_slot_get(u32STurbo, &stV2), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32SFlag, &stV3), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32SEnv, &stV4), DM_OK);
  ASSERT_TRUE(stV2.u32ProcID != stV1.u32ProcID);
  ASSERT_TRUE(stV3.u32ProcID != stV1.u32ProcID);
  ASSERT_TRUE(stV4.u32ProcID != stV1.u32ProcID);

  /* 5. session/load：codex 省略 sessionId 响应兼容 + expired 降级 session/new 不杀共享进程 */
  {
    uint32 u32BeforeReady = stRec.u32ReadyCalls;
    memset(&stSpawn, 0, sizeof(stSpawn));
    stSpawn.pcVendor = "codex";
    stSpawn.pcPermMode = "default";
    stSpawn.pcEnvFp = "fp_1";
    stSpawn.pcCwd = acDir;
    stSpawn.i64ProjID = 1;
    stSpawn.i64BotID = 301;
    stSpawn.i64ConvID = 3001;
    stSpawn.pcResumeSessID = "codex_persisted_42";
    ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32CodexLoad), DM_OK);

    stSpawn.pcVendor = "agy";
    stSpawn.i64BotID = 105;
    stSpawn.i64ConvID = 1009;
    stSpawn.pcResumeSessID = "expired_old_sess_99";
    ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32AgyExpired), DM_OK);

    for (iW = 0; (iW < 80) && (stRec.u32ReadyCalls < (u32BeforeReady + 2u)); iW++)
    {
      run_loop_ms(40u);
    }
    ASSERT_EQ(bf_acp_slot_get(u32CodexLoad, &stV2), DM_OK);
    ASSERT_EQ(stV2.eState, BF_ACP_ST_READY);
    ASSERT_STR_EQ(stV2.acNativeSessID, "codex_persisted_42");

    ASSERT_EQ(bf_acp_slot_get(u32AgyExpired, &stV3), DM_OK);
    ASSERT_EQ(stV3.eState, BF_ACP_ST_READY);
    ASSERT_EQ(stV3.u32ProcID, stV1.u32ProcID); /* 共享进程健在未重启！ */
    ASSERT_TRUE(NULL != strstr(stV3.acNativeSessID, "agy_sess_"));
    ASSERT_EQ(bf_acp_slot_get(u32S1, &stV4), DM_OK);
    ASSERT_EQ(stV4.eState, BF_ACP_ST_READY); /* 同进程上老槽位毫发无损 */
  }
  printf(
      "  [PASS] BF-277 Test 4 & 5: hard-boundary split + codex session/load + graceful fallback\n");

  /* 环境变更排空发轻 Toast */
  {
    uint32 u32BeforeNotice = stRec.u32BoundaryNotices;
    ASSERT_EQ(bf_acp_pool_on_env_changed("agy", "fp_new_proxy"), DM_OK);
    ASSERT_TRUE(stRec.u32BoundaryNotices > u32BeforeNotice);
    run_loop_ms(120u);
  }

  bf_api_acp_fini();
  run_loop_ms(100u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  run_loop_ms(50u);
  teardown_path_env(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

/* ========================================================================== */
/* Test 6 & 7: 真实 SQLite 崩溃自愈（load + 历史摘要回退）+ 黄金水位平滑交接    */
/* ========================================================================== */

typedef struct wait_bot
{
  int iPending;
  int iRc;
  bf_chat_bot_create_out_st stOut;
} wait_bot_st;

static void on_bot_created(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                           dm_io void *pvUser)
{
  wait_bot_st *pstW = (wait_bot_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct wait_send
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} wait_send_st;

static void on_msg_sent(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                        dm_io void *pvUser)
{
  wait_send_st *pstW = (wait_send_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct wait_msgs
{
  int iPending;
  int iRc;
  uint32 u32Count;
  char acLastBotText[2048];
  bool_t bHasCompaction;
} wait_msgs_st;

static void on_hist_got(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs, dm_in uint32 u32Count,
                        dm_in bool_t bHasMore, dm_io void *pvUser)
{
  wait_msgs_st *pstW = (wait_msgs_st *)pvUser;
  uint32 u32I = 0u;
  (void)bHasMore;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  pstW->acLastBotText[0] = '\0';
  pstW->bHasCompaction = DM_FALSE;
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (0 == strcmp(pastMsgs[u32I].acMsgKind, "compaction"))
    {
      pstW->bHasCompaction = DM_TRUE;
    }
    if ((0 == strcmp(pastMsgs[u32I].acSenderType, "bot")) && (NULL != pastMsgs[u32I].pcBodyText))
    {
      (void)snprintf(pstW->acLastBotText, sizeof(pstW->acLastBotText), "%s",
                     pastMsgs[u32I].pcBodyText);
    }
  }
  pstW->iPending = 0;
}

typedef struct wait_sess
{
  int iPending;
  int iRc;
  bool_t bFound;
  bf_chat_session_ref_st stRef;
} wait_sess_st;

static void on_sess_found(dm_in int iRc, dm_in bool_t bFound,
                          dm_in const bf_chat_session_ref_st *pstSess, dm_io void *pvUser)
{
  wait_sess_st *pstW = (wait_sess_st *)pvUser;
  pstW->iRc = iRc;
  pstW->bFound = bFound;
  if ((DM_TRUE == bFound) && (NULL != pstSess))
  {
    pstW->stRef = *pstSess;
  }
  pstW->iPending = 0;
}

static void wait_flag(const int *piPending)
{
  int iW = 0;
  for (iW = 0; (iW < 120) && (0 != *piPending); iW++)
  {
    run_loop_ms(30u);
  }
}

static int test_crash_recovery_sqlite_and_watermark(const char *pcSelfExe)
{
  char acTmp[192];
  char acDir[256];
  char acDbPath[320];
  char acCrashMarker[320];
  char acAgyFlags[512];
  mux_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stHooks;
  mux_rec_st stRec;
  bf_chat_bot_create_in_st stBIn;
  wait_bot_st stAgyBot, stDshBot;
  bf_chat_msg_send_in_st stMIn;
  wait_send_st stSendW;
  wait_msgs_st stHistW;
  wait_sess_st stSessW;
  char acFirstNativeSess[128];
  int iW = 0;

  mux_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf277_rec_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 10000000ull));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/chat.db", acDir);
  (void)snprintf(acCrashMarker, sizeof(acCrashMarker), "%s/crash_once.flag", acDir);
  (void)snprintf(acAgyFlags, sizeof(acAgyFlags), "--tag agy --echo-prompt --crash-marker %s",
                 acCrashMarker);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  ASSERT_EQ(setup_path_env(&stEnv, acDir, pcSelfExe, acAgyFlags, "--tag claude", "--tag codex",
                           "--tag gemini", "--tag dsh --no-load --echo-prompt"),
            0);

  memset(&stRec, 0, sizeof(stRec));
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_local";
  stChatHooks.pfPushEmit = on_mux_push_emit;
  stChatHooks.pfOnDispatch = bf_acp_on_chat_dispatch;
  stChatHooks.pfListLiveTurns = bf_acp_list_active_turns;
  stChatHooks.pvUser = &stRec;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_mux_ready;
  stHooks.pfOnUpdate = on_mux_update;
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 创建 agy Bot（支持 session/load）与 deepseek Bot（不支持 session/load） */
  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 1;
  stBIn.pcName = "AgyRecoverBot";
  stBIn.pcVendor = "agy";
  stBIn.pcPermMode = "default";
  memset(&stAgyBot, 0, sizeof(stAgyBot));
  stAgyBot.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, on_bot_created, &stAgyBot), DM_OK);
  wait_flag(&stAgyBot.iPending);
  ASSERT_EQ(stAgyBot.iRc, DM_OK);

  stBIn.pcName = "DshFallbackBot";
  stBIn.pcVendor = "deepseek";
  memset(&stDshBot, 0, sizeof(stDshBot));
  stDshBot.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, on_bot_created, &stDshBot), DM_OK);
  wait_flag(&stDshBot.iPending);
  ASSERT_EQ(stDshBot.iRc, DM_OK);

  /* 6A-1. agy 第 1 轮对话：落库 chat_session_ref */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = stAgyBot.stOut.i64DmConvID;
  stMIn.pcBodyText = "First turn establish session";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, on_msg_sent, &stSendW), DM_OK);
  wait_flag(&stSendW.iPending);
  ASSERT_EQ(stSendW.iRc, DM_OK);

  for (iW = 0; (iW < 100) && (stRec.u32TurnDoneCalls < 1u); iW++)
  {
    run_loop_ms(40u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCalls, 1u);
  run_loop_ms(100u);

  memset(&stSessW, 0, sizeof(stSessW));
  stSessW.iPending = 1;
  ASSERT_EQ(bf_chat_session_find(stAgyBot.stOut.i64BotID, stAgyBot.stOut.i64DmConvID, "dev_local",
                                 "agy", on_sess_found, &stSessW),
            DM_OK);
  wait_flag(&stSessW.iPending);
  ASSERT_EQ(stSessW.iRc, DM_OK);
  ASSERT_EQ(stSessW.bFound, DM_TRUE);
  ASSERT_TRUE('\0' != stSessW.stRef.acNativeSessID[0]);
  (void)snprintf(acFirstNativeSess, sizeof(acFirstNativeSess), "%s", stSessW.stRef.acNativeSessID);

  /* 6A-2. 放置崩溃标记 -> 发第 2 轮触发共享进程崩溃 -> 自动拉起并 session/load 恢复原 sessionId！
   */
  ASSERT_EQ(dm_fs_write_atomic(acCrashMarker, "1", 1u, 0600), DM_OK);
  stMIn.pcBodyText = "Second turn after crash";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, on_msg_sent, &stSendW), DM_OK);
  wait_flag(&stSendW.iPending);
  ASSERT_EQ(stSendW.iRc, DM_OK);

  for (iW = 0; (iW < 120) && (stRec.u32TurnDoneCalls < 2u); iW++)
  {
    run_loop_ms(40u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCalls, 2u);
  ASSERT_TRUE(stRec.u32RecoveringNotices >= 1u);
  ASSERT_TRUE(stRec.u32RecoveredNotices >= 1u);
  run_loop_ms(100u);

  /* 验证恢复后的 sessionId 仍是第一次落库的 native_session_id，且回复内容成功落库 */
  memset(&stSessW, 0, sizeof(stSessW));
  stSessW.iPending = 1;
  ASSERT_EQ(bf_chat_session_find(stAgyBot.stOut.i64BotID, stAgyBot.stOut.i64DmConvID, "dev_local",
                                 "agy", on_sess_found, &stSessW),
            DM_OK);
  wait_flag(&stSessW.iPending);
  ASSERT_EQ(stSessW.bFound, DM_TRUE);
  ASSERT_STR_EQ(stSessW.stRef.acNativeSessID, acFirstNativeSess);

  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history(stAgyBot.stOut.i64DmConvID, 0, 20u, on_hist_got, &stHistW), DM_OK);
  wait_flag(&stHistW.iPending);
  ASSERT_TRUE(NULL != strstr(stHistW.acLastBotText, "Second turn after crash"));
  printf("  [PASS] BF-277 Test 6A: shared process crash auto-recovery via session/load\n");

  /* 6B. deepseek 不支持 session/load：首轮落库后，重启进程池（模拟重启），次轮自动注入 SQLite
   * 历史摘要 */
  stMIn.i64ConvID = stDshBot.stOut.i64DmConvID;
  stMIn.pcBodyText = "Remember secret project codename ORION";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, on_msg_sent, &stSendW), DM_OK);
  wait_flag(&stSendW.iPending);
  for (iW = 0; (iW < 100) && (stRec.u32TurnDoneCalls < 3u); iW++)
  {
    run_loop_ms(40u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCalls, 3u);
  run_loop_ms(100u);

  /* 清空进程池模拟重启后再次发消息 */
  bf_api_acp_fini();
  run_loop_ms(80u);
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  stMIn.pcBodyText = "What was the codename?";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, on_msg_sent, &stSendW), DM_OK);
  wait_flag(&stSendW.iPending);
  for (iW = 0; (iW < 100) && (stRec.u32TurnDoneCalls < 4u); iW++)
  {
    run_loop_ms(40u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCalls, 4u);
  run_loop_ms(100u);

  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history(stDshBot.stOut.i64DmConvID, 0, 20u, on_hist_got, &stHistW), DM_OK);
  wait_flag(&stHistW.iPending);
  ASSERT_TRUE(NULL != strstr(stHistW.acLastBotText, "[SESSION_RECOVERY_CONTEXT]"));
  ASSERT_TRUE(NULL != strstr(stHistW.acLastBotText, "ORION"));
  printf("  [PASS] BF-277 Test 6B: non-loadSession vendor auto-rebuilds context from SQLite\n");

  /* 7. 上下文黄金水位治理：警戒去抖 + 临界自动持久化 handoff_summary 与下轮前导 */
  {
    bf_acp_slot_st *pstSlot = &g_stAcpMgr.astSlots[0];
    bf_acp_update_ev_st stEv;
    char acPreamble[BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u];
    size_t uPreLen = 0u;
    const char *pcWarnUsage =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"wm_s\","
        "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":78000,\"size\":100000}}}";
    const char *pcCritUsage =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"wm_s\","
        "\"update\":{\"sessionUpdate\":\"usage_update\",\"used\":91000,\"size\":100000}}}";
    const char *pcDone = "{\"jsonrpc\":\"2.0\",\"id\":901,\"result\":{\"stopReason\":\"end_turn\","
                         "\"usage\":{\"inputTokens\":91000,\"outputTokens\":500}}}";

    memset(pstSlot, 0, sizeof(*pstSlot));
    pstSlot->bUsed = DM_TRUE;
    pstSlot->u32SlotID = 1u;
    pstSlot->eState = BF_ACP_ST_READY;
    pstSlot->hProc = BF_PROC_H_INVALID;
    pstSlot->i64ProjID = 1;
    pstSlot->i64BotID = stAgyBot.stOut.i64BotID;
    pstSlot->i64ConvID = stAgyBot.stOut.i64DmConvID;
    pstSlot->i64ActiveTurnID = 9001;
    pstSlot->u64PromptReqID = 901u;
    pstSlot->u32ActiveTurns = 1u;
    bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
    bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "wm_s");

    ASSERT_EQ(bf_acp_decode_update_line(1u, pcWarnUsage, strlen(pcWarnUsage), &stEv), DM_OK);
    ASSERT_EQ(stRec.u32WatermarkWarnNotices, 1u);
    /* 再次喂同水位：去抖不重复告警 */
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcWarnUsage, strlen(pcWarnUsage), &stEv), DM_OK);
    ASSERT_EQ(stRec.u32WatermarkWarnNotices, 1u);

    /* 达到临界水位 (>=88%) 并在轮末自动持久化 handoff_summary + 标 draining */
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcCritUsage, strlen(pcCritUsage), &stEv), DM_OK);
    ASSERT_EQ(bf_acp_decode_update_line(1u, pcDone, strlen(pcDone), &stEv), DM_OK);
    ASSERT_TRUE(stRec.u32WatermarkHandoffNotices >= 1u);
    run_loop_ms(150u);

    /* 校验 SQLite 已写入 msg_kind='compaction' 且 PostCompact 前导可直接取出注入新会话 */
    memset(&stHistW, 0, sizeof(stHistW));
    stHistW.iPending = 1;
    ASSERT_EQ(bf_chat_msg_history(stAgyBot.stOut.i64DmConvID, 0, 20u, on_hist_got, &stHistW),
              DM_OK);
    wait_flag(&stHistW.iPending);
    ASSERT_EQ(stHistW.bHasCompaction, DM_TRUE);

    ASSERT_EQ(bf_chat_take_postcompact_preamble(stAgyBot.stOut.i64BotID, stAgyBot.stOut.i64DmConvID,
                                                acPreamble, sizeof(acPreamble), &uPreLen),
              DM_OK);
    ASSERT_TRUE(uPreLen > 0u);
    ASSERT_TRUE(NULL != strstr(acPreamble, "handoff_summary"));
    pstSlot->bUsed = DM_FALSE;
  }
  printf("  [PASS] BF-277 Test 7: context golden watermark warn + handoff_summary persist\n");

  bf_api_acp_fini();
  run_loop_ms(100u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  dm_db_close();
  run_loop_ms(80u);
  teardown_path_env(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

typedef struct wait_rc
{
  int iPending;
  int iRc;
} wait_rc_st;

static void on_rc_done(dm_in int iRc, dm_io void *pvUser)
{
  wait_rc_st *pstW = (wait_rc_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static int find_active_acp_proc_info(const char *pcVendor, uint32 *pu32ProcID, int *piPid)
{
  uint32 u32I = 0u;
  uint32 u32BestGen = 0u;
  const bf_acp_proc_st *pstBest = NULL;
  bf_proc_info_st astP[BF_PROC_MAX];
  uint32 u32PCnt = 0u;

  *pu32ProcID = 0u;
  if (NULL != piPid)
  {
    *piPid = 0;
  }
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    const bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    if ((DM_TRUE == pstP->bUsed) && (BF_ACP_ST_READY == pstP->eState) &&
        (0 == strcmp(pstP->acVendor, pcVendor)) && (pstP->u32Gen >= u32BestGen))
    {
      u32BestGen = pstP->u32Gen;
      pstBest = pstP;
    }
  }
  if (NULL == pstBest)
  {
    return -1;
  }
  *pu32ProcID = pstBest->u32ProcID;
  if ((NULL != piPid) && (DM_OK == proc_list(astP, BF_PROC_MAX, &u32PCnt)))
  {
    uint32 u32K = 0u;
    for (u32K = 0u; u32K < u32PCnt; u32K++)
    {
      if (astP[u32K].hProc == pstBest->hProc)
      {
        *piPid = astP[u32K].iPid;
        break;
      }
    }
  }
  return 0;
}

static int send_and_wait_turn(int64 i64ConvID, const char *pcText, mux_rec_st *pstRec,
                              uint32 u32ExpectedDone)
{
  bf_chat_msg_send_in_st stMIn;
  wait_send_st stSendW;
  int iW = 0;

  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64ConvID;
  stMIn.pcBodyText = pcText;
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_send(&stMIn, on_msg_sent, &stSendW), DM_OK);
  wait_flag(&stSendW.iPending);
  ASSERT_EQ(stSendW.iRc, DM_OK);
  for (iW = 0; (iW < 150) && (pstRec->u32TurnDoneCalls < u32ExpectedDone); iW++)
  {
    run_loop_ms(40u);
  }
  ASSERT_EQ(pstRec->u32TurnDoneCalls, u32ExpectedDone);
  run_loop_ms(120u);
  return 0;
}

static int test_bf277_p1_regressions(const char *pcSelfExe)
{
  char acTmp[192];
  char acDir[256];
  char acDbPath[320];
  char acDelayMarker[320];
  char acAgyFlags[512];
  mux_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stHooks;
  bf_acp_pool_cfg_st stCfg;
  mux_rec_st stRec;
  bf_chat_bot_create_in_st stBIn;
  wait_bot_st stBotW;
  wait_msgs_st stHistW;
  wait_rc_st stRcW;
  uint32 u32ProcBefore = 0u;
  uint32 u32ProcAfter = 0u;
  uint32 u32RecBefore = 0u;
  uint32 u32Swept = 0u;
  int iChildPid = 0;

  mux_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf277_p1_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 10000000ull));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/chat.db", acDir);
  (void)snprintf(acDelayMarker, sizeof(acDelayMarker), "%s/delay_eof.flag", acDir);
  (void)snprintf(acAgyFlags, sizeof(acAgyFlags),
                 "--tag agy --echo-prompt --replay-on-load --ignore-term --delay-eof-marker %s",
                 acDelayMarker);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  ASSERT_EQ(setup_path_env(&stEnv, acDir, pcSelfExe, acAgyFlags, "--tag claude", "--tag codex",
                           "--tag gemini", "--tag dsh"),
            0);

  memset(&stRec, 0, sizeof(stRec));
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_local";
  stChatHooks.pfPushEmit = on_mux_push_emit;
  stChatHooks.pfOnDispatch = bf_acp_on_chat_dispatch;
  stChatHooks.pvUser = &stRec;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_mux_ready;
  stHooks.pfOnUpdate = on_mux_update;
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 1;
  stBIn.pcName = "P1RegAgyBot";
  stBIn.pcVendor = "agy";
  stBIn.pcPermMode = "auto";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, on_bot_created, &stBotW), DM_OK);
  wait_flag(&stBotW.iPending);
  ASSERT_EQ(stBotW.iRc, DM_OK);

  /* 8A (R-1): 首轮落库后重启进程池触发 session/load 历史回放，严禁 OLD_HISTORY_LEAK 污染回复 */
  ASSERT_EQ(
      send_and_wait_turn(stBotW.stOut.i64DmConvID, "Secret boundary token ZEPHYR_277", &stRec, 1u),
      0);
  bf_api_acp_fini();
  run_loop_ms(80u);
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);
  ASSERT_EQ(send_and_wait_turn(stBotW.stOut.i64DmConvID, "FRESH_TURN_2", &stRec, 2u), 0);
  ASSERT_EQ(stRec.u32LeakChunks, 0u);
  ASSERT_EQ(stRec.u32WatermarkWarnNotices, 0u);
  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history(stBotW.stOut.i64DmConvID, 0, 20u, on_hist_got, &stHistW), DM_OK);
  wait_flag(&stHistW.iPending);
  ASSERT_TRUE(NULL != strstr(stHistW.acLastBotText, "FRESH_TURN_2"));
  ASSERT_TRUE(NULL == strstr(stHistW.acLastBotText, "OLD_HISTORY_LEAK"));
  printf("  [PASS] BF-277 Test 8A (R-1): session/load history replay dropped cleanly\n");

  /* 8B (R-2): 设短空闲阈值 2s，每 1s 连续发消息跨 3s 不被 svc/proc 强杀，停发后空闲可正常回收 */
  ASSERT_EQ(bf_acp_pool_config_get(&stCfg), DM_OK);
  stCfg.u32IdleCloseSec = 2u;
  ASSERT_EQ(bf_acp_pool_config_set(&stCfg), DM_OK);
  ASSERT_EQ(find_active_acp_proc_info("agy", &u32ProcBefore, NULL), 0);
  u32RecBefore = stRec.u32RecoveringNotices;
  run_loop_ms(1050u);
  ASSERT_EQ(send_and_wait_turn(stBotW.stOut.i64DmConvID, "KEEP_ALIVE_1", &stRec, 3u), 0);
  run_loop_ms(1050u);
  ASSERT_EQ(send_and_wait_turn(stBotW.stOut.i64DmConvID, "KEEP_ALIVE_2", &stRec, 4u), 0);
  run_loop_ms(1050u);
  ASSERT_EQ(send_and_wait_turn(stBotW.stOut.i64DmConvID, "KEEP_ALIVE_3", &stRec, 5u), 0);
  ASSERT_EQ(find_active_acp_proc_info("agy", &u32ProcAfter, NULL), 0);
  ASSERT_EQ(u32ProcAfter, u32ProcBefore);
  ASSERT_EQ(stRec.u32RecoveringNotices, u32RecBefore);
  run_loop_ms(2200u);
  u32Swept = bf_acp_pool_sweep_idle((uint64)bf_now_mono_ms());
  /* BF-575: agy 主共享进程永久常驻不被空闲强杀 */
  ASSERT_EQ(u32Swept, 0u);
  ASSERT_EQ(find_active_acp_proc_info("agy", &u32ProcAfter, NULL), 0);
  ASSERT_EQ(u32ProcAfter, u32ProcBefore);
  run_loop_ms(80u);
  ASSERT_EQ(stRec.u32RecoveringNotices, u32RecBefore);
  printf("  [PASS] BF-277 Test 8B (R-2): primary mux process stays resident across idle sweep\n");

  /* 8C (R-3): 对话中途 auto -> turbo 切权限硬边界，必须触发 SQLite 历史摘要恢复，绝不空白失忆 */
  stCfg.u32IdleCloseSec = BF_ACP_DEFAULT_IDLE_SEC;
  ASSERT_EQ(bf_acp_pool_config_set(&stCfg), DM_OK);
  ASSERT_EQ(send_and_wait_turn(stBotW.stOut.i64DmConvID, "BEFORE_TURBO_SWITCH", &stRec, 6u), 0);
  memset(&stRcW, 0, sizeof(stRcW));
  stRcW.iPending = 1;
  ASSERT_EQ(
      bf_chat_acp_mode_update(stBotW.stOut.i64BotID, "dev_local", "turbo", on_rc_done, &stRcW),
      DM_OK);
  wait_flag(&stRcW.iPending);
  ASSERT_EQ(stRcW.iRc, DM_OK);
  ASSERT_EQ(send_and_wait_turn(stBotW.stOut.i64DmConvID, "AFTER_TURBO_RECALL", &stRec, 7u), 0);
  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history(stBotW.stOut.i64DmConvID, 0, 20u, on_hist_got, &stHistW), DM_OK);
  wait_flag(&stHistW.iPending);
  ASSERT_TRUE(NULL != strstr(stHistW.acLastBotText, "[SESSION_RECOVERY_CONTEXT]"));
  /* BF-1106: 8A's 95% session/load usage legitimately commits a post-turn session_handoff anchor,
   * so bf_chat__db_build_history_summary anchors recovery from that handoff forward. Verify both
   * the handoff anchor and recent post-handoff turns survive the auto->turbo hard-boundary split.
   */
  ASSERT_TRUE(NULL != strstr(stHistW.acLastBotText, "BEFORE_TURBO_SWITCH"));
  ASSERT_TRUE(NULL != strstr(stHistW.acLastBotText, "KEEP_ALIVE_3"));
  printf("  [PASS] BF-277 Test 8C (R-3): mid-conv auto->turbo switch preserves history context\n");

  /* 8D (Dead-pipe): svc/proc 已进入 STOPPING 但 pfExit 尚未到达前立即发消息，首包撞死管道触发
   * 1-shot 自愈（无 [ACP Error]） */
  {
    FILE *pfM = fopen(acDelayMarker, "w");
    ASSERT_TRUE(NULL != pfM);
    fputs("1\n", pfM);
    (void)fclose(pfM);
  }
  ASSERT_EQ(find_active_acp_proc_info("agy", &u32ProcBefore, &iChildPid), 0);
  ASSERT_TRUE(iChildPid > 0);
  u32RecBefore = stRec.u32RecoveringNotices;
  ASSERT_EQ(proc_stop(g_stAcpMgr.astProcs[u32ProcBefore - 1u].hProc), DM_OK);
  ASSERT_EQ(send_and_wait_turn(stBotW.stOut.i64DmConvID, "DEAD_PIPE_RECOVERED", &stRec, 8u), 0);
  ASSERT_TRUE(stRec.u32RecoveringNotices > u32RecBefore);
  ASSERT_TRUE(stRec.u32RecoveredNotices >= 1u);
  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history(stBotW.stOut.i64DmConvID, 0, 20u, on_hist_got, &stHistW), DM_OK);
  wait_flag(&stHistW.iPending);
  ASSERT_TRUE(NULL != strstr(stHistW.acLastBotText, "DEAD_PIPE_RECOVERED"));
  ASSERT_TRUE(NULL == strstr(stHistW.acLastBotText, "[ACP Error]"));
  printf("  [PASS] BF-277 Test 8D: immediate send on dead/stopping pipe self-heals cleanly\n");

  bf_api_acp_fini();
  run_loop_ms(120u);
  bf_biz_chat_fini();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  dm_db_close();
  run_loop_ms(80u);
  teardown_path_env(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

/* ========================================================================== */
/* Test 9: BF-371 专项（受管附件只读放行 + acp_perm 非空非 {} 摘要 +           */
/*         agent.turn.cancel 清僵尸待办 + cancel 落停前发新消息不撞取消竞态）  */
/* ========================================================================== */

typedef struct bf371_cancel_rpc_wait
{
  int iPending;
  int iRc;
} bf371_cancel_rpc_wait_st;

static void on_bf371_cancel_rpc_done(dm_in int iRc, dm_in const char *pcRespJson,
                                     dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf371_cancel_rpc_wait_st *pstW = (bf371_cancel_rpc_wait_st *)pvUser;
  (void)pcRespJson;
  (void)uRespLen;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

typedef struct bf371_db_cnt_job
{
  int iPending;
  int64 i64PendingRows;
} bf371_db_cnt_job_st;

static int bf371_count_pending_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf371_db_cnt_job_st *pstJ = (bf371_db_cnt_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc =
      dm_db_prep(pstDb, "SELECT COUNT(1) FROM sec_gate_pending WHERE status='pending';", &pstStmt);
  if (DM_OK == iRc)
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstJ->i64PendingRows = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  return iRc;
}

static void bf371_count_pending_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf371_db_cnt_job_st *pstJ = (bf371_db_cnt_job_st *)pvUser;
  (void)iRc;
  pstJ->iPending = 0;
}

static void on_bf371_todo_reply(dm_in uint32 u32LinkID, dm_in const char *pcTodoID,
                                dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                                dm_io void *pvUser)
{
  (void)pvUser;
  if (BF_SEC_REPLY_LINK_ACP_PERM == u32LinkID)
  {
    bf_acp_on_todo_reply(pcTodoID, pcAction, pcAnswerJson);
  }
}

static int test_bf371_acp_perm_and_cancel_race(const char *pcSelfExe)
{
  char acTmp[192];
  char acDir[256];
  char acDbPath[320];
  char acAttachDir[512];
  char acAttachFile[640];
  char acPromptBuf[768];
  char acCancelReq[128];
  mux_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stHooks;
  mux_rec_st stRec;
  bf_chat_bot_create_in_st stBIn;
  wait_bot_st stBotW;
  wait_send_st stSendW;
  wait_msgs_st stHistW;
  bf371_cancel_rpc_wait_st stCancelRpc;
  bf371_db_cnt_job_st stDbCnt;
  bf_sec_todo_item_st *pastTodos =
      (bf_sec_todo_item_st *)dm_calloc_tag(8u, sizeof(*pastTodos), DM_MEM_TAG_SCENARIO);
  uint32 u32TodoCnt = 0u;
  int iW = 0;

  ASSERT_TRUE(NULL != pastTodos);

  mux_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf371_perm_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 10000000ull));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/chat.db", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  ASSERT_EQ(setup_path_env(&stEnv, acDir, pcSelfExe, "--tag bf371 --bf371-perm-cancel",
                           "--tag claude", "--tag codex", "--tag gemini", "--tag dsh"),
            0);

  memset(&stRec, 0, sizeof(stRec));
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  stSecHooks.pfTodoReply = on_bf371_todo_reply;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_local";
  stChatHooks.pfPushEmit = on_mux_push_emit;
  stChatHooks.pfOnDispatch = bf_acp_on_chat_dispatch;
  stChatHooks.pvUser = &stRec;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_mux_ready;
  stHooks.pfOnUpdate = on_mux_update;
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 创建默认权限 Bot（bSkipPerms=FALSE） */
  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 1;
  stBIn.pcName = "BF371PermBot";
  stBIn.pcVendor = "agy";
  stBIn.pcPermMode = "default";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, on_bot_created, &stBotW), DM_OK);
  wait_flag(&stBotW.iPending);
  ASSERT_EQ(stBotW.iRc, DM_OK);

  /* 9A. 读取 BotFlow 受管附件目录内的文件 -> 只读安全自动放行，不弹多余审批卡 */
  memset(acAttachDir, 0, sizeof(acAttachDir));
  ASSERT_EQ(bf_biz_tool_get_managed_attach_dir(acAttachDir, sizeof(acAttachDir)), DM_TRUE);
  ASSERT_EQ(dm_fs_mkdir_p(acAttachDir, 0700), DM_OK);
  (void)snprintf(acAttachFile, sizeof(acAttachFile), "%s/att_bf371_sample.txt", acAttachDir);
  {
    FILE *pfA = fopen(acAttachFile, "w");
    ASSERT_TRUE(NULL != pfA);
    fputs("managed attachment payload\n", pfA);
    (void)fclose(pfA);
  }
  (void)snprintf(acPromptBuf, sizeof(acPromptBuf), "READ_MANAGED_ATTACH:%s", acAttachFile);
  ASSERT_EQ(send_and_wait_turn(stBotW.stOut.i64DmConvID, acPromptBuf, &stRec, 1u), 0);
  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history(stBotW.stOut.i64DmConvID, 0, 10u, on_hist_got, &stHistW), DM_OK);
  wait_flag(&stHistW.iPending);
  ASSERT_TRUE(NULL != strstr(stHistW.acLastBotText, "PERM901:selected"));
  ASSERT_EQ(gate_todo_list(1, "pending", pastTodos, 8u, &u32TodoCnt), DM_OK);
  ASSERT_EQ(u32TodoCnt, 0u);
  printf("  [PASS] BF-371 Test 9A: managed attachment read auto-approved cleanly\n");

  /* 9B. 读取受管目录外文件 -> 走 M4 审批且 detail_json 必为可读结构化 JSON（严禁裸 {}） */
  {
    bf_chat_msg_send_in_st stMIn;
    memset(&stMIn, 0, sizeof(stMIn));
    stMIn.i64ConvID = stBotW.stOut.i64DmConvID;
    stMIn.pcBodyText = "PERM_THEN_CANCEL:/etc/hosts";
    memset(&stSendW, 0, sizeof(stSendW));
    stSendW.iPending = 1;
    ASSERT_EQ(bf_chat_msg_send(&stMIn, on_msg_sent, &stSendW), DM_OK);
    wait_flag(&stSendW.iPending);
    ASSERT_EQ(stSendW.iRc, DM_OK);
    ASSERT_TRUE(stSendW.stOut.i64TurnID > 0);
  }
  u32TodoCnt = 0u;
  for (iW = 0; (iW < 80) && (0u == u32TodoCnt); iW++)
  {
    run_loop_ms(30u);
    (void)gate_todo_list(1, "pending", pastTodos, 8u, &u32TodoCnt);
  }
  ASSERT_EQ(u32TodoCnt, 1u);
  ASSERT_TRUE(0 != strcmp(pastTodos[0].acDetailJson, "{}"));
  ASSERT_TRUE(NULL != strstr(pastTodos[0].acTitle, "hosts"));
  {
    int iJErr = DM_OK;
    dm_json_doc_t *pstDoc =
        dm_json_read(pastTodos[0].acDetailJson, strlen(pastTodos[0].acDetailJson), 0u, &iJErr);
    const dm_json_val_t *pstR = NULL;
    const char *pcDetail = NULL;
    const char *pcAction = NULL;
    const char *pcPath = NULL;
    ASSERT_TRUE(NULL != pstDoc);
    pstR = dm_json_doc_root(pstDoc);
    pcDetail = dm_json_str(pstR, "/detail", "");
    pcAction = dm_json_str(pstR, "/action", "");
    pcPath = dm_json_str(pstR, "/path", "");
    ASSERT_TRUE('\0' != pcDetail[0]);
    ASSERT_TRUE(NULL != strstr(pcDetail, "/etc/hosts"));
    ASSERT_STR_EQ(pcAction, "read");
    ASSERT_STR_EQ(pcPath, "/etc/hosts");
    dm_json_doc_free(pstDoc);
  }
  printf("  [PASS] BF-371 Test 9B: acp_perm carries rich non-{} detail_json & human title\n");

  /* 9C. 调 agent.turn.cancel 后立即抢发新消息 -> 0 僵尸 pending 待办 + 绝不炸 being cancelled */
  (void)snprintf(acCancelReq, sizeof(acCancelReq), "{\"turn_id\":%lld,\"bot_id\":%lld}",
                 (long long)stSendW.stOut.i64TurnID, (long long)stBotW.stOut.i64BotID);
  memset(&stCancelRpc, 0, sizeof(stCancelRpc));
  stCancelRpc.iPending = 1;
  ASSERT_EQ(bf_acp_rpc_dispatch(0u, 0u, BF_RPC_AGENT_TURN_CANCEL, acCancelReq, strlen(acCancelReq),
                                on_bf371_cancel_rpc_done, &stCancelRpc, NULL),
            DM_OK);
  wait_flag(&stCancelRpc.iPending);
  ASSERT_EQ(stCancelRpc.iRc, DM_OK);

  /* cancel 刚发完（子进程还在 160ms 落停期），立刻发下一条消息验证不抢发撞 being cancelled */
  ASSERT_EQ(send_and_wait_turn(stBotW.stOut.i64DmConvID, "AFTER_CANCEL_CLEAN", &stRec, 2u), 0);

  /* 断言 1: 内存与 SQLite sec_gate_pending 均 0 条僵尸 pending 待办 */
  ASSERT_EQ(gate_todo_list(1, "pending", pastTodos, 8u, &u32TodoCnt), DM_OK);
  ASSERT_EQ(u32TodoCnt, 0u);
  memset(&stDbCnt, 0, sizeof(stDbCnt));
  stDbCnt.iPending = 1;
  stDbCnt.i64PendingRows = -1;
  ASSERT_EQ(dm_db_submit(bf371_count_pending_db_job, bf371_count_pending_db_done, &stDbCnt), DM_OK);
  wait_flag(&stDbCnt.iPending);
  ASSERT_EQ(stDbCnt.i64PendingRows, 0);

  /* 断言 2: 新消息在 cancel 落停后正常完成，无 being cancelled / [ACP Error] */
  memset(&stHistW, 0, sizeof(stHistW));
  stHistW.iPending = 1;
  ASSERT_EQ(bf_chat_msg_history(stBotW.stOut.i64DmConvID, 0, 20u, on_hist_got, &stHistW), DM_OK);
  wait_flag(&stHistW.iPending);
  ASSERT_TRUE(NULL != strstr(stHistW.acLastBotText, "REPLY[bf371]:"));
  ASSERT_TRUE(NULL != strstr(stHistW.acLastBotText, "AFTER_CANCEL_CLEAN"));
  ASSERT_TRUE(NULL == strstr(stHistW.acLastBotText, "being cancelled"));
  ASSERT_TRUE(NULL == strstr(stHistW.acLastBotText, "[ACP Error]"));
  printf(
      "  [PASS] BF-371 Test 9C: turn.cancel clears pending todos & blocks cancel race cleanly\n");

  /* 9D. BF-371 R-1: Win11 盘符路径 C:\... 与 file:///C:/... 归正为 /，且 UNC \\ 与 .. 仍硬拒 */
  {
    static const struct
    {
      const char *pcPrompt;
      const char *pcExpectPath;
      bool_t bExpectEscape;
    } s_astWinCases[] = {
        {"PERM_THEN_CANCEL:C:\\Work\\demo\\attachments\\shot.png",
         "C:/Work/demo/attachments/shot.png", DM_FALSE},
        {"PERM_THEN_CANCEL:file:///C:/Work/demo/attachments/shot.png",
         "C:/Work/demo/attachments/shot.png", DM_FALSE},
        {"PERM_THEN_CANCEL:\\\\server\\share\\secret.txt", "\\\\server\\share\\secret.txt",
         DM_TRUE},
        {"PERM_THEN_CANCEL:C:\\Work\\demo\\attachments\\..\\secret.txt",
         "C:/Work/demo/attachments/../secret.txt", DM_TRUE},
    };
    size_t uCi = 0u;
    for (uCi = 0u; uCi < ARRAY_SIZE(s_astWinCases); uCi++)
    {
      bf_chat_msg_send_in_st stWIn;
      char acRes[512];
      int iJErr = DM_OK;
      dm_json_doc_t *pstDoc = NULL;
      const char *pcNormPath = NULL;
      memset(&stWIn, 0, sizeof(stWIn));
      stWIn.i64ConvID = stBotW.stOut.i64DmConvID;
      stWIn.pcBodyText = s_astWinCases[uCi].pcPrompt;
      memset(&stSendW, 0, sizeof(stSendW));
      stSendW.iPending = 1;
      ASSERT_EQ(bf_chat_msg_send(&stWIn, on_msg_sent, &stSendW), DM_OK);
      wait_flag(&stSendW.iPending);
      ASSERT_EQ(stSendW.iRc, DM_OK);
      u32TodoCnt = 0u;
      for (iW = 0; (iW < 80) && (0u == u32TodoCnt); iW++)
      {
        run_loop_ms(30u);
        (void)gate_todo_list(1, "pending", pastTodos, 8u, &u32TodoCnt);
      }
      ASSERT_EQ(u32TodoCnt, 1u);
      pstDoc =
          dm_json_read(pastTodos[0].acDetailJson, strlen(pastTodos[0].acDetailJson), 0u, &iJErr);
      ASSERT_TRUE(NULL != pstDoc);
      pcNormPath = dm_json_str(dm_json_doc_root(pstDoc), "/path", "");
      ASSERT_STR_EQ(pcNormPath, s_astWinCases[uCi].pcExpectPath);
      if (DM_TRUE == s_astWinCases[uCi].bExpectEscape)
      {
        ASSERT_EQ(bf_biz_tool_check_workspace_path(acAttachDir, pcNormPath, acRes, sizeof(acRes)),
                  BF_TOOL_E_PATH_ESCAPE);
      }
      else
      {
        ASSERT_TRUE(NULL == strchr(pcNormPath, '\\'));
      }
      dm_json_doc_free(pstDoc);
      (void)snprintf(acCancelReq, sizeof(acCancelReq), "{\"turn_id\":%lld,\"bot_id\":%lld}",
                     (long long)stSendW.stOut.i64TurnID, (long long)stBotW.stOut.i64BotID);
      memset(&stCancelRpc, 0, sizeof(stCancelRpc));
      stCancelRpc.iPending = 1;
      ASSERT_EQ(bf_acp_rpc_dispatch(0u, 0u, BF_RPC_AGENT_TURN_CANCEL, acCancelReq,
                                    strlen(acCancelReq), on_bf371_cancel_rpc_done, &stCancelRpc,
                                    NULL),
                DM_OK);
      wait_flag(&stCancelRpc.iPending);
      ASSERT_EQ(stCancelRpc.iRc, DM_OK);
      run_loop_ms(220u);
    }
    printf("  [PASS] BF-371 Test 9D: Win11 drive path normalized & UNC/.. hard-rejected\n");
  }

  dm_free_tag(pastTodos);
  bf_api_acp_fini();
  run_loop_ms(120u);
  bf_biz_chat_fini();
  bf_biz_tool_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  dm_db_close();
  run_loop_ms(80u);
  teardown_path_env(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

static int test_bf385_thought_dedup_and_timing(void)
{
  bf_api_acp_hooks_st stHooks;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_update_ev_st stEv;
  const char *pcC1 =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"th_s\","
      "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"type\":\"text\","
      "\"text\":\"Timestamps indicate \"}}}}";
  const char *pcC2 =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"th_s\","
      "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"type\":\"text\","
      "\"text\":\"a gap in the log.\"}}}}";
  const char *pcDupFull =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"th_s\","
      "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"type\":\"text\","
      "\"text\":\"Timestamps indicate a gap in the log.\"}}}}";
  const char *pcCumul =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"th_s\","
      "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"type\":\"text\","
      "\"text\":\"Timestamps indicate a gap in the log. Checking next step in detail.\"}}}}";
  const char *pcDupTail =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"th_s\","
      "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"type\":\"text\","
      "\"text\":\"Checking next step in detail.\"}}}}";
  const char *pcReply =
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"th_s\","
      "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\","
      "\"text\":\"All clear.\"}}}}";

  memset(&stHooks, 0, sizeof(stHooks));
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->hProc = BF_PROC_H_INVALID;
  pstSlot->i64ProjID = 1;
  pstSlot->i64BotID = 1;
  pstSlot->i64ConvID = 1;
  pstSlot->i64ActiveTurnID = 385;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "codex");
  bf_acp__telemetry_on_prompt_start(pstSlot);

  /* 1. 正常增量拼接 */
  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcC1, strlen(pcC1), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_THOUGHT_CHUNK);
  ASSERT_STR_EQ(stEv.acText, "Timestamps indicate ");

  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcC2, strlen(pcC2), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_THOUGHT_CHUNK);
  ASSERT_STR_EQ(stEv.acText, "a gap in the log.");

  /* 2. 全段重复重发（如 CLI 发完 delta 又发一次完整 summary）必须被静默拦截 */
  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcDupFull, strlen(pcDupFull), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_UNKNOWN);

  /* 3. 累积全量快照块仅输出净新增后缀 */
  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcCumul, strlen(pcCumul), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_THOUGHT_CHUNK);
  ASSERT_STR_EQ(stEv.acText, " Checking next step in detail.");

  /* 4. 尾部段落重复重发必须被拦截 */
  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcDupTail, strlen(pcDupTail), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_UNKNOWN);

  /* 5. 首片正文到达冻结思考耗时，且缓冲中零重复拼接 */
  memset(&stEv, 0, sizeof(stEv));
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcReply, strlen(pcReply), &stEv), DM_OK);
  ASSERT_EQ(stEv.eKind, BF_ACP_U_TEXT_CHUNK);
  ASSERT_TRUE(NULL != pstSlot->pcThinkingBuf);
  ASSERT_STR_EQ(pstSlot->pcThinkingBuf,
                "Timestamps indicate a gap in the log. Checking next step in detail.");
  ASSERT_TRUE(pstSlot->i64ThinkingMs >= 1);
  ASSERT_EQ(pstSlot->bThinkStopped, DM_TRUE);

  bf_api_acp_fini();
  printf("  [PASS] BF-385 Test 10: thought dedup (exact/cumulative/tail) & thinking_ms freeze\n");
  return 0;
}

static void on_bf400_sec_todo_reply(dm_in uint32 u32LinkID, dm_in const char *pcTodoID,
                                    dm_in const char *pcAction, dm_in const char *pcAnswerJson,
                                    dm_io void *pvUser)
{
  (void)pvUser;
  if (BF_SEC_REPLY_LINK_ACP_PERM == u32LinkID)
  {
    bf_acp_on_todo_reply(pcTodoID, pcAction, pcAnswerJson);
  }
}

static int test_bf400_codex_app_server_protocol_and_approvals(const char *pcSelfExe)
{
  char acTmp[192];
  char acDir[256];
  mux_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stHooks;
  mux_rec_st stRec;
  bf_acp_spawn_req_st stSpawn;
  bf_acp_prompt_req_st stPrompt;
  bf_acp_slot_view_st stV;
  bf_sec_todo_item_st *pastTodos =
      (bf_sec_todo_item_st *)dm_calloc_tag(8u, sizeof(*pastTodos), DM_MEM_TAG_SCENARIO);
  uint32 u32Slot = 0u;
  uint32 u32TodoCnt = 0u;
  int iW = 0;

  ASSERT_TRUE(NULL != pastTodos);

  /* 1. 验证 model/list 解析入库（过滤 hidden、写入 defaultModel 与 reasoningEfforts） */
  {
    const char *pcModelResp =
        "{\"id\":2,\"result\":{\"data\":["
        "{\"id\":\"gpt-5-codex\",\"displayName\":\"GPT-5 Codex\",\"hidden\":false,"
        "\"isDefault\":true,\"defaultReasoningEffort\":\"high\","
        "\"supportedReasoningEfforts\":[{\"reasoningEffort\":\"low\"},"
        "{\"reasoningEffort\":\"medium\"},{\"reasoningEffort\":\"high\"}]},"
        "{\"id\":\"hidden-internal\",\"displayName\":\"Hidden\",\"hidden\":true}]}}";
    dm_json_doc_t *pstDoc = dm_json_read(pcModelResp, strlen(pcModelResp), 0u, NULL);
    bf_cat_runtime_model_st astM[8];
    bf_cat_runtime_thoughts_st stTh;
    char acDef[128];
    uint32 u32MCnt = 0u;
    ASSERT_TRUE(NULL != pstDoc);
    catalog_runtime_models_clear();
    ASSERT_EQ(bf_acp__codex_ingest_model_list(dm_json_doc_root(pstDoc)), DM_TRUE);
    dm_json_doc_free(pstDoc);
    ASSERT_EQ(catalog_runtime_models_get("codex", acDef, sizeof(acDef), astM, 8u, &u32MCnt),
              DM_TRUE);
    ASSERT_STR_EQ(acDef, "gpt-5-codex");
    ASSERT_EQ(u32MCnt, 1u);
    ASSERT_EQ(catalog_runtime_thoughts_get("codex", &stTh), DM_TRUE);
    ASSERT_STR_EQ(stTh.acCurrent, "high");
    ASSERT_EQ(stTh.u32Count, 3u);
    catalog_runtime_models_clear();
  }

  /* 2. 验证完整原生 codex app-server 进程执行流 + 双向命令审批回执 */
  mux_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf400_codex_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 10000000ull));
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  ASSERT_EQ(setup_path_env(&stEnv, acDir, pcSelfExe, "--tag agy", "--tag claude", "--tag codex",
                           "--tag gemini", "--tag dsh"),
            0);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  stSecHooks.pfTodoReply = on_bf400_sec_todo_reply;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_test";
  stChatHooks.pfPushEmit = on_mux_push_emit;
  stChatHooks.pvUser = &stRec;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_mux_ready;
  stHooks.pfOnUpdate = on_mux_update;
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.pcVendor = "codex";
  stSpawn.pcPermMode = "default";
  stSpawn.pcEnvFp = "fp_codex";
  stSpawn.pcCwd = acDir;
  stSpawn.i64ProjID = 7;
  stSpawn.i64BotID = 701;
  stSpawn.i64ConvID = 7001;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32Slot), DM_OK);
  stRec.u32Slot1Id = u32Slot;

  for (iW = 0; (iW < 80) && (stRec.u32ReadyCalls < 1u); iW++)
  {
    run_loop_ms(30u);
  }
  ASSERT_EQ(stRec.u32ReadyCalls, 1u);
  ASSERT_EQ(bf_acp_slot_get(u32Slot, &stV), DM_OK);
  ASSERT_STR_EQ(stV.acNativeSessID, "codex_thread_1");

  /* 2A. 正常 turn/start -> reasoning + text + tokenUsage + turn/completed */
  memset(&stPrompt, 0, sizeof(stPrompt));
  stPrompt.u32SlotID = u32Slot;
  stPrompt.i64ProjID = 7;
  stPrompt.i64BotID = 701;
  stPrompt.i64ConvID = 7001;
  stPrompt.i64TurnID = 8001;
  stPrompt.pcText = "HELLO_CODEX";
  ASSERT_EQ(bf_acp_send_prompt(&stPrompt, NULL), DM_OK);
  for (iW = 0; (iW < 80) && (stRec.u32TurnDoneCalls < 1u); iW++)
  {
    run_loop_ms(30u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCalls, 1u);
  ASSERT_STR_EQ(stRec.acSlot1Text, "CODEX_OK:HELLO_CODEX");

  /* 2B. 双向审批 item/commandExecution/requestApproval -> M4 待办 -> allow_once -> decision=accept
   */
  stPrompt.i64TurnID = 8002;
  stPrompt.pcText = "APPROVE_CMD";
  ASSERT_EQ(bf_acp_send_prompt(&stPrompt, NULL), DM_OK);
  for (iW = 0; iW < 60; iW++)
  {
    run_loop_ms(30u);
    u32TodoCnt = 0u;
    (void)gate_todo_list(7, "pending", pastTodos, 8u, &u32TodoCnt);
    if (u32TodoCnt > 0u)
    {
      break;
    }
  }
  ASSERT_EQ(u32TodoCnt, 1u);
  bf_acp_on_todo_reply(pastTodos[0].acTodoID, "allow_once", "{}");
  dm_free_tag(pastTodos);
  for (iW = 0; (iW < 80) && (stRec.u32TurnDoneCalls < 2u); iW++)
  {
    run_loop_ms(30u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCalls, 2u);
  ASSERT_STR_EQ(stRec.acSlot1Text, "DECISION:accept");

  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_biz_chat_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  teardown_path_env(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] BF-400 Test 11: native codex app-server (model/list, turn/start, approvals)\n");
  return 0;
}

/* ========================================================================== */
/* Test 12: BF-492 槽位级空闲回收 + reopen发session/close + claude/codex 共享 */
/* ========================================================================== */

static bool_t bf492_trace_contains(const char *pcMethod, const char *pcSessID)
{
  bf_acp_trace_item_st astItems[BF_ACP_TRACE_RING_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if (DM_OK != bf_acp_trace_list(0, astItems, BF_ACP_TRACE_RING_MAX, &u32Cnt))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((0 == strcmp(astItems[u32I].acDir, "tx")) &&
        (NULL != strstr(astItems[u32I].acFrame, pcMethod)) &&
        ((NULL == pcSessID) || (NULL != strstr(astItems[u32I].acFrame, pcSessID))))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int test_bf492_slot_idle_reopen_close_and_perms_pool(const char *pcSelfExe)
{
  char acTmp[192], acDir[256], acOldClaudeSid[128], acCodexSid[128];
  mux_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_api_acp_hooks_st stHooks;
  mux_rec_st stRec;
  bf_acp_spawn_req_st stSpawn;
  bf_acp_slot_view_st stV1, stV2, stVC1, stVC2;
  uint32 u32C1 = 0u, u32C2 = 0u, u32X1 = 0u, u32X2 = 0u, u32Reopen = 0u, u32Swept = 0u;
  uint64 u64BaseMs = 0u;
  int iW = 0;

  mux_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf492_pool_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 10000000ull));
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  ASSERT_EQ(setup_path_env(&stEnv, acDir, pcSelfExe, "--tag agy", "--tag claude",
                           "--tag codex --codex-app-server", "--tag gemini", "--tag dsh"),
            0);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_mux_ready;
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 12A. claude default 与 bypassPermissions 共享同 OS 进程，但逻辑槽严格隔离 bSkipPerms */
  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.pcVendor = "claude";
  stSpawn.pcPermMode = "default";
  stSpawn.pcEnvFp = "fp_492";
  stSpawn.pcCwd = acDir;
  stSpawn.i64ProjID = 1;
  stSpawn.i64BotID = 601;
  stSpawn.i64ConvID = 6101;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32C1), DM_OK);

  stSpawn.pcPermMode = "bypassPermissions";
  stSpawn.i64BotID = 602;
  stSpawn.i64ConvID = 6102;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32C2), DM_OK);

  /* 12B. codex default 与 fullAuto 同样共享同 OS 进程 */
  stSpawn.pcVendor = "codex";
  stSpawn.pcPermMode = "default";
  stSpawn.i64BotID = 603;
  stSpawn.i64ConvID = 6103;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32X1), DM_OK);

  stSpawn.pcPermMode = "fullAuto";
  stSpawn.i64BotID = 604;
  stSpawn.i64ConvID = 6104;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32X2), DM_OK);

  for (iW = 0; (iW < 100) && (stRec.u32ReadyCalls < 4u); iW++)
  {
    run_loop_ms(30u);
  }
  ASSERT_EQ(stRec.u32ReadyCalls, 4u);
  ASSERT_EQ(bf_acp_slot_get(u32C1, &stV1), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32C2, &stV2), DM_OK);
  ASSERT_EQ(stV1.u32ProcID, stV2.u32ProcID);
  ASSERT_EQ(stV1.hProc, stV2.hProc);
  ASSERT_EQ(stV1.bSkipPerms, DM_FALSE);
  ASSERT_EQ(stV2.bSkipPerms, DM_TRUE);
  bf_str_copy(acOldClaudeSid, sizeof(acOldClaudeSid), stV1.acNativeSessID);

  ASSERT_EQ(bf_acp_slot_get(u32X1, &stVC1), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32X2, &stVC2), DM_OK);
  ASSERT_EQ(stVC1.u32ProcID, stVC2.u32ProcID);
  ASSERT_EQ(stVC1.bSkipPerms, DM_FALSE);
  ASSERT_EQ(stVC2.bSkipPerms, DM_TRUE);
  bf_str_copy(acCodexSid, sizeof(acCodexSid), stVC1.acNativeSessID);

  /* 12C. BF-622 F-1a: 同 Bot 切会话 100% 复用原热槽；显式换 pcResumeSessID 才重开发 session/close
   */
  stSpawn.pcVendor = "claude";
  stSpawn.pcPermMode = "default";
  stSpawn.i64BotID = 601;
  stSpawn.i64ConvID = 6199;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32Reopen), DM_OK);
  ASSERT_EQ(u32Reopen, u32C1);
  ASSERT_EQ(bf_acp_slot_get(u32C1, &stV1), DM_OK);
  ASSERT_EQ(stV1.eState, BF_ACP_ST_READY);
  ASSERT_EQ(bf492_trace_contains("\"session/close\"", acOldClaudeSid), DM_FALSE);

  stSpawn.i64ConvID = 6101;
  stSpawn.pcResumeSessID = "explicit_switch_sid_6101";
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32Reopen), DM_OK);
  ASSERT_EQ(u32Reopen, u32C1);
  ASSERT_EQ(bf492_trace_contains("\"session/close\"", acOldClaudeSid), DM_TRUE);
  for (iW = 0; (iW < 80) && (stRec.u32ReadyCalls < 5u); iW++)
  {
    run_loop_ms(30u);
  }
  ASSERT_EQ(stRec.u32ReadyCalls, 5u);
  stSpawn.pcResumeSessID = NULL;

  /* 12D. BF-622 F-6: <600s 保持热槽；显式停槽发 thread/unsubscribe；>600s 自动回收空闲槽 */
  u64BaseMs = (uint64)bf_now_mono_ms();
  g_stAcpMgr.astSlots[u32C2 - 1u].u64LastActiveMonoMs = u64BaseMs;
  g_stAcpMgr.astSlots[u32C1 - 1u].u64LastActiveMonoMs = u64BaseMs;
  g_stAcpMgr.astSlots[u32X1 - 1u].u64LastActiveMonoMs = u64BaseMs;
  g_stAcpMgr.astSlots[u32X2 - 1u].u64LastActiveMonoMs = u64BaseMs;
  g_stAcpMgr.astProcs[stV1.u32ProcID - 1u].u64LastActiveMonoMs = u64BaseMs;
  g_stAcpMgr.astProcs[stVC1.u32ProcID - 1u].u64LastActiveMonoMs = u64BaseMs;

  u32Swept = bf_acp_pool_sweep_idle(u64BaseMs + 350000ull);
  ASSERT_EQ(u32Swept, 0u);
  ASSERT_EQ(bf_acp_slot_get(u32C2, &stV2), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32C1, &stV1), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32X1, &stVC1), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32X2, &stVC2), DM_OK);
  ASSERT_EQ(g_stAcpMgr.astProcs[stV1.u32ProcID - 1u].eState, BF_ACP_ST_READY);

  ASSERT_EQ(bf_acp_stop_slot(u32X1), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32X1, &stVC1), DM_NOT_FOUND);
  ASSERT_EQ(bf492_trace_contains("\"thread/unsubscribe\"", acCodexSid), DM_TRUE);
  ASSERT_EQ(bf_acp_slot_get(u32X2, &stVC2), DM_OK);

  /* >600s 自动回收剩余 3 个空闲槽 */
  u32Swept = bf_acp_pool_sweep_idle(u64BaseMs + 650000ull);
  ASSERT_EQ(u32Swept, 3u);
  ASSERT_EQ(bf_acp_slot_get(u32C1, &stV1), DM_NOT_FOUND);
  ASSERT_EQ(bf_acp_slot_get(u32C2, &stV2), DM_NOT_FOUND);
  ASSERT_EQ(bf_acp_slot_get(u32X2, &stVC2), DM_NOT_FOUND);

  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_svc_push_fini();
  bf_svc_proc_fini();
  teardown_path_env(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] BF-492 Test 12: slot idle sweep, reopen session/close, codex unsubscribe & "
         "claude/codex shared perms pool\n");
  return 0;
}

/* ========================================================================== */
/* Test 13: BF-476 按需 15s dm_timer_st presence 保活（空闲 0 定时器、死槽不续租） */
/* ========================================================================== */

static int test_bf476_on_demand_15s_presence_keepalive(void)
{
  bf_api_acp_hooks_st stHooks;
  bf_push_presence_set_st stPSet;
  bf_push_presence_st stCur;

  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.bDispatchToBiz = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 空闲期 0 定时器 */
  ASSERT_TRUE(DM_FALSE == g_stAcpMgr.bPresenceArmed);

  /* 活跃 runner 挂起按需 15s 定时器 */
  memset(&g_astAcpRunners[0], 0, sizeof(g_astAcpRunners[0]));
  g_astAcpRunners[0].bUsed = DM_TRUE;
  g_astAcpRunners[0].i64BotID = 701;
  g_astAcpRunners[0].i64ConvID = 7101;
  g_astAcpRunners[0].i64TurnID = 7001;
  bf_acp__stream_state_on_runner_start(&g_astAcpRunners[0]);
  ASSERT_TRUE(DM_TRUE == g_stAcpMgr.bPresenceArmed);

  memset(&stPSet, 0, sizeof(stPSet));
  stPSet.i64BotID = 701;
  stPSet.eState = BF_BOT_ST_STARTING;
  stPSet.i64ActiveTurnID = 7001;
  stPSet.i64ActiveConvID = 7101;
  ASSERT_EQ(push_presence_set(&stPSet), DM_OK);

  /* 静默期定时续租保持活跃 */
  bf_acp__presence_keepalive_tick();
  memset(&stCur, 0, sizeof(stCur));
  ASSERT_EQ(push_presence_get(701, &stCur), DM_OK);
  ASSERT_EQ(stCur.eState, BF_BOT_ST_STARTING);
  ASSERT_EQ(stCur.i64ActiveTurnID, 7001);

  /* 死进程槽位（BF_ACP_ST_GONE）不续租，交 60s 租约兜底 */
  g_stAcpMgr.astProcs[0].bUsed = DM_TRUE;
  g_stAcpMgr.astProcs[0].u32ProcID = 1u;
  g_stAcpMgr.astProcs[0].u32Gen = 1u;
  g_stAcpMgr.astProcs[0].eState = BF_ACP_ST_GONE;
  g_stAcpMgr.astSlots[0].bUsed = DM_TRUE;
  g_stAcpMgr.astSlots[0].u32SlotID = 1u;
  g_stAcpMgr.astSlots[0].u32ProcID = 1u;
  g_stAcpMgr.astSlots[0].u32ProcGen = 1u;
  g_astAcpRunners[0].u32SlotID = 1u;
  bf_acp__presence_keepalive_tick();
  g_stAcpMgr.astSlots[0].bUsed = DM_FALSE;
  g_stAcpMgr.astProcs[0].bUsed = DM_FALSE;

  /* 轮次结束/清理立即 stop+close 定时器（0 残留） */
  bf_acp__stream_state_on_runner_clear(&g_astAcpRunners[0]);
  ASSERT_TRUE(DM_FALSE == g_stAcpMgr.bPresenceArmed);
  run_loop_ms(30u);

  bf_api_acp_fini();
  run_loop_ms(30u);
  bf_svc_push_fini();
  printf("  [PASS] BF-476 Test 13: on-demand 15s presence keepalive timer arm/tick/stop\n");
  return 0;
}

/* ========================================================================== */
/* Test 14: BF-490 双表水位与空闲边界薄触发钩子                                */
/* ========================================================================== */

typedef struct bf490_hook_rec
{
  uint32 u32SyncCalls;
  uint32 u32YellowCalls;
  uint32 u32TriggerCalls;
  bf_acp_handoff_ev_st stLast;
} bf490_hook_rec_st;

static void on_bf490_handoff_hook(dm_in const bf_acp_handoff_ev_st *pstEv, dm_io void *pvUser)
{
  bf490_hook_rec_st *pstR = (bf490_hook_rec_st *)pvUser;
  if ((NULL == pstEv) || (NULL == pstR))
  {
    return;
  }
  pstR->stLast = *pstEv;
  if (DM_TRUE == pstEv->bTriggerHandoff)
  {
    pstR->u32TriggerCalls++;
  }
  else if (0 == strcmp(pstEv->acReason, "pre_compact_sync"))
  {
    pstR->u32SyncCalls++;
  }
  else if (0 == strcmp(pstEv->acReason, "compact_yellow"))
  {
    pstR->u32YellowCalls++;
  }
}

static int test_bf490_dual_watermark_and_idle_handoff_hook(void)
{
  bf_api_acp_hooks_st stHooks;
  bf490_hook_rec_st stRec;
  bf_acp_slot_st *pstSlot = NULL;
  uint32 u32I = 0u;

  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnHandoffBoundary = on_bf490_handoff_hook;
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64BotID = 801;
  pstSlot->i64ConvID = 8101;
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "sess_490");

  /* 表 A: 72% 仅同步不换班（且去抖） */
  bf_acp__watermark_on_usage(pstSlot, 72000u, 100000u, 72u);
  bf_acp__watermark_on_usage(pstSlot, 74000u, 100000u, 74u);
  ASSERT_EQ(stRec.u32SyncCalls, 1u);
  ASSERT_EQ(stRec.u32TriggerCalls, 0u);
  ASSERT_EQ(pstSlot->u8WatermarkZone, 1u);

  /* 表 B: 1-2 次绿绝不换，3-4 次黄提示，第 5 次红在轮中延后、轮末空闲边界触发 */
  pstSlot->u32ActiveTurns = 1u;
  for (u32I = 0u; u32I < 2u; u32I++)
  {
    bf_acp__watermark_on_compaction_done(pstSlot, 20000u);
  }
  ASSERT_EQ(pstSlot->u32CompactCount, 2u);
  ASSERT_EQ(stRec.u32YellowCalls, 0u);
  ASSERT_EQ(stRec.u32TriggerCalls, 0u);

  bf_acp__watermark_on_compaction_done(pstSlot, 20000u);
  bf_acp__watermark_on_compaction_done(pstSlot, 20000u);
  ASSERT_EQ(pstSlot->u32CompactCount, 4u);
  ASSERT_EQ(stRec.u32YellowCalls, 2u);
  ASSERT_EQ(stRec.u32TriggerCalls, 0u);

  bf_acp__watermark_on_compaction_done(pstSlot, 20000u);
  ASSERT_EQ(pstSlot->u32CompactCount, 5u);
  ASSERT_EQ(pstSlot->u8WatermarkZone, 2u);
  ASSERT_EQ(stRec.u32TriggerCalls, 0u); /* 轮中 G1 锁定不打断 */

  pstSlot->u32ActiveTurns = 0u;
  bf_acp__watermark_on_turn_done(pstSlot, 1000u, 200u);
  ASSERT_EQ(stRec.u32TriggerCalls, 1u);
  ASSERT_STR_EQ(stRec.stLast.acReason, "compact_red");
  ASSERT_EQ(stRec.stLast.u32CompactCount, 5u);

  /* 表 A 兜底爆窗: BF-1106 首轮 >=80% 黄区触发 yellow_idle_boundary（由 biz 判定是否真闲），
   * 连续第 2 轮 >=92% 升级为红区硬触发 context_92_2turns */
  bf_acp__watermark_reset_slot(pstSlot);
  bf_acp__watermark_on_usage(pstSlot, 93000u, 100000u, 93u);
  bf_acp__watermark_on_turn_done(pstSlot, 1000u, 100u);
  ASSERT_EQ(stRec.u32TriggerCalls, 2u);
  ASSERT_EQ(stRec.stLast.u8Zone, 1u);
  ASSERT_STR_EQ(stRec.stLast.acReason, "yellow_idle_boundary");
  bf_acp__watermark_on_turn_done(pstSlot, 1000u, 100u);
  ASSERT_EQ(stRec.u32TriggerCalls, 3u);
  ASSERT_EQ(stRec.stLast.u8Zone, 2u);
  ASSERT_STR_EQ(stRec.stLast.acReason, "context_92_2turns");

  pstSlot->bUsed = DM_FALSE;
  bf_api_acp_fini();
  run_loop_ms(20u);
  printf("  [PASS] BF-490 Test 14: dual-table watermark & idle-boundary handoff hook\n");
  return 0;
}

/* ========================================================================== */
/* Test 15: BF-497 运行期穿插块 blocks[]、block_seq 与 active_stream_snapshot */
/* ========================================================================== */

typedef struct bf497_rec
{
  uint32 u32FinishCalls;
  char acBlocksJson[4096];
} bf497_rec_st;

static int on_bf497_turn_finish(dm_in const bf_acp_turn_finish_req_st *pstReq,
                                dm_in bf_chat_id_cb pfDone, dm_io void *pvDoneUser,
                                dm_io void *pvUser)
{
  bf497_rec_st *pstR = (bf497_rec_st *)pvUser;
  if ((NULL != pstR) && (NULL != pstReq))
  {
    pstR->u32FinishCalls++;
    bf_str_copy(pstR->acBlocksJson, sizeof(pstR->acBlocksJson), pstReq->pcBlocksJson);
  }
  if (NULL != pfDone)
  {
    pfDone(DM_OK, 999, "msg_bf497", pvDoneUser);
  }
  return DM_OK;
}

static int test_bf497_runtime_blocks_and_active_stream_snapshot(void)
{
  bf_api_acp_hooks_st stHooks;
  bf497_rec_st stRec;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_acp_update_ev_st stEv;
  char *pcSnap = NULL;
  size_t uSnapLen = 0u;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;
  const char *apcLines[] = {
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s497\","
      "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"text\":\"Think1 \"}}}}",
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s497\","
      "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"text\":\"part2\"}}}}",
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s497\","
      "\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"tc_1\",\"title\":\"read_file\","
      "\"status\":\"in_progress\",\"detail\":\"a.c\"}}}",
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s497\","
      "\"update\":{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tc_1\","
      "\"status\":\"completed\",\"detail\":\"a.c:1-50\"}}}",
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s497\","
      "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"text\":\"Think2\"}}}}",
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s497\","
      "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"text\":\"Hello \"}}}}",
      "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s497\","
      "\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"text\":\"world!\"}}}}",
  };
  const char *pcDone = "{\"jsonrpc\":\"2.0\",\"id\":4971,\"result\":{\"stopReason\":\"end_turn\"}}";
  uint32 u32I = 0u;

  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfTurnFinish = on_bf497_turn_finish;
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64BotID = 901;
  pstSlot->i64ConvID = 9101;
  pstSlot->i64ActiveTurnID = 9001;
  pstSlot->u64PromptReqID = 4971u;
  pstSlot->u32ActiveTurns = 1u;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "s497");

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u32SlotID = 1u;
  pstRun->i64BotID = 901;
  pstRun->i64ConvID = 9101;
  pstRun->i64TurnID = 9001;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  pstRun->bPromptSent = DM_TRUE;
  bf_acp__stream_state_on_runner_start(pstRun);

  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(apcLines); u32I++)
  {
    ASSERT_EQ(bf_acp_decode_update_line(1u, apcLines[u32I], strlen(apcLines[u32I]), &stEv), DM_OK);
  }
  ASSERT_EQ(pstRun->u32BlockCount, 4u);
  ASSERT_EQ(pstRun->u32LastBlockSeq, 3u);

  /* conv_id > 0 返回单条活跃流对象（含 reply_text / thinking / blocks[] / started_at_ms） */
  ASSERT_EQ(bf_acp_active_stream_snapshot(9101, 0, &pcSnap, &uSnapLen, NULL), DM_OK);
  ASSERT_TRUE((NULL != pcSnap) && (uSnapLen > 0u));
  pstDoc = dm_json_read(pcSnap, uSnapLen, 65536u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(dm_json_int(pstRoot, "/turn_id", 0), 9001);
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/reply_text", ""), "Hello world!");
  ASSERT_TRUE(dm_json_int(pstRoot, "/started_at_ms", 0) > 0);
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/blocks/0/kind", ""), "thinking");
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/blocks/0/text", ""), "Think1 part2");
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/blocks/1/kind", ""), "tool");
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/blocks/1/tool_id", ""), "tc_1");
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/blocks/1/status", ""), "done");
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/blocks/2/kind", ""), "thinking");
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/blocks/2/text", ""), "Think2");
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/blocks/3/kind", ""), "text");
  ASSERT_STR_EQ(dm_json_str(pstRoot, "/blocks/3/text", ""), "Hello world!");
  dm_json_doc_free(pstDoc);
  dm_free_tag(pcSnap);

  /* 未命中会话返 DM_NOT_FOUND；conv_id == 0 返全部活跃流数组 */
  ASSERT_EQ(bf_acp_active_stream_snapshot(99999, 0, &pcSnap, &uSnapLen, NULL), DM_NOT_FOUND);
  ASSERT_EQ(bf_acp_active_stream_snapshot(0, 0, &pcSnap, &uSnapLen, NULL), DM_OK);
  pstDoc = dm_json_read(pcSnap, uSnapLen, 65536u, &iErr);
  ASSERT_TRUE(NULL != pstDoc);
  ASSERT_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/0/conv_id", 0), 9101);
  dm_json_doc_free(pstDoc);
  dm_free_tag(pcSnap);

  /* 回合结束落库传递 blocks_json，随后活跃流清空 */
  ASSERT_EQ(bf_acp_decode_update_line(1u, pcDone, strlen(pcDone), &stEv), DM_OK);
  ASSERT_EQ(stRec.u32FinishCalls, 1u);
  ASSERT_TRUE(NULL != strstr(stRec.acBlocksJson, "\"kind\":\"tool\""));
  ASSERT_TRUE(NULL != strstr(stRec.acBlocksJson, "\"Hello world!\""));
  ASSERT_EQ(bf_acp_active_stream_snapshot(9101, 0, &pcSnap, &uSnapLen, NULL), DM_NOT_FOUND);
  ASSERT_EQ(bf_acp_active_stream_snapshot(0, 0, &pcSnap, &uSnapLen, NULL), DM_OK);
  ASSERT_STR_EQ(pcSnap, "[]");
  dm_free_tag(pcSnap);

  pstSlot->bUsed = DM_FALSE;
  bf_api_acp_fini();
  run_loop_ms(30u);
  bf_svc_push_fini();
  printf("  [PASS] BF-497 Test 15: interleaved blocks[], block_seq & active_stream_snapshot\n");
  return 0;
}

/* ========================================================================== */
/* Test 16: BF-502 取消续发 DM_BUSY 保护、errno 映射、共享槽超时与流心跳     */
/* ========================================================================== */

extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);

typedef struct bf502_push_cap
{
  uint32 u32HeartbeatCnt;
  char acLastHeartbeat[512];
} bf502_push_cap_st;

static int on_bf502_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                              dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf502_push_cap_st *pstC = (bf502_push_cap_st *)pvUser;
  (void)u64ConnID;
  if ((NULL != pstC) && ((uint16)BF_TOPIC_TURN_STREAM == u16TopicID) && (NULL != pvJson) &&
      (u32Len > 0u))
  {
    char acTmp[512];
    size_t uCopy = (u32Len < (sizeof(acTmp) - 1u)) ? (size_t)u32Len : (sizeof(acTmp) - 1u);
    memcpy(acTmp, pvJson, uCopy);
    acTmp[uCopy] = '\0';
    if ((NULL != strstr(acTmp, "\"event\":\"turn_snapshot\"")) &&
        (NULL != strstr(acTmp, "\"reason\":\"heartbeat\"")))
    {
      pstC->u32HeartbeatCnt++;
      bf_str_copy(pstC->acLastHeartbeat, sizeof(pstC->acLastHeartbeat), acTmp);
    }
  }
  return DM_OK;
}

static int test_bf502_cancel_busy_defer_errno_and_stream_heartbeat(const char *pcSelfExe)
{
  char acDir[384];
  mux_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_svc_push_hooks_st stPushHooks;
  bf_api_acp_hooks_st stHooks;
  bf_proc_spawn_opt_st stPSpawn;
  bf_proc_h hSink = BF_PROC_H_INVALID;
  const char *apcArgs[3];
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf502_push_cap_st stPushCap;
  uint32 u32OldGen = 0u;
  const char *pcCancelDone =
      "{\"jsonrpc\":\"2.0\",\"id\":5021,\"result\":{\"stopReason\":\"cancelled\"}}";

  /* 1. 验证 bf_errno_name 覆盖全部核心 DM 错误码，杜绝 UNKNOWN */
  ASSERT_STR_EQ(bf_errno_name(DM_OK), "DM_OK");
  ASSERT_STR_EQ(bf_errno_name(DM_INVALID), "DM_INVALID");
  ASSERT_STR_EQ(bf_errno_name(DM_NOT_FOUND), "DM_NOT_FOUND");
  ASSERT_STR_EQ(bf_errno_name(DM_BUSY), "DM_BUSY");
  ASSERT_STR_EQ(bf_errno_name(DM_TIMEOUT), "DM_TIMEOUT");
  ASSERT_STR_EQ(bf_errno_name(DM_RANGE), "DM_RANGE");
  ASSERT_STR_EQ(bf_errno_name(DM_ALLOC), "DM_ALLOC");
  ASSERT_STR_EQ(bf_errno_name(DM_IO), "DM_IO");
  ASSERT_STR_EQ(bf_errno_name(DM_PERM), "DM_PERM");
  ASSERT_STR_EQ(bf_errno_name(DM_LINK_ERR_STATE), "DM_LINK_ERR_STATE");
  ASSERT_STR_EQ(bf_errno_name(DM_UNSUPPORTED), "DM_UNSUPPORTED");

  ASSERT_EQ(bf_test_db_fixture_make_dir("bf502_mux", acDir, sizeof(acDir)), DM_OK);
  ASSERT_EQ(setup_path_env(&stEnv, acDir, pcSelfExe, "--tag agy", "--tag claude", "--tag codex",
                           "--tag gemini", "--tag dsh"),
            0);
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);

  memset(&stPushCap, 0, sizeof(stPushCap));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = on_bf502_push_send;
  stPushHooks.pvUser = &stPushCap;
  ASSERT_EQ(bf_svc_push_init(&stPushHooks), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add(1u, 0u), DM_OK);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.bDispatchToBiz = DM_FALSE;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  apcArgs[0] = pcSelfExe;
  apcArgs[1] = "--mock-mux-acp";
  apcArgs[2] = NULL;
  memset(&stPSpawn, 0, sizeof(stPSpawn));
  stPSpawn.pcLabel = "bf502_mux_proc";
  stPSpawn.pcProgram = pcSelfExe;
  stPSpawn.ppcArgs = apcArgs;
  stPSpawn.pcCwd = acDir;
  stPSpawn.u8Kind = BF_PROC_OWNED;
  ASSERT_EQ(proc_spawn_managed(&stPSpawn, &hSink), DM_OK);

  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = hSink;
  pstProc->bSharedMux = DM_TRUE;
  pstProc->u32AttachedSlots = 1u;
  pstProc->u32ActiveTurns = 1u;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  g_stAcpMgr.u32NextSlotGen = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->bHandshakeDone = DM_TRUE;
  pstSlot->bSharedMux = DM_TRUE;
  pstSlot->hProc = hSink;
  pstSlot->i64BotID = 502;
  pstSlot->i64ConvID = 5021;
  pstSlot->i64ActiveTurnID = 50200;
  pstSlot->u32ActiveTurns = 1u;
  pstSlot->bCancellingTurn = DM_TRUE;
  pstSlot->u64PromptReqID = 5021u;
  (void)bf_acp__slot_push_prompt_route(pstSlot, 5021u, 5021, 50200, 0, 0);
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "s502");

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 502u;
  pstRun->u32SlotID = 1u;
  pstRun->i64BotID = 502;
  pstRun->i64ConvID = 5021;
  pstRun->i64TurnID = 50201;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  ASSERT_EQ(bf_acp__sb_append_cstr(&pstRun->pcPrompt, &pstRun->uPromptLen, &pstRun->uPromptCap,
                                   "next turn prompt after cancel"),
            DM_OK);
  bf_acp__stream_state_on_runner_start(pstRun);

  /* 2. 槽位 bCancellingTurn=TRUE 时触发续发 -> 遇 DM_BUSY 绝不杀进程，保留待发状态 */
  bf_acp__runner_on_slot_ready(1u);
  ASSERT_EQ(pstProc->eState, BF_ACP_ST_READY);
  ASSERT_EQ(pstProc->bUsed, DM_TRUE);
  ASSERT_EQ(pstSlot->eState, BF_ACP_ST_READY);
  ASSERT_EQ(pstRun->bUsed, DM_TRUE);
  ASSERT_EQ(pstRun->bFinished, DM_FALSE);
  ASSERT_EQ(pstRun->bPromptSent, DM_FALSE);
  ASSERT_EQ(pstRun->bWaitCancelSettle, DM_TRUE);

  /* 3. 旧取消响应到达 -> 自动清理取消态并立即自动续发待发 prompt */
  ASSERT_EQ(bf_acp__proc_decode_line(pstProc, pcCancelDone, strlen(pcCancelDone)), DM_OK);
  ASSERT_EQ(pstSlot->bCancellingTurn, DM_FALSE);
  ASSERT_EQ(pstRun->bWaitCancelSettle, DM_FALSE);
  ASSERT_EQ(pstRun->bPromptSent, DM_TRUE);
  ASSERT_EQ(pstSlot->u32ActiveTurns, 1u);
  ASSERT_EQ(pstSlot->i64ActiveTurnID, 50201);
  ASSERT_EQ(pstProc->eState, BF_ACP_ST_READY);

  /* 4. 15s 保活 tick 同步推送轻量 stream_heartbeat（不改 blocks），死进程不推 */
  stPushCap.u32HeartbeatCnt = 0u;
  bf_acp__presence_keepalive_tick();
  ASSERT_EQ(stPushCap.u32HeartbeatCnt, 1u);
  ASSERT_TRUE(NULL != strstr(stPushCap.acLastHeartbeat, "\"event\":\"turn_snapshot\""));
  ASSERT_TRUE(NULL != strstr(stPushCap.acLastHeartbeat, "\"reason\":\"heartbeat\""));
  ASSERT_TRUE(NULL != strstr(stPushCap.acLastHeartbeat, "\"conv_id\":5021"));
  ASSERT_TRUE(NULL != strstr(stPushCap.acLastHeartbeat, "\"turn_id\":50201"));
  ASSERT_TRUE(NULL != strstr(stPushCap.acLastHeartbeat, "\"phase\":\"thinking\""));
  ASSERT_EQ(pstRun->u32BlockCount, 0u);

  pstProc->eState = BF_ACP_ST_GONE;
  bf_acp__presence_keepalive_tick();
  ASSERT_EQ(stPushCap.u32HeartbeatCnt, 1u);
  pstProc->eState = BF_ACP_ST_READY;

  /* 5. 共享多路复用进程 cancel grace 超时仅摘除卡死单槽，绝不杀健康共享进程，并唤醒等待 runner */
  u32OldGen = pstSlot->u32Gen;
  pstSlot->bCancellingTurn = DM_TRUE;
  pstRun->bPromptSent = DM_FALSE;
  pstRun->bWaitCancelSettle = DM_TRUE;
  bf_acp__slot_on_timer_timeout(pstSlot, 2u);
  ASSERT_EQ(pstProc->eState, BF_ACP_ST_READY);
  ASSERT_EQ(pstProc->bUsed, DM_TRUE);
  ASSERT_TRUE(pstSlot->u32Gen > u32OldGen);
  ASSERT_EQ(pstSlot->bCancellingTurn, DM_FALSE);
  ASSERT_EQ(pstRun->bUsed, DM_TRUE);
  ASSERT_EQ(pstRun->bFinished, DM_FALSE);
  ASSERT_EQ(pstRun->bWaitCancelSettle, DM_FALSE);

  (void)proc_kill(hSink);
  pstProc->bUsed = DM_FALSE;
  pstProc->hProc = BF_PROC_H_INVALID;
  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_svc_push_fini();
  bf_svc_proc_fini();
  run_loop_ms(40u);
  teardown_path_env(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] BF-502 Test 16: cancel DM_BUSY defer, errno names, shared grace timeout & "
         "stream_heartbeat\n");
  return 0;
}

typedef struct bf508_exit_rec
{
  uint32 u32ExitCount;
  uint32 au32ExitedSlots[8];
} bf508_exit_rec_st;

static void on_bf508_slot_exit(dm_in uint32 u32SlotID, dm_in int iExitCode, dm_in int iSig,
                               dm_io void *pvUser)
{
  bf508_exit_rec_st *pstRec = (bf508_exit_rec_st *)pvUser;
  (void)iExitCode;
  (void)iSig;
  if ((NULL != pstRec) && (pstRec->u32ExitCount < 8u))
  {
    pstRec->au32ExitedSlots[pstRec->u32ExitCount] = u32SlotID;
  }
  if (NULL != pstRec)
  {
    pstRec->u32ExitCount++;
  }
}

static int test_bf508_dead_pipe_whitelist_shared_guard_and_zero_zombie(const char *pcSelfExe)
{
  char acDir[320];
  mux_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_api_acp_hooks_st stHooks;
  bf_proc_spawn_opt_st stPSpawn;
  const char *apcArgs[3];
  bf_proc_h hAlive = BF_PROC_H_INVALID;
  bf_acp_proc_st *pstProc = NULL;
  bf_acp_slot_st *pstS1 = NULL;
  bf_acp_slot_st *pstS2 = NULL;
  bf_acp_slot_st *pstS3 = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf508_exit_rec_st stExitRec;
  char acSavedSid[128];
  uint32 u32OldGen = 0u;

  /* 1. 严格死管道错误码白名单：DM_NOT_FOUND/DM_TIMEOUT 等非断连错绝不触发杀进程 */
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(BF_PROC_E_GONE), DM_TRUE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(BF_PROC_E_STOPPING), DM_TRUE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_IO), DM_TRUE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_EOF), DM_TRUE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_EPIPE), DM_TRUE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_ECONNRESET), DM_TRUE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_LINK_ERR_STATE), DM_TRUE);

  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_OK), DM_FALSE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_NOT_FOUND), DM_FALSE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_TIMEOUT), DM_FALSE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_INVALID), DM_FALSE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_ALLOC), DM_FALSE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_RANGE), DM_FALSE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_OVERFLOW), DM_FALSE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_BUSY), DM_FALSE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_PERM), DM_FALSE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_UNSUPPORTED), DM_FALSE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_EAGAIN), DM_FALSE);

  ASSERT_EQ(bf_test_db_fixture_make_dir("bf508_mux", acDir, sizeof(acDir)), DM_OK);
  ASSERT_EQ(setup_path_env(&stEnv, acDir, pcSelfExe, "--tag agy", "--tag claude", "--tag codex",
                           "--tag gemini", "--tag dsh"),
            0);
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);

  memset(&stExitRec, 0, sizeof(stExitRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.pfOnExit = on_bf508_slot_exit;
  stHooks.pvUser = &stExitRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  apcArgs[0] = pcSelfExe;
  apcArgs[1] = "--mock-mux-acp";
  apcArgs[2] = NULL;
  memset(&stPSpawn, 0, sizeof(stPSpawn));
  stPSpawn.pcLabel = "bf508_alive_shared";
  stPSpawn.pcProgram = pcSelfExe;
  stPSpawn.ppcArgs = apcArgs;
  stPSpawn.pcCwd = acDir;
  stPSpawn.u8Kind = BF_PROC_OWNED;
  ASSERT_EQ(proc_spawn_managed(&stPSpawn, &hAlive), DM_OK);

  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = hAlive;
  pstProc->bSharedMux = DM_TRUE;
  pstProc->u32AttachedSlots = 2u;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");

  pstS1 = &g_stAcpMgr.astSlots[0];
  memset(pstS1, 0, sizeof(*pstS1));
  pstS1->bUsed = DM_TRUE;
  pstS1->u32SlotID = 1u;
  pstS1->u32Gen = 1u;
  pstS1->u32ProcID = 1u;
  pstS1->u32ProcGen = 1u;
  pstS1->eState = BF_ACP_ST_READY;
  pstS1->bHandshakeDone = DM_TRUE;
  pstS1->bSharedMux = DM_TRUE;
  pstS1->hProc = hAlive;
  pstS1->i64BotID = 508;
  pstS1->i64ConvID = 5081;
  bf_str_copy(pstS1->acVendor, sizeof(pstS1->acVendor), "agy");
  bf_str_copy(pstS1->acNativeSessID, sizeof(pstS1->acNativeSessID), "s508_1");

  pstS2 = &g_stAcpMgr.astSlots[1];
  memset(pstS2, 0, sizeof(*pstS2));
  pstS2->bUsed = DM_TRUE;
  pstS2->u32SlotID = 2u;
  pstS2->u32Gen = 2u;
  pstS2->u32ProcID = 1u;
  pstS2->u32ProcGen = 1u;
  pstS2->eState = BF_ACP_ST_READY;
  pstS2->bHandshakeDone = DM_TRUE;
  pstS2->bSharedMux = DM_TRUE;
  pstS2->hProc = hAlive;
  pstS2->i64BotID = 508;
  pstS2->i64ConvID = 5082;
  bf_str_copy(pstS2->acVendor, sizeof(pstS2->acVendor), "agy");
  bf_str_copy(pstS2->acNativeSessID, sizeof(pstS2->acNativeSessID), "s508_2");

  /* 2. send_prompt 返回 DM_NOT_FOUND 时直接收口失败，绝不触发死管道恢复或误杀健康进程 */
  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 5081u;
  pstRun->u32SlotID = 99u; /* 不存在的槽位 -> bf_acp_send_prompt 返 DM_NOT_FOUND */
  pstRun->i64BotID = 508;
  pstRun->i64ConvID = 5089;
  pstRun->i64TurnID = 50899;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  ASSERT_EQ(bf_acp__sb_append_cstr(&pstRun->pcPrompt, &pstRun->uPromptLen, &pstRun->uPromptCap,
                                   "missing slot prompt"),
            DM_OK);
  bf_acp__runner_on_slot_ready(99u);
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  ASSERT_EQ(pstProc->bUsed, DM_TRUE);
  ASSERT_EQ(pstProc->eState, BF_ACP_ST_READY);
  ASSERT_EQ(pstS1->bUsed, DM_TRUE);
  ASSERT_EQ(pstS2->bUsed, DM_TRUE);
  ASSERT_EQ(stExitRec.u32ExitCount, 0u);

  /* 3. 共享复用进程仍存活时，dead_pipe_slot 仅安全摘除异常单槽，绝不杀共享进程或兄弟槽 */
  memset(acSavedSid, 0, sizeof(acSavedSid));
  ASSERT_EQ(bf_acp__proc_handle_dead_pipe_slot(1u, acSavedSid, sizeof(acSavedSid)), DM_TRUE);
  ASSERT_STR_EQ(acSavedSid, "s508_1");
  ASSERT_EQ(pstS1->bUsed, DM_FALSE);
  ASSERT_EQ(pstProc->bUsed, DM_TRUE);
  ASSERT_EQ(pstProc->eState, BF_ACP_ST_READY);
  ASSERT_EQ(pstProc->u32AttachedSlots, 1u);
  ASSERT_EQ(pstS2->bUsed, DM_TRUE);
  ASSERT_EQ(pstS2->eState, BF_ACP_ST_READY);
  ASSERT_EQ(stExitRec.u32ExitCount, 0u);

  /* 清理存活共享进程后再构造已退出共享进程的多槽防僵尸场景 */
  (void)proc_kill(hAlive);
  run_loop_ms(80u);
  bf_acp__slot_release_resources_ex(pstS2, DM_TRUE);
  pstProc->bUsed = DM_FALSE;
  pstProc->hProc = BF_PROC_H_INVALID;

  /* 4. 已死共享进程（proc_kill 返非 DM_OK）清理时，同进程全部 3 个槽位全部释放通知零僵尸 */
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 7u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = BF_PROC_H_MAKE(99u, 99u); /* 已退出失效句柄，proc_kill 返 BF_PROC_E_GONE */
  pstProc->bSharedMux = DM_TRUE;
  pstProc->u32AttachedSlots = 3u;
  bf_str_copy(pstProc->acVendor, sizeof(pstProc->acVendor), "agy");
  u32OldGen = pstProc->u32Gen;

  pstS1 = &g_stAcpMgr.astSlots[0];
  pstS2 = &g_stAcpMgr.astSlots[1];
  pstS3 = &g_stAcpMgr.astSlots[2];
  memset(pstS1, 0, sizeof(*pstS1));
  memset(pstS2, 0, sizeof(*pstS2));
  memset(pstS3, 0, sizeof(*pstS3));
  pstS1->bUsed = DM_TRUE;
  pstS1->u32SlotID = 1u;
  pstS1->u32Gen = 11u;
  pstS1->u32ProcID = 1u;
  pstS1->u32ProcGen = 7u;
  pstS1->eState = BF_ACP_ST_READY;
  pstS1->bSharedMux = DM_TRUE;
  pstS1->i64BotID = 508;
  pstS1->i64ConvID = 5081;
  bf_str_copy(pstS1->acNativeSessID, sizeof(pstS1->acNativeSessID), "dead_s1");

  pstS2->bUsed = DM_TRUE;
  pstS2->u32SlotID = 2u;
  pstS2->u32Gen = 12u;
  pstS2->u32ProcID = 1u;
  pstS2->u32ProcGen = 7u;
  pstS2->eState = BF_ACP_ST_READY;
  pstS2->bSharedMux = DM_TRUE;
  pstS2->i64BotID = 508;
  pstS2->i64ConvID = 5082;
  bf_str_copy(pstS2->acNativeSessID, sizeof(pstS2->acNativeSessID), "dead_s2");

  pstS3->bUsed = DM_TRUE;
  pstS3->u32SlotID = 3u;
  pstS3->u32Gen = 13u;
  pstS3->u32ProcID = 1u;
  pstS3->u32ProcGen = 7u;
  pstS3->eState = BF_ACP_ST_READY;
  pstS3->bSharedMux = DM_TRUE;
  pstS3->bCancellingTurn = DM_TRUE;
  pstS3->i64BotID = 508;
  pstS3->i64ConvID = 5083;
  bf_str_copy(pstS3->acNativeSessID, sizeof(pstS3->acNativeSessID), "dead_s3");

  /* 兄弟槽 2 挂一个已耗尽自愈次数的 runner，验证兄弟槽收到崩溃通知并完整收口 */
  pstRun = &g_astAcpRunners[1];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 5082u;
  pstRun->u32SlotID = 2u;
  pstRun->u32SlotGen = pstS2->u32Gen;
  pstRun->i64BotID = 508;
  pstRun->i64ConvID = 5082;
  pstRun->i64TurnID = 50820;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  pstRun->u8RecoveryAttempts = BF_ACP_MAX_CRASH_RECOVERIES;
  bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");

  memset(&stExitRec, 0, sizeof(stExitRec));
  memset(acSavedSid, 0, sizeof(acSavedSid));
  ASSERT_EQ(bf_acp__proc_handle_dead_pipe_slot(1u, acSavedSid, sizeof(acSavedSid)), DM_TRUE);
  ASSERT_STR_EQ(acSavedSid, "dead_s1");
  ASSERT_EQ(pstProc->bUsed, DM_FALSE);
  ASSERT_EQ(pstProc->u32AttachedSlots, 0u);
  ASSERT_EQ(pstProc->u32Gen, u32OldGen + 1u);
  ASSERT_EQ(pstS1->bUsed, DM_FALSE);
  ASSERT_EQ(pstS2->bUsed, DM_FALSE);
  ASSERT_EQ(pstS3->bUsed, DM_FALSE);
  ASSERT_EQ(pstS1->u32ProcID, 0u);
  ASSERT_EQ(pstS2->u32ProcID, 0u);
  ASSERT_EQ(pstS3->u32ProcID, 0u);
  ASSERT_EQ(stExitRec.u32ExitCount, 3u);
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);

  bf_api_acp_fini();
  run_loop_ms(40u);
  bf_svc_push_fini();
  bf_svc_proc_fini();
  run_loop_ms(40u);
  teardown_path_env(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  printf(
      "  [PASS] BF-508 Test 17: dead-pipe whitelist, alive shared guard & zero-zombie cleanup\n");
  return 0;
}

typedef struct bf509_push_cap
{
  uint32 u32ErrorCnt;
  char acLastError[512];
} bf509_push_cap_st;

static int on_bf509_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                              dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf509_push_cap_st *pstC = (bf509_push_cap_st *)pvUser;
  (void)u64ConnID;
  if ((NULL != pstC) && ((uint16)BF_TOPIC_TURN_STREAM == u16TopicID) && (NULL != pvJson) &&
      (u32Len > 0u))
  {
    char acTmp[512];
    size_t uCopy = (u32Len < (sizeof(acTmp) - 1u)) ? (size_t)u32Len : (sizeof(acTmp) - 1u);
    memcpy(acTmp, pvJson, uCopy);
    acTmp[uCopy] = '\0';
    if ((NULL != strstr(acTmp, "\"event\":\"turn_snapshot\"")) &&
        (NULL != strstr(acTmp, "\"reason\":\"terminal\"")) &&
        (NULL != strstr(acTmp, "\"phase\":\"error\"")))
    {
      pstC->u32ErrorCnt++;
      bf_str_copy(pstC->acLastError, sizeof(pstC->acLastError), acTmp);
    }
  }
  return DM_OK;
}

static int
test_bf509_busy_on_idle_no_deadlock_cancel_defer_and_oversized_frame(const char *pcSelfExe)
{
  char acDir[320];
  mux_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_svc_push_hooks_st stPushHooks;
  bf_api_acp_hooks_st stHooks;
  bf_proc_spawn_opt_st stPSpawn;
  const char *apcStallArgs[4];
  const char *apcOkArgs[3];
  bf_proc_h hStalled = BF_PROC_H_INVALID;
  bf_proc_h hHealthy = BF_PROC_H_INVALID;
  bf_acp_proc_st *pstProcStall = NULL;
  bf_acp_proc_st *pstProcOk = NULL;
  bf_acp_slot_st *pstS1 = NULL;
  bf_acp_slot_st *pstS2 = NULL;
  bf_acp_slot_st *pstS3 = NULL;
  bf_acp_slot_st *pstS4 = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf508_exit_rec_st stExitRec;
  bf509_push_cap_st stPushCap;
  char *pcChunk = NULL;
  char *pcHuge = NULL;
  size_t uHugeLen = (16u * 1024u * 1024u) + 4096u;
  uint32 u32Fill = 0u;
  bool_t bQueueFull = DM_FALSE;
  bf_acp_prompt_req_st stSteerReq;
  const char *pcCancelDone =
      "{\"jsonrpc\":\"2.0\",\"id\":5091,\"result\":{\"stopReason\":\"cancelled\"}}";

  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_BUSY), DM_FALSE);
  ASSERT_EQ(bf_acp__is_dead_pipe_rc(DM_RANGE), DM_FALSE);

  ASSERT_EQ(bf_test_db_fixture_make_dir("bf509_mux", acDir, sizeof(acDir)), DM_OK);
  ASSERT_EQ(setup_path_env(&stEnv, acDir, pcSelfExe, "--tag agy", "--tag claude", "--tag codex",
                           "--tag gemini", "--tag dsh"),
            0);
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);

  memset(&stPushCap, 0, sizeof(stPushCap));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = on_bf509_push_send;
  stPushHooks.pvUser = &stPushCap;
  ASSERT_EQ(bf_svc_push_init(&stPushHooks), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add(1u, 0u), DM_OK);

  memset(&stExitRec, 0, sizeof(stExitRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.pfOnExit = on_bf508_slot_exit;
  stHooks.pvUser = &stExitRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 启动不读 stdin 的子进程以确定性构造底层 TX 队列背压 DM_BUSY */
  apcStallArgs[0] = pcSelfExe;
  apcStallArgs[1] = "--mock-mux-acp";
  apcStallArgs[2] = "--stall-stdin";
  apcStallArgs[3] = NULL;
  memset(&stPSpawn, 0, sizeof(stPSpawn));
  stPSpawn.pcLabel = "bf509_stalled_shared";
  stPSpawn.pcProgram = pcSelfExe;
  stPSpawn.ppcArgs = apcStallArgs;
  stPSpawn.pcCwd = acDir;
  stPSpawn.u8Kind = BF_PROC_OWNED;
  ASSERT_EQ(proc_spawn_managed(&stPSpawn, &hStalled), DM_OK);

  pcChunk = (char *)dm_malloc_tag(65536u, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pcChunk);
  memset(pcChunk, 'X', 65535u);
  pcChunk[65535u] = '\n';
  for (u32Fill = 0u; u32Fill < 512u; u32Fill++)
  {
    int iW = proc_write(hStalled, pcChunk, 65536u);
    if (DM_BUSY == iW)
    {
      bQueueFull = DM_TRUE;
      break;
    }
    ASSERT_EQ(iW, DM_OK);
  }
  dm_free_tag(pcChunk);
  pcChunk = NULL;
  ASSERT_EQ(bQueueFull, DM_TRUE);

  pstProcStall = &g_stAcpMgr.astProcs[0];
  memset(pstProcStall, 0, sizeof(*pstProcStall));
  pstProcStall->bUsed = DM_TRUE;
  pstProcStall->u32ProcID = 1u;
  pstProcStall->u32Gen = 1u;
  pstProcStall->eState = BF_ACP_ST_READY;
  pstProcStall->hProc = hStalled;
  pstProcStall->bSharedMux = DM_TRUE;
  pstProcStall->u32AttachedSlots = 2u;
  bf_str_copy(pstProcStall->acVendor, sizeof(pstProcStall->acVendor), "agy");

  pstS1 = &g_stAcpMgr.astSlots[0];
  memset(pstS1, 0, sizeof(*pstS1));
  pstS1->bUsed = DM_TRUE;
  pstS1->u32SlotID = 1u;
  pstS1->u32Gen = 1u;
  pstS1->u32ProcID = 1u;
  pstS1->u32ProcGen = 1u;
  pstS1->eState = BF_ACP_ST_READY;
  pstS1->bHandshakeDone = DM_TRUE;
  pstS1->bSharedMux = DM_TRUE;
  pstS1->hProc = hStalled;
  pstS1->i64BotID = 509;
  pstS1->i64ConvID = 5091;
  pstS1->stCaps.bCapSteer = DM_TRUE;
  bf_str_copy(pstS1->acVendor, sizeof(pstS1->acVendor), "agy");
  bf_str_copy(pstS1->acNativeSessID, sizeof(pstS1->acNativeSessID), "s509_1");

  pstS2 = &g_stAcpMgr.astSlots[1];
  memset(pstS2, 0, sizeof(*pstS2));
  pstS2->bUsed = DM_TRUE;
  pstS2->u32SlotID = 2u;
  pstS2->u32Gen = 2u;
  pstS2->u32ProcID = 1u;
  pstS2->u32ProcGen = 1u;
  pstS2->eState = BF_ACP_ST_READY;
  pstS2->bHandshakeDone = DM_TRUE;
  pstS2->bSharedMux = DM_TRUE;
  pstS2->hProc = hStalled;
  pstS2->i64BotID = 509;
  pstS2->i64ConvID = 5092;
  bf_str_copy(pstS2->acVendor, sizeof(pstS2->acVendor), "agy");
  bf_str_copy(pstS2->acNativeSessID, sizeof(pstS2->acNativeSessID), "s509_2");

  /* 1a. 轮中插队 bf_acp_send_steer 遇背压 DM_BUSY 时完整回滚活跃计数与 ReqID（agy 原生并发插队） */
  pstS1->u32ActiveTurns = 1u;
  pstProcStall->u32ActiveTurns = 1u;
  pstS1->u64PromptReqID = 5090u;
  (void)bf_acp__slot_push_prompt_route(pstS1, 5090u, 5091, 50910, 0, 0);
  memset(&stSteerReq, 0, sizeof(stSteerReq));
  stSteerReq.u32SlotID = 1u;
  stSteerReq.i64ConvID = 5091;
  stSteerReq.i64BotID = 509;
  stSteerReq.i64TurnID = 50910;
  stSteerReq.pcText = "bf509 steer under backpressure";
  ASSERT_EQ(bf_acp_send_steer(&stSteerReq, NULL), DM_BUSY);
  ASSERT_EQ(pstS1->u32ActiveTurns, 1u);
  ASSERT_EQ(pstProcStall->u32ActiveTurns, 1u);
  ASSERT_EQ(pstS1->u32PromptRouteCount, 1u);
  pstS1->u32ActiveTurns = 0u;
  pstProcStall->u32ActiveTurns = 0u;
  bf_acp__slot_clear_prompt_reqs(pstS1);

  /* 1b. READY + active=0 + cancelling=0 遇 DM_BUSY 绝不 busy-defer 死锁：立即报错结束且不杀进程 */
  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 5091u;
  pstRun->u32SlotID = 1u;
  pstRun->i64BotID = 509;
  pstRun->i64ConvID = 5091;
  pstRun->i64TurnID = 50911;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  ASSERT_EQ(bf_acp__sb_append_cstr(&pstRun->pcPrompt, &pstRun->uPromptLen, &pstRun->uPromptCap,
                                   "bf509 busy-on-idle probe"),
            DM_OK);
  bf_acp__runner_on_slot_ready(1u);
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  ASSERT_EQ(stPushCap.u32ErrorCnt, 1u);
  ASSERT_TRUE(NULL != strstr(stPushCap.acLastError, "DM_BUSY"));
  ASSERT_EQ(pstProcStall->bUsed, DM_TRUE);
  ASSERT_EQ(pstProcStall->eState, BF_ACP_ST_READY);
  ASSERT_EQ(pstS1->bUsed, DM_TRUE);
  ASSERT_EQ(pstS2->bUsed, DM_TRUE);
  ASSERT_EQ(stExitRec.u32ExitCount, 0u);

  /* 2. cancelling=1 时遇 DM_BUSY 仍正常 busy-defer，取消落停后自动续发成功 */
  apcOkArgs[0] = pcSelfExe;
  apcOkArgs[1] = "--mock-mux-acp";
  apcOkArgs[2] = NULL;
  memset(&stPSpawn, 0, sizeof(stPSpawn));
  stPSpawn.pcLabel = "bf509_healthy_shared";
  stPSpawn.pcProgram = pcSelfExe;
  stPSpawn.ppcArgs = apcOkArgs;
  stPSpawn.pcCwd = acDir;
  stPSpawn.u8Kind = BF_PROC_OWNED;
  ASSERT_EQ(proc_spawn_managed(&stPSpawn, &hHealthy), DM_OK);

  pstProcOk = &g_stAcpMgr.astProcs[1];
  memset(pstProcOk, 0, sizeof(*pstProcOk));
  pstProcOk->bUsed = DM_TRUE;
  pstProcOk->u32ProcID = 2u;
  pstProcOk->u32Gen = 1u;
  pstProcOk->eState = BF_ACP_ST_READY;
  pstProcOk->hProc = hHealthy;
  pstProcOk->bSharedMux = DM_TRUE;
  pstProcOk->u32AttachedSlots = 2u;
  pstProcOk->u32ActiveTurns = 1u;
  bf_str_copy(pstProcOk->acVendor, sizeof(pstProcOk->acVendor), "agy");

  pstS3 = &g_stAcpMgr.astSlots[2];
  memset(pstS3, 0, sizeof(*pstS3));
  pstS3->bUsed = DM_TRUE;
  pstS3->u32SlotID = 3u;
  pstS3->u32Gen = 3u;
  pstS3->u32ProcID = 2u;
  pstS3->u32ProcGen = 1u;
  pstS3->eState = BF_ACP_ST_READY;
  pstS3->bHandshakeDone = DM_TRUE;
  pstS3->bSharedMux = DM_TRUE;
  pstS3->hProc = hHealthy;
  pstS3->i64BotID = 509;
  pstS3->i64ConvID = 5093;
  pstS3->i64ActiveTurnID = 50930;
  pstS3->u32ActiveTurns = 1u;
  pstS3->bCancellingTurn = DM_TRUE;
  pstS3->u64PromptReqID = 5091u;
  (void)bf_acp__slot_push_prompt_route(pstS3, 5091u, 5093, 50930, 0, 0);
  bf_str_copy(pstS3->acVendor, sizeof(pstS3->acVendor), "agy");
  bf_str_copy(pstS3->acNativeSessID, sizeof(pstS3->acNativeSessID), "s509_3");

  pstS4 = &g_stAcpMgr.astSlots[3];
  memset(pstS4, 0, sizeof(*pstS4));
  pstS4->bUsed = DM_TRUE;
  pstS4->u32SlotID = 4u;
  pstS4->u32Gen = 4u;
  pstS4->u32ProcID = 2u;
  pstS4->u32ProcGen = 1u;
  pstS4->eState = BF_ACP_ST_READY;
  pstS4->bHandshakeDone = DM_TRUE;
  pstS4->bSharedMux = DM_TRUE;
  pstS4->hProc = hHealthy;
  pstS4->i64BotID = 509;
  pstS4->i64ConvID = 5094;
  bf_str_copy(pstS4->acVendor, sizeof(pstS4->acVendor), "agy");
  bf_str_copy(pstS4->acNativeSessID, sizeof(pstS4->acNativeSessID), "s509_4");

  pstRun = &g_astAcpRunners[1];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 5092u;
  pstRun->u32SlotID = 3u;
  pstRun->i64BotID = 509;
  pstRun->i64ConvID = 5093;
  pstRun->i64TurnID = 50931;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  ASSERT_EQ(bf_acp__sb_append_cstr(&pstRun->pcPrompt, &pstRun->uPromptLen, &pstRun->uPromptCap,
                                   "bf509 cancel defer resend"),
            DM_OK);
  bf_acp__runner_on_slot_ready(3u);
  ASSERT_EQ(pstRun->bUsed, DM_TRUE);
  ASSERT_EQ(pstRun->bFinished, DM_FALSE);
  ASSERT_EQ(pstRun->bPromptSent, DM_FALSE);
  ASSERT_EQ(pstRun->bWaitCancelSettle, DM_TRUE);

  ASSERT_EQ(bf_acp__proc_decode_line(pstProcOk, pcCancelDone, strlen(pcCancelDone)), DM_OK);
  ASSERT_EQ(pstS3->bCancellingTurn, DM_FALSE);
  ASSERT_EQ(pstRun->bWaitCancelSettle, DM_FALSE);
  ASSERT_EQ(pstRun->bPromptSent, DM_TRUE);
  ASSERT_EQ(pstS3->u32ActiveTurns, 1u);
  ASSERT_EQ(pstS3->i64ActiveTurnID, 50931);

  /* 收口上一轮，使槽位 3 回归 READY + idle 后测试 >16 MiB 超限帧（DM_RANGE / 背压） */
  bf_acp__runner_on_turn_done(pstS3, NULL, DM_FALSE, NULL);
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  pstS3->u32ActiveTurns = 0u;
  pstProcOk->u32ActiveTurns = 0u;
  bf_acp__slot_clear_prompt_reqs(pstS3);

  /* 3. >16 MiB 超限帧在 READY + idle 下直接报错收口，绝不挂起且绝不误杀健康共享进程/兄弟槽 */
  pcHuge = (char *)dm_malloc_tag(uHugeLen + 1u, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pcHuge);
  memset(pcHuge, 'A', uHugeLen);
  pcHuge[uHugeLen] = '\0';

  pstRun = &g_astAcpRunners[2];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u64RunSeq = 5093u;
  pstRun->u32SlotID = 3u;
  pstRun->i64BotID = 509;
  pstRun->i64ConvID = 5093;
  pstRun->i64TurnID = 50932;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  bf_str_copy(pstRun->acVendor, sizeof(pstRun->acVendor), "agy");
  pstRun->pcPrompt = pcHuge;
  pstRun->uPromptLen = uHugeLen;
  pstRun->uPromptCap = uHugeLen + 1u;
  pcHuge = NULL;

  stPushCap.u32ErrorCnt = 0u;
  stPushCap.acLastError[0] = '\0';
  bf_acp__runner_on_slot_ready(3u);
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  ASSERT_EQ(stPushCap.u32ErrorCnt, 1u);
  ASSERT_TRUE((NULL != strstr(stPushCap.acLastError, "DM_RANGE")) ||
              (NULL != strstr(stPushCap.acLastError, "DM_BUSY")));
  ASSERT_EQ(pstProcOk->bUsed, DM_TRUE);
  ASSERT_EQ(pstProcOk->eState, BF_ACP_ST_READY);
  ASSERT_EQ(pstS3->bUsed, DM_TRUE);
  ASSERT_EQ(pstS4->bUsed, DM_TRUE);
  ASSERT_EQ(stExitRec.u32ExitCount, 0u);

  (void)proc_kill(hStalled);
  (void)proc_kill(hHealthy);
  pstProcStall->bUsed = DM_FALSE;
  pstProcStall->hProc = BF_PROC_H_INVALID;
  pstProcOk->bUsed = DM_FALSE;
  pstProcOk->hProc = BF_PROC_H_INVALID;
  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_svc_push_fini();
  bf_svc_proc_fini();
  run_loop_ms(40u);
  teardown_path_env(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] BF-509 Test 18: busy-on-idle fast-fail, cancel defer resend & oversized frame "
         "guard\n");
  return 0;
}

typedef struct w1b_mux_peek_wait
{
  int iPending;
  int iRc;
  bool_t bPending;
  char acBuf[BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u];
} w1b_mux_peek_wait_st;

static void w1b_mux_on_peek(dm_in int iRc, dm_in bool_t bPending, dm_in const char *pcPre,
                            dm_in size_t uLen, dm_io void *pvUser)
{
  w1b_mux_peek_wait_st *pstW = (w1b_mux_peek_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->bPending = bPending;
  if ((NULL != pcPre) && (uLen > 0u))
  {
    size_t uCp = (uLen < sizeof(pstW->acBuf) - 1u) ? uLen : (sizeof(pstW->acBuf) - 1u);
    memcpy(pstW->acBuf, pcPre, uCp);
    pstW->acBuf[uCp] = '\0';
  }
  else
  {
    pstW->acBuf[0] = '\0';
  }
  pstW->iPending = 0;
}

static int test_w1b_bf533_silent_retire_and_timeout(void)
{
  char acDir[256];
  char acDbPath[320];
  bf_svc_proc_opt_st stProcOpt;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stAcpHooks;
  bf_chat_bot_create_in_st stBIn;
  wait_bot_st stBotW;
  w1b_mux_peek_wait_st stPeekW;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_proc_st *pstProc = NULL;

  printf("[TEST] W1-B (BF-533 S-17): Mode B silent retire success + timeout Mode C fallback\n");
  ASSERT_EQ(bf_test_db_fixture_make_dir("w1b_retire", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_local";
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);
  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.bDispatchToBiz = DM_TRUE;
  ASSERT_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = 1;
  stBIn.pcName = "RetireBot";
  stBIn.pcVendor = "agy";
  stBIn.pcPermMode = "default";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ(bf_chat_bot_create(&stBIn, on_bot_created, &stBotW), DM_OK);
  wait_flag(&stBotW.iPending);
  ASSERT_EQ(stBotW.iRc, DM_OK);

  /* 准备逻辑槽与占位进程 */
  pstProc = &g_stAcpMgr.astProcs[0];
  memset(pstProc, 0, sizeof(*pstProc));
  pstProc->bUsed = DM_TRUE;
  pstProc->u32ProcID = 1u;
  pstProc->u32Gen = 1u;
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->hProc = BF_PROC_H_INVALID;

  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->u32Gen = 1u;
  pstSlot->u32ProcID = 1u;
  pstSlot->u32ProcGen = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->hProc = BF_PROC_H_INVALID;
  pstSlot->i64ProjID = 1;
  pstSlot->i64BotID = stBotW.stOut.i64BotID;
  pstSlot->i64ConvID = stBotW.stOut.i64DmConvID;
  pstSlot->u32CompactCount = 5u;
  pstSlot->u8WatermarkZone = 2u;
  bf_str_copy(pstSlot->acVendor, sizeof(pstSlot->acVendor), "agy");
  bf_str_copy(pstSlot->acNativeSessID, sizeof(pstSlot->acNativeSessID), "sess_retire_old");

  /* 分支 1：Mode B 静默退场收到有效文本 -> 落库 passive_retire 摘要 */
  bf_chat__handoff_on_turn_finished(pstSlot->i64BotID, pstSlot->i64ConvID, 1000ULL, 100000ULL);
  bf_chat__handoff_on_turn_finished(pstSlot->i64BotID, pstSlot->i64ConvID, 1000ULL, 100000ULL);
  pstSlot->bSilentRetireTurn = DM_TRUE;
  bf_str_copy(pstSlot->acRetireReason, sizeof(pstSlot->acRetireReason), "compact_red");
  bf_acp__runner_on_text_chunk(pstSlot, "ModeB_Retire_Brief_W1B_OK");
  bf_acp__runner_on_turn_done(pstSlot, NULL, DM_FALSE, NULL);
  run_loop_ms(120u);

  memset(&stPeekW, 0, sizeof(stPeekW));
  stPeekW.iPending = 1;
  ASSERT_EQ(bf_chat_handoff_peek_persisted(pstSlot->i64BotID, pstSlot->i64ConvID, w1b_mux_on_peek,
                                           &stPeekW),
            DM_OK);
  wait_flag(&stPeekW.iPending);
  ASSERT_EQ(stPeekW.iRc, DM_OK);
  ASSERT_EQ(stPeekW.bPending, DM_TRUE);
  ASSERT_TRUE(NULL != strstr(stPeekW.acBuf, "ModeB_Retire_Brief_W1B_OK"));

  /* 分支 2：被动红区无有效进程直降 Mode C kernel_fallback（清前一条并验证兜底落库） */
  ASSERT_EQ(bf_chat_handoff_mark_injected(pstSlot->i64BotID, pstSlot->i64ConvID, NULL, NULL),
            DM_OK);
  run_loop_ms(60u);
  bf_chat__handoff_reset_state();
  bf_chat__handoff_on_turn_finished(pstSlot->i64BotID, pstSlot->i64ConvID, 1000ULL, 100000ULL);
  bf_chat__handoff_on_turn_finished(pstSlot->i64BotID, pstSlot->i64ConvID, 1000ULL, 100000ULL);
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->u32CompactCount = 5u;
  pstSlot->u8WatermarkZone = 2u;
  ASSERT_EQ(bf_acp_handoff_try_retire_or_fallback(pstSlot, "compact_red", 80u), DM_TRUE);
  run_loop_ms(150u);

  memset(&stPeekW, 0, sizeof(stPeekW));
  stPeekW.iPending = 1;
  ASSERT_EQ(bf_chat_handoff_peek_persisted(pstSlot->i64BotID, pstSlot->i64ConvID, w1b_mux_on_peek,
                                           &stPeekW),
            DM_OK);
  wait_flag(&stPeekW.iPending);
  ASSERT_EQ(stPeekW.iRc, DM_OK);
  ASSERT_EQ(stPeekW.bPending, DM_TRUE);
  ASSERT_TRUE(NULL != strstr(stPeekW.acBuf, "[SESSION_HANDOFF mode="));
  ASSERT_TRUE(NULL != strstr(stPeekW.acBuf, "## Session Handoff"));

  pstSlot->bUsed = DM_FALSE;
  pstProc->bUsed = DM_FALSE;
  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_biz_chat_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  bf_svc_proc_fini();
  dm_db_close();
  run_loop_ms(80u);
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] test_w1b_bf533_silent_retire_and_timeout\n");
  return 0;
}

static int test_w1_qa_compact_reset_and_silent_settle(void)
{
  bf_api_acp_hooks_st stHooks;
  bf497_rec_st stRec;
  bf_acp_slot_st *pstSlot = NULL;
  bf_acp_turn_runner_st *pstRun = NULL;
  bf_push_presence_st stPres;

  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stRec, 0, sizeof(stRec));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfTurnFinish = on_bf497_turn_finish;
  stHooks.bDispatchToBiz = DM_TRUE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* Case 1: /compact 进行中紧接 /clear (reset_conv_context after=0) -> 取消 runner 且回 IDLE */
  pstSlot = &g_stAcpMgr.astSlots[0];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 1u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64BotID = 951;
  pstSlot->i64ConvID = 9501;
  pstSlot->i64ActiveTurnID = 95001;
  pstSlot->u32ActiveTurns = 1u;

  pstRun = &g_astAcpRunners[0];
  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u32SlotID = 1u;
  pstRun->i64BotID = 951;
  pstRun->i64ConvID = 9501;
  pstRun->i64TurnID = 95001;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  pstRun->bPromptSent = DM_TRUE;
  ASSERT_EQ(bf_acp__sb_append_cstr(&pstRun->pcPrompt, &pstRun->uPromptLen, &pstRun->uPromptCap,
                                   "/compact"),
            DM_OK);
  bf_acp__presence_set(951, 9501, 95001, "local", BF_BOT_ST_THINKING);

  bf_acp_reset_conv_context(951, 9501, 0ULL, NULL);
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  memset(&stPres, 0, sizeof(stPres));
  ASSERT_EQ(push_presence_get(951, &stPres), DM_OK);
  ASSERT_EQ(stPres.eState, BF_BOT_ST_IDLE);

  /* Case 2: 原生 /compact 收到 compaction_done 但无 prompt 终态回执 -> keepalive 周期自动收口回
   * IDLE */
  pstSlot = &g_stAcpMgr.astSlots[1];
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->bUsed = DM_TRUE;
  pstSlot->u32SlotID = 2u;
  pstSlot->eState = BF_ACP_ST_READY;
  pstSlot->i64BotID = 952;
  pstSlot->i64ConvID = 9502;
  pstSlot->i64ActiveTurnID = 95002;
  pstSlot->u32ActiveTurns = 1u;

  memset(pstRun, 0, sizeof(*pstRun));
  pstRun->bUsed = DM_TRUE;
  pstRun->u32SlotID = 2u;
  pstRun->i64BotID = 952;
  pstRun->i64ConvID = 9502;
  pstRun->i64TurnID = 95002;
  pstRun->i64StartedAtMs = bf_now_utc_ms();
  pstRun->bPromptSent = DM_TRUE;
  ASSERT_EQ(bf_acp__sb_append_cstr(&pstRun->pcPrompt, &pstRun->uPromptLen, &pstRun->uPromptCap,
                                   "/compact"),
            DM_OK);
  bf_acp__presence_set(952, 9502, 95002, "local", BF_BOT_ST_THINKING);

  bf_acp__watermark_on_compaction_done(pstSlot, 1200ULL);
  bf_acp__presence_keepalive_tick();
  ASSERT_EQ(pstRun->bUsed, DM_FALSE);
  ASSERT_EQ(pstSlot->u32ActiveTurns, 0u);
  memset(&stPres, 0, sizeof(stPres));
  ASSERT_EQ(push_presence_get(952, &stPres), DM_OK);
  ASSERT_EQ(stPres.eState, BF_BOT_ST_IDLE);

  bf_api_acp_fini();
  bf_svc_push_fini();
  printf("  [PASS] test_w1_qa_compact_reset_and_silent_settle\n");
  return 0;
}

static int test_bf565_shared_session_idle_sweep_and_reap(const char *pcSelfExe)
{
  char acTmp[192], acDir[256], acSharedSid[128], acTokA[96], acTokB[96];
  mux_path_env_st stEnv;
  bf_svc_proc_opt_st stProcOpt;
  bf_api_acp_hooks_st stHooks;
  mux_rec_st stRec;
  bf_acp_spawn_req_st stSpawn;
  bf_acp_slot_view_st stVA, stVB, stVC;
  bf_acp_prompt_req_st stPReq;
  bf_acp_prompt_res_st stPRes;
  uint32 u32SlotA = 0u, u32SlotB = 0u, u32SlotC = 0u, u32Swept = 0u;
  uint64 u64BaseMs = 0u;
  int iW = 0;

  mux_test_tmpdir(acTmp, sizeof(acTmp));
  (void)snprintf(acDir, sizeof(acDir), "%s/bf565_shared_%llu", acTmp,
                 (unsigned long long)(dm_hrtime() % 10000000ull));
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  ASSERT_EQ(setup_path_env(&stEnv, acDir, pcSelfExe, "--tag agy", "--tag claude",
                           "--tag codex --codex-app-server", "--tag gemini", "--tag dsh"),
            0);

  memset(&stRec, 0, sizeof(stRec));
  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_proc_init(&stProcOpt), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnReady = on_mux_ready;
  stHooks.pfOnUpdate = on_mux_update;
  stHooks.bDispatchToBiz = DM_FALSE;
  stHooks.pvUser = &stRec;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* A. 同 agy 进程双槽共享同一 native_session_id：回收旧空闲槽位绝不发 session/close，
   *    且不误吊销新槽独立 MCP token，活跃新槽可继续正常对话 */
  memset(&stSpawn, 0, sizeof(stSpawn));
  stSpawn.pcVendor = "agy";
  stSpawn.pcPermMode = "default";
  stSpawn.pcEnvFp = "fp_565";
  stSpawn.pcCwd = acDir;
  stSpawn.i64ProjID = 1;
  stSpawn.i64BotID = 86861;
  stSpawn.i64ConvID = 98306;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotA), DM_OK);

  stSpawn.i64BotID = 86862;
  stSpawn.i64ConvID = 98307;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotB), DM_OK);

  for (iW = 0; (iW < 100) && (stRec.u32ReadyCalls < 2u); iW++)
  {
    run_loop_ms(30u);
  }
  ASSERT_EQ(stRec.u32ReadyCalls, 2u);
  ASSERT_EQ(bf_acp_slot_get(u32SlotA, &stVA), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32SlotB, &stVB), DM_OK);
  ASSERT_EQ(stVA.u32ProcID, stVB.u32ProcID);

  /* 模拟线上 BF-565 现场：同进程两槽位持有相同 acNativeSessID，并配发两枚独立 MCP token */
  bf_str_copy(acSharedSid, sizeof(acSharedSid), stVB.acNativeSessID);
  bf_str_copy(g_stAcpMgr.astSlots[u32SlotA - 1u].acNativeSessID,
              sizeof(g_stAcpMgr.astSlots[u32SlotA - 1u].acNativeSessID), acSharedSid);
  memset(acTokA, 0, sizeof(acTokA));
  memset(acTokB, 0, sizeof(acTokB));
  ASSERT_EQ(gate_token_issue(1, 86861, acTokA, sizeof(acTokA)), DM_OK);
  ASSERT_EQ(gate_token_issue(1, 86862, acTokB, sizeof(acTokB)), DM_OK);
  ASSERT_TRUE(0 != strcmp(acTokA, acTokB));
  bf_str_copy(g_stAcpMgr.astSlots[u32SlotA - 1u].acMcpToken,
              sizeof(g_stAcpMgr.astSlots[u32SlotA - 1u].acMcpToken), acTokA);
  bf_str_copy(g_stAcpMgr.astSlots[u32SlotB - 1u].acMcpToken,
              sizeof(g_stAcpMgr.astSlots[u32SlotB - 1u].acMcpToken), acTokB);

  /* BF-575 + BF-565 防线 1: 显式停旧槽 u32SlotA，因同进程 u32SlotB 仍持 acSharedSid，0 次 close */
  (void)u64BaseMs;
  (void)u32Swept;
  g_stAcpMgr.astSlots[u32SlotB - 1u].u32ActiveTurns = 1u;
  bf_acp__sess_token_upsert(1, 86862, 98307, acSharedSid, acTokB);
  ASSERT_EQ(bf_acp_stop_slot(u32SlotA), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32SlotA, &stVA), DM_NOT_FOUND);
  ASSERT_EQ(bf492_trace_contains("\"session/close\"", acSharedSid), DM_FALSE);
  ASSERT_EQ(bf_acp_slot_get(u32SlotB, &stVB), DM_OK);
  ASSERT_EQ(stVB.eState, BF_ACP_ST_READY);
  ASSERT_EQ(g_stAcpMgr.astProcs[stVB.u32ProcID - 1u].u32AttachedSlots, 1u);
  ASSERT_EQ(gate_token_is_active(acTokB, 1, 86862), DM_TRUE);
  ASSERT_EQ(gate_token_verify(acTokB, NULL), DM_OK);

  /* 验证存活的新槽位可正常完成完整一轮 prompt，零误杀 */
  g_stAcpMgr.astSlots[u32SlotB - 1u].u32ActiveTurns = 0u;
  stRec.u32Slot2Id = u32SlotB;
  memset(&stPReq, 0, sizeof(stPReq));
  memset(&stPRes, 0, sizeof(stPRes));
  stPReq.u32SlotID = u32SlotB;
  stPReq.i64ProjID = 1;
  stPReq.i64ConvID = 98307;
  stPReq.i64BotID = 86862;
  stPReq.i64TurnID = 56501;
  stPReq.pcText = "BF565_SURVIVED";
  ASSERT_EQ(bf_acp_send_prompt(&stPReq, &stPRes), DM_OK);
  for (iW = 0; (iW < 100) && (stRec.u32TurnDoneCalls < 1u); iW++)
  {
    run_loop_ms(30u);
  }
  ASSERT_EQ(stRec.u32TurnDoneCalls, 1u);
  ASSERT_TRUE(NULL != strstr(stRec.acSlot2Text, "BF565_SURVIVED"));

  /* B. 防线2：新槽位通过 session/load 绑定同一 acNativeSessID 就绪后，
   *    立即无损解绑并释放同进程旧空闲冗余槽位（bSendClose=DM_FALSE，0 次 session/close
   * 且不吊销活跃令牌） */
  stSpawn.i64BotID = 86863;
  stSpawn.i64ConvID = 98308;
  stSpawn.pcResumeSessID = acSharedSid;
  ASSERT_EQ(bf_acp_acquire_slot(&stSpawn, &u32SlotC), DM_OK);
  for (iW = 0; (iW < 100) && (stRec.u32ReadyCalls < 3u); iW++)
  {
    run_loop_ms(30u);
  }
  ASSERT_EQ(stRec.u32ReadyCalls, 3u);
  ASSERT_EQ(bf_acp_slot_get(u32SlotB, &stVB), DM_NOT_FOUND);
  ASSERT_EQ(bf_acp_slot_get(u32SlotC, &stVC), DM_OK);
  ASSERT_EQ(stVC.eState, BF_ACP_ST_READY);
  ASSERT_EQ(0, strcmp(stVC.acNativeSessID, acSharedSid));
  ASSERT_EQ(g_stAcpMgr.astProcs[stVC.u32ProcID - 1u].u32AttachedSlots, 1u);
  ASSERT_EQ(bf492_trace_contains("\"session/close\"", acSharedSid), DM_FALSE);
  ASSERT_EQ(gate_token_is_active(acTokB, 1, 86862), DM_TRUE);

  /* C. 正向对照：当仅剩唯一槽位持有 acSharedSid 时显式停槽，正常发送
   * session/close（主进程继续常驻） */
  ASSERT_EQ(bf_acp_stop_slot(u32SlotC), DM_OK);
  ASSERT_EQ(bf_acp_slot_get(u32SlotC, &stVC), DM_NOT_FOUND);
  ASSERT_EQ(bf492_trace_contains("\"session/close\"", acSharedSid), DM_TRUE);

  bf_api_acp_fini();
  run_loop_ms(80u);
  bf_svc_push_fini();
  bf_svc_proc_fini();
  teardown_path_env(&stEnv);
  (void)dm_fs_rm_rf(acDir);
  printf("  [PASS] BF-565: shared native_session_id idle sweep skips close, session/load reaps "
         "dup idle slot & MCP token isolated\n");
  return 0;
}

int main(int argc, char **argv)
{
  char acSelfExe[512];
  size_t uCap = sizeof(acSelfExe);
  size_t uLeak = 0u;
  int iD = 0;

  if ((argc >= 2) && (0 == strcmp(argv[1], "--mock-mux-acp")))
  {
    return run_mock_mux_server(argc, argv);
  }

  dm_set_loop_thread();
  dm_mem_tag_init();
  memset(acSelfExe, 0, sizeof(acSelfExe));
  if (DM_OK != dm_exepath(acSelfExe, &uCap))
  {
    (void)snprintf(acSelfExe, sizeof(acSelfExe), "%s", argv[0]);
  }

  printf("[test_api_agent_acp_mux] starting BF-277 suite...\n");
  if (0 != test_five_vendor_capability_matrix())
  {
    return 1;
  }
  if (0 != test_mux_concurrent_boundaries_and_session_load(acSelfExe))
  {
    return 1;
  }
  if (0 != test_crash_recovery_sqlite_and_watermark(acSelfExe))
  {
    return 1;
  }
  if (0 != test_bf277_p1_regressions(acSelfExe))
  {
    return 1;
  }
  if (0 != test_bf371_acp_perm_and_cancel_race(acSelfExe))
  {
    return 1;
  }
  if (0 != test_bf385_thought_dedup_and_timing())
  {
    return 1;
  }
  if (0 != test_bf400_codex_app_server_protocol_and_approvals(acSelfExe))
  {
    return 1;
  }
  if (0 != test_bf492_slot_idle_reopen_close_and_perms_pool(acSelfExe))
  {
    return 1;
  }
  if (0 != test_bf476_on_demand_15s_presence_keepalive())
  {
    return 1;
  }
  if (0 != test_bf490_dual_watermark_and_idle_handoff_hook())
  {
    return 1;
  }
  if (0 != test_bf497_runtime_blocks_and_active_stream_snapshot())
  {
    return 1;
  }
  if (0 != test_bf502_cancel_busy_defer_errno_and_stream_heartbeat(acSelfExe))
  {
    return 1;
  }
  if (0 != test_bf508_dead_pipe_whitelist_shared_guard_and_zero_zombie(acSelfExe))
  {
    return 1;
  }
  if (0 != test_bf509_busy_on_idle_no_deadlock_cancel_defer_and_oversized_frame(acSelfExe))
  {
    return 1;
  }
  if (0 != test_w1b_bf533_silent_retire_and_timeout())
  {
    return 1;
  }
  if (0 != test_w1_qa_compact_reset_and_silent_settle())
  {
    return 1;
  }
  if (0 != test_bf565_shared_session_idle_sweep_and_reap(acSelfExe))
  {
    return 1;
  }

  for (iD = 0; iD < 8; iD++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  (void)dm_loop_close(dm_default_loop());
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_api_agent_acp_mux (0 bytes leaked)\n");
  return 0;
}
