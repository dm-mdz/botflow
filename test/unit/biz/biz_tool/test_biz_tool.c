/**
 ******************************************************************************
 * @file    test_biz_tool.c
 * @brief   B4 工作区工具业务模块单元测试（覆盖 6 表幂等迁移、PTY 终端 BF-260、
 *          浏览器 ACL/128 上限/BF-242 独立双锁/密码脱敏+DoS 防护/脚本超时、
 *          Git 3 类恶意路径拦截与无 Shell 15s 执行+批注闭环、工作区附件防穿越/
 *          保留策略/5 分钟与 .gitignore 保护/3 次预览令牌、CUA 2s 让权/15s 抢占/
 *          AUD-15 拦截及 0 内存泄漏）。
 ******************************************************************************
 */

#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/proc/bf_svc_proc.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int bf_biz_tool_attach_dir_register_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                              dm_in const char *pcAttachDir);

#define T_CHECK(cond)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);    \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define T_EQ_INT(a, b)                                                                             \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,      \
                    (long long)_va, #b, (long long)_vb);                                           \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static void make_temp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  T_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8Rand, 0, sizeof(au8Rand));
  T_EQ_INT(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf_p3c_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  (void)dm_fs_rm_rf(pcOut);
  T_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

static bool_t path_exists(const char *pcPath)
{
  dm_fs_st stFs;
  int iRc = 0;

  memset(&stFs, 0, sizeof(stFs));
  iRc = dm_fs_stat(NULL, &stFs, pcPath, NULL);
  dm_fs_req_cleanup(&stFs);
  return (0 == iRc) ? DM_TRUE : DM_FALSE;
}

static void run_git_setup_cmd(const char *pcCwd, const char *const *ppcArgs)
{
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  char acOut[2048];
  size_t uOutLen = 0u;
  int iRc = DM_OK;

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.pcExe = "git";
  stOpt.ppcArgs = ppcArgs;
  stOpt.pcCwd = pcCwd;
  stOpt.u32TimeoutMs = 10000u;
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_TRUE;

  iRc = proc_run_isolated(&stOpt, acOut, sizeof(acOut), &uOutLen, &stRes);
  T_EQ_INT(iRc, DM_OK);
  T_EQ_INT(stRes.iExitCode, 0);
}

/* ==================== 1. 6 表幂等迁移校验 ==================== */

static void test_migration_6_tables(dm_db_st *pstDb)
{
  static const char *const s_apcTables[6] = {"tool_browser_acl",    "tool_cu_audit",
                                             "tool_review_comment", "tool_attach_idx",
                                             "tool_attach_policy",  "tool_attach_dir"};
  uint32 u32I = 0u;

  /* 重复迁移必须幂等返 DM_OK */
  T_EQ_INT(bf_biz_tool_migrate_db(pstDb), DM_OK);
  T_EQ_INT(bf_biz_tool_migrate_db(pstDb), DM_OK);

  for (u32I = 0u; u32I < 6u; u32I++)
  {
    dm_stmt_st *pstStmt = NULL;
    T_EQ_INT(dm_db_prep(pstDb, "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name=?1;",
                        &pstStmt),
             DM_OK);
    T_EQ_INT(dm_db_bind_text(pstStmt, 1, s_apcTables[u32I], -1), DM_OK);
    T_EQ_INT(dm_db_step(pstStmt), DM_DB_ROW);
    T_EQ_INT(dm_db_col_int(pstStmt, 0), 1);
    dm_db_finalize(pstStmt);
  }
  (void)printf("[PASS] test_migration_6_tables\n");
}

/* ==================== 2. 浏览器 ACL + BF-242 独立双锁 + 密码脱敏 & DoS ==================== */

static void test_browser_acl_locks_and_redaction(dm_db_st *pstDb)
{
  int64 i64RuleID = 0;
  bf_tool_acl_rule_st astRules[8];
  uint32 u32Cnt = 0u;
  bf_browser_lock_state_st stLock;
  char *pcRedacted = NULL;
  size_t uOutLen = 0u;
  uint32 u32I = 0u;

  /* 2.1 黑名单 ACL 拦截与放行（TC-CLI-034 + P0-2 userinfo@/query 防绕过） */
  T_EQ_INT(
      bf_biz_tool_browser_acl_set_db(pstDb, 2, "blacklist", "*evil.test*", DM_TRUE, &i64RuleID),
      DM_OK);
  T_CHECK(i64RuleID > 0);
  T_EQ_INT(bf_biz_tool_browser_acl_check(2, "https://evil.test/login"), BF_TOOL_E_ACL_DENIED);
  T_EQ_INT(bf_biz_tool_browser_acl_check(2, "https://safe.example.com/"), DM_OK);
  T_EQ_INT(bf_biz_tool_browser_acl_check(2, "https://safe.example.com/?ref=evil.test"), DM_OK);

  /* 白名单模式（项目 3 & 项目 4：阻断 userinfo@ 与 query 绕过） */
  T_EQ_INT(bf_biz_tool_browser_acl_set_db(pstDb, 3, "whitelist", "*.corp.local", DM_TRUE, NULL),
           DM_OK);
  T_EQ_INT(bf_biz_tool_browser_acl_check(3, "https://app.corp.local/home"), DM_OK);
  T_EQ_INT(bf_biz_tool_browser_acl_check(3, "https://other.org/"), BF_TOOL_E_ACL_DENIED);

  T_EQ_INT(bf_biz_tool_browser_acl_set_db(pstDb, 4, "whitelist", "trusted.com", DM_TRUE, NULL),
           DM_OK);
  T_EQ_INT(bf_biz_tool_browser_acl_check(4, "https://trusted.com/dashboard"), DM_OK);
  T_EQ_INT(bf_biz_tool_browser_acl_check(4, "https://trusted.com:x@evil.com/"),
           BF_TOOL_E_ACL_DENIED);
  T_EQ_INT(bf_biz_tool_browser_acl_check(4, "https://evil.com/?q=trusted.com"),
           BF_TOOL_E_ACL_DENIED);
  T_EQ_INT(bf_biz_tool_browser_acl_check(4, "https://evil.com\\@trusted.com/"), DM_INVALID);

  /* 黑名单模式下 userinfo@ 变体精准识别真实 host */
  T_EQ_INT(bf_biz_tool_browser_acl_set_db(pstDb, 5, "blacklist", "*evil.com*", DM_TRUE, NULL),
           DM_OK);
  T_EQ_INT(bf_biz_tool_browser_acl_check(5, "https://a:b@evil.com/"), BF_TOOL_E_ACL_DENIED);
  T_EQ_INT(bf_biz_tool_browser_acl_check(5, "https://a@b@evil.com:8443/x"), BF_TOOL_E_ACL_DENIED);
  T_EQ_INT(bf_biz_tool_browser_acl_check(5, "http://[::1]:8080/ok"), DM_OK);

  T_EQ_INT(bf_biz_tool_browser_acl_list_db(pstDb, 2, astRules, 8u, &u32Cnt), DM_OK);
  T_EQ_INT(u32Cnt, 1);
  T_CHECK(0 == strcmp(astRules[0].acPattern, "*evil.test*"));

  /* BF-306: 按 ID 修改 pattern/mode/enabled 与删除规则（含内存缓存同步） */
  T_EQ_INT(bf_biz_tool_browser_acl_update_db(pstDb, i64RuleID, 2, "blacklist", "*updated.test*",
                                             DM_TRUE),
           DM_OK);
  T_EQ_INT(bf_biz_tool_browser_acl_check(2, "https://evil.test/login"), DM_OK);
  T_EQ_INT(bf_biz_tool_browser_acl_check(2, "https://updated.test/page"), BF_TOOL_E_ACL_DENIED);
  T_EQ_INT(bf_biz_tool_browser_acl_delete_db(pstDb, i64RuleID, 2), DM_OK);
  T_EQ_INT(bf_biz_tool_browser_acl_delete_db(pstDb, i64RuleID, 2), DM_NOT_FOUND);
  T_EQ_INT(bf_biz_tool_browser_acl_check(2, "https://updated.test/page"), DM_OK);
  T_EQ_INT(bf_biz_tool_browser_acl_list_db(pstDb, 2, astRules, 8u, &u32Cnt), DM_OK);
  T_EQ_INT(u32Cnt, 0);
  /* 恢复原规则以保持后续测试隔离 */
  T_EQ_INT(
      bf_biz_tool_browser_acl_set_db(pstDb, 2, "blacklist", "*evil.test*", DM_TRUE, &i64RuleID),
      DM_OK);

  /* 单项目 128 条 ACL 上限（TC-CLI-068） */
  for (u32I = 0u; u32I < BF_BROWSER_ACL_MAX; u32I++)
  {
    char acPat[64];
    (void)snprintf(acPat, sizeof(acPat), "blocked-%u.test", (unsigned)u32I);
    T_EQ_INT(bf_biz_tool_browser_acl_set_db(pstDb, 99, "blacklist", acPat, DM_TRUE, NULL), DM_OK);
  }
  T_EQ_INT(
      bf_biz_tool_browser_acl_set_db(pstDb, 99, "blacklist", "overflow-129.test", DM_TRUE, NULL),
      DM_RANGE);

  /* 2.2 BF-242 独立双锁解耦验证（零残锁、互不覆盖清零） */
  T_EQ_INT(bf_biz_tool_browser_lock(2, BF_TOOL_LOCK_TAKEOVER, DM_TRUE, NULL, &stLock), DM_OK);
  T_EQ_INT(stLock.bAutofillLocked, DM_FALSE);
  T_EQ_INT(stLock.u32TakeoverCount, 1);
  T_EQ_INT(bf_biz_tool_browser_check_ai_access(2, BF_TOOL_BOP_READ_DOM), BF_TOOL_E_TAKEOVER_ACTIVE);

  /* 叠加代填锁 -> 截图与读取均返 BF_TOOL_E_BROWSER_LOCKED(-206003) */
  T_EQ_INT(
      bf_biz_tool_browser_lock(2, BF_TOOL_LOCK_AUTOFILL, DM_TRUE, "https://github.com", &stLock),
      DM_OK);
  T_EQ_INT(stLock.bAutofillLocked, DM_TRUE);
  T_EQ_INT(stLock.u32TakeoverCount, 1);
  T_EQ_INT(bf_biz_tool_browser_check_ai_access(2, BF_TOOL_BOP_SCREENSHOT),
           BF_TOOL_E_BROWSER_LOCKED);

  /* 释放代填锁 -> autofill_locked==false 但 takeover_count 仍保持 1，绝不残锁或误清 */
  T_EQ_INT(bf_biz_tool_browser_lock(2, BF_TOOL_LOCK_AUTOFILL, DM_FALSE, NULL, &stLock), DM_OK);
  T_EQ_INT(stLock.bAutofillLocked, DM_FALSE);
  T_EQ_INT(stLock.u32TakeoverCount, 1);
  T_EQ_INT(bf_biz_tool_browser_check_ai_access(2, BF_TOOL_BOP_READ_DOM), BF_TOOL_E_TAKEOVER_ACTIVE);

  /* 释放人工接管锁 -> 恢复放行 */
  T_EQ_INT(bf_biz_tool_browser_lock(2, BF_TOOL_LOCK_TAKEOVER, DM_FALSE, NULL, &stLock), DM_OK);
  T_EQ_INT(stLock.bAutofillLocked, DM_FALSE);
  T_EQ_INT(stLock.u32TakeoverCount, 0);
  T_EQ_INT(bf_biz_tool_browser_check_ai_access(2, BF_TOOL_BOP_READ_DOM), DM_OK);

  /* 2.3 CDP 白名单 + ACL + 脚本超时 */
  T_EQ_INT(bf_biz_tool_browser_cdp_check(2, "Page.navigate", "https://evil.test/", 10u, 5000u),
           BF_TOOL_E_ACL_DENIED);
  T_EQ_INT(bf_biz_tool_browser_cdp_check(2, "Runtime.evaluate", NULL, 5001u, 5000u),
           BF_TOOL_E_SCRIPT_TIMEOUT);
  T_EQ_INT(bf_biz_tool_browser_cdp_check(2, "Debugger.enable", NULL, 10u, 5000u), DM_PERM);
  T_EQ_INT(bf_biz_tool_browser_cdp_check(2, "Page.navigate", "https://good.test/", 10u, 5000u),
           DM_OK);
  /* BF-522 (TC-L1-03): 12 项双端统一 CDP 白名单全量校验 + 危险方法拒绝 */
  {
    static const char *const s_apcAllow12[] = {
        "Page.navigate",          "Page.reload",      "Page.captureScreenshot",
        "Page.getLayoutMetrics",  "DOM.getDocument",  "DOM.querySelector",
        "DOM.getOuterHTML",       "Runtime.evaluate", "Input.dispatchMouseEvent",
        "Input.dispatchKeyEvent", "Input.insertText", "Emulation.setDeviceMetricsOverride"};
    static const char *const s_apcDeny[] = {"Network.getCookies", "Storage.getCookies",
                                            "Fetch.enable"};
    uint32 u32K = 0u;
    for (u32K = 0u; u32K < ARRAY_SIZE(s_apcAllow12); u32K++)
    {
      T_EQ_INT(
          bf_biz_tool_browser_cdp_check(2, s_apcAllow12[u32K], "https://good.test/", 10u, 5000u),
          DM_OK);
    }
    for (u32K = 0u; u32K < ARRAY_SIZE(s_apcDeny); u32K++)
    {
      T_EQ_INT(bf_biz_tool_browser_cdp_check(2, s_apcDeny[u32K], NULL, 10u, 5000u), DM_PERM);
    }
  }

  /* 2.4 DOM 密码框强脱敏 + DoS 嵌套深度/体量防护 */
  {
    const char *pcSample = "<form>"
                           "<input type=\"text\" name=\"user\" value=\"alice\">"
                           "<input type=\"password\" name=\"pw\" value=\"Secret#2026\">"
                           "<input value=\"OldPass!99\" autocomplete=\"current-password\">"
                           "<input autocomplete='new-password' value='FreshPass!88'>"
                           "<input type=password value=UnquotedSecret77/>"
                           "<textarea autocomplete=\"new-password\">TextareaSecret66</textarea>"
                           "</form>";
    T_EQ_INT(bf_biz_tool_browser_extract(2, pcSample, strlen(pcSample), &pcRedacted, &uOutLen),
             DM_OK);
    T_CHECK(NULL != pcRedacted);
    T_CHECK(NULL != strstr(pcRedacted, "value=\"alice\""));
    T_CHECK(NULL == strstr(pcRedacted, "Secret#2026"));
    T_CHECK(NULL == strstr(pcRedacted, "OldPass!99"));
    T_CHECK(NULL == strstr(pcRedacted, "FreshPass!88"));
    T_CHECK(NULL == strstr(pcRedacted, "UnquotedSecret77"));
    T_CHECK(NULL == strstr(pcRedacted, "TextareaSecret66"));
    T_CHECK(NULL != strstr(pcRedacted, "[REDACTED]"));
    bf_biz_tool_free_buf(pcRedacted);
    pcRedacted = NULL;
  }

  /* P0-1 回归 1：HTML 注释内含单引号不得吞并后续密码框脱敏 */
  {
    const char *pcCmtBypass = "<!-- don't --><input type=\"password\" value=\"Secret123\">";
    T_EQ_INT(
        bf_biz_tool_browser_redact_html(pcCmtBypass, strlen(pcCmtBypass), &pcRedacted, &uOutLen),
        DM_OK);
    T_CHECK(NULL != pcRedacted);
    T_CHECK(NULL == strstr(pcRedacted, "Secret123"));
    T_CHECK(NULL != strstr(pcRedacted, "value=\"[REDACTED]\""));
    bf_biz_tool_free_buf(pcRedacted);
    pcRedacted = NULL;
  }

  /* P0-1 回归 2：密码 <textarea> 内含 <Pass> 尖括号不得提前透出原文 */
  {
    const char *pcTaBypass = "<textarea autocomplete=\"current-password\">My<Pass>123</textarea>";
    T_EQ_INT(bf_biz_tool_browser_redact_html(pcTaBypass, strlen(pcTaBypass), &pcRedacted, &uOutLen),
             DM_OK);
    T_CHECK(NULL != pcRedacted);
    T_CHECK(NULL == strstr(pcRedacted, "My"));
    T_CHECK(NULL == strstr(pcRedacted, "Pass"));
    T_CHECK(NULL == strstr(pcRedacted, "123"));
    T_CHECK(NULL != strstr(pcRedacted, "[REDACTED]</textarea>"));
    bf_biz_tool_free_buf(pcRedacted);
    pcRedacted = NULL;
  }

  /* P0-1 回归 3：未闭合属性引号、未闭合注释、未闭合密码 textarea 均 fail-closed 擦零返错 */
  {
    const char *pcUnclosedQ = "<div title=\"unclosed><input type=\"password\" value=\"Secret123\">";
    const char *pcUnclosedCmt = "<!-- unclosed <input type=\"password\" value=\"Secret123\">";
    const char *pcUnclosedTa = "<textarea autocomplete=\"new-password\">LeakAtEOF";
    T_EQ_INT(
        bf_biz_tool_browser_redact_html(pcUnclosedQ, strlen(pcUnclosedQ), &pcRedacted, &uOutLen),
        DM_INVALID);
    T_CHECK(NULL == pcRedacted);
    T_EQ_INT(bf_biz_tool_browser_redact_html(pcUnclosedCmt, strlen(pcUnclosedCmt), &pcRedacted,
                                             &uOutLen),
             DM_INVALID);
    T_CHECK(NULL == pcRedacted);
    T_EQ_INT(
        bf_biz_tool_browser_redact_html(pcUnclosedTa, strlen(pcUnclosedTa), &pcRedacted, &uOutLen),
        DM_INVALID);
    T_CHECK(NULL == pcRedacted);
  }

  /* 超深嵌套 DoS HTML（300 层 <div>）-> 必返 DM_OVERFLOW(-100010) 且不泄原文 */
  {
    const size_t uDepth = 300u;
    size_t uCap = uDepth * 12u + 128u;
    char *pcDos = (char *)dm_calloc_tag(1u, uCap, DM_MEM_TAG_SCENARIO);
    size_t uOff = 0u;
    size_t uK = 0u;
    T_CHECK(NULL != pcDos);
    for (uK = 0u; uK < uDepth; uK++)
    {
      memcpy(pcDos + uOff, "<div>", 5u);
      uOff += 5u;
    }
    memcpy(pcDos + uOff, "<input type=\"password\" value=\"DoSSecret\">", 41u);
    uOff += 41u;
    for (uK = 0u; uK < uDepth; uK++)
    {
      memcpy(pcDos + uOff, "</div>", 6u);
      uOff += 6u;
    }
    T_EQ_INT(bf_biz_tool_browser_redact_html(pcDos, uOff, &pcRedacted, &uOutLen), DM_OVERFLOW);
    T_CHECK(NULL == pcRedacted);
    T_EQ_INT(uOutLen, 0);
    dm_free_tag(pcDos);
  }

  /* 体量超预算（> 4MB）-> 必返 DM_OVERFLOW */
  T_EQ_INT(
      bf_biz_tool_browser_redact_html("x", BF_BROWSER_DOM_MAX_BYTES + 1u, &pcRedacted, &uOutLen),
      DM_OVERFLOW);
  T_CHECK(NULL == pcRedacted);

  (void)printf("[PASS] test_browser_acl_locks_and_redaction\n");
}

/* ==================== 3. PTY 终端双缓冲（BF-260 / TC-CLI-033） ==================== */

static void test_pty_term_ring_and_osc133(const char *pcWorkDir)
{
  bf_tool_term_open_req_st stReq;
  bf_tool_term_info_st stInfo;
  bf_tool_term_history_st stHist;
  uint8 *pu8Flood = NULL;
  const size_t uFloodLen = 300u * 1024u;
  const char *pcOscSample = "\x1b]133;A\x07\x1b[32mecho hello\x1b[0m\n"
                            "\x1b[?1049hALT_SCREEN_NOISE\n\x1b[?1049l"
                            "\x1b]133;C\x07"
                            "clean output line\n";
  uint32 u32I = 0u;
  bool_t bFoundClean = DM_FALSE;

  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = 2;
  stReq.pcProgram = "@shell";
  stReq.pcCwd = pcWorkDir;
  stReq.u16Cols = 100u;
  stReq.u16Rows = 24u;
  stReq.bPty = DM_TRUE;

  T_EQ_INT(bf_biz_tool_term_open(&stReq, &stInfo), DM_OK);
  T_CHECK(stInfo.u32TermID > 0u);
  T_CHECK(stInfo.iPid > 0);

  /* BF-310: 空 cwd 自动兜底 <data_dir>/workspaces/demo；外部缺失 cwd 返回 BF_PROC_E_BAD_CWD */
  {
    bf_tool_term_open_req_st stDefReq = stReq;
    bf_tool_term_info_st stDefInfo;
    stDefReq.pcCwd = NULL;
    stDefReq.bPty = DM_FALSE;
#ifdef _WIN32
    stDefReq.pcProgram = "cmd.exe";
#else
    stDefReq.pcProgram = "/bin/sh";
#endif
    T_EQ_INT(bf_biz_tool_term_open(&stDefReq, &stDefInfo), DM_OK);
    T_EQ_INT(bf_biz_tool_term_close(stDefInfo.u32TermID), DM_OK);

    stDefReq.pcCwd = "/nonexistent_bf310_bad_cwd_path_xyz";
    T_EQ_INT(bf_biz_tool_term_open(&stDefReq, &stDefInfo), BF_PROC_E_BAD_CWD);
  }

  T_EQ_INT(bf_biz_tool_term_resize(stInfo.u32TermID, 120u, 32u), DM_OK);
  T_EQ_INT(bf_biz_tool_term_resize(stInfo.u32TermID, 5u, 2u), DM_INVALID);

  /* 灌入 300 KB 洪水输出 + OSC 133 / ANSI / 备用屏，验证固定 256 KB 封顶与 byte_offset 单调递增 */
  pu8Flood = (uint8 *)dm_malloc_tag(uFloodLen, DM_MEM_TAG_SCENARIO);
  T_CHECK(NULL != pu8Flood);
  memset(pu8Flood, 'A', uFloodLen);
  T_EQ_INT(bf_biz_tool_term_feed_output(stInfo.u32TermID, pu8Flood, (uint32)uFloodLen), DM_OK);
  T_EQ_INT(bf_biz_tool_term_feed_output(stInfo.u32TermID, (const uint8 *)pcOscSample,
                                        (uint32)strlen(pcOscSample)),
           DM_OK);
  dm_free_tag(pu8Flood);

  T_EQ_INT(bf_biz_tool_term_history(stInfo.u32TermID, 0u, &stHist), DM_OK);
  T_EQ_INT(stHist.uRawLen, BF_TERM_RAW_RING_BYTES);
  T_CHECK(stHist.u64ByteOffset >= (uint64)(uFloodLen + strlen(pcOscSample)));
  for (u32I = 0u; u32I < stHist.u32CleanCmdCount; u32I++)
  {
    T_CHECK(NULL == strstr(stHist.aacCleanCmds[u32I], "ALT_SCREEN_NOISE"));
    T_CHECK(NULL == strstr(stHist.aacCleanCmds[u32I], "\x1b["));
    if (0 == strcmp(stHist.aacCleanCmds[u32I], "clean output line"))
    {
      bFoundClean = DM_TRUE;
    }
  }
  T_EQ_INT(bFoundClean, DM_TRUE);
  bf_biz_tool_term_history_free(&stHist);

  T_EQ_INT(bf_biz_tool_term_close(stInfo.u32TermID), DM_OK);
  (void)printf("[PASS] test_pty_term_ring_and_osc133\n");
}

/* ==================== 4. Git 恶意路径拦截、无 Shell 15s 执行与代码批注 ==================== */

static void test_git_security_exec_and_review(dm_db_st *pstDb, const char *pcRepoDir)
{
  char acFilePath[512];
  bf_tool_git_status_st stStatus;
  char *pcDiff = NULL;
  size_t uDiffLen = 0u;
  bf_tool_git_commit_st astCommits[8];
  uint32 u32CommitCnt = 0u;
  bf_tool_review_add_st stRevReq;
  bf_tool_review_item_st astRevs[8];
  uint32 u32RevCnt = 0u;
  int64 i64RevID = 0;

  /* 4.1 恶意路径拦截（TC-CLI-035：- 开头、.. 越界、:(glob)*、\0、绝对路径） */
  T_EQ_INT(bf_tool_git_validate_relpath("-exec=id"), DM_INVALID);
  T_EQ_INT(bf_tool_git_validate_relpath("--upload-pack=sh"), DM_INVALID);
  T_EQ_INT(bf_tool_git_validate_relpath("../x"), DM_INVALID);
  T_EQ_INT(bf_tool_git_validate_relpath("a/../b"), DM_INVALID);
  T_EQ_INT(bf_tool_git_validate_relpath(":(glob)*"), DM_INVALID);
  T_EQ_INT(bf_tool_git_validate_relpath("/etc/passwd"), DM_INVALID);
  T_EQ_INT(bf_tool_git_validate_relpath("a\\b"), DM_INVALID);
  T_EQ_INT(bf_tool_git_validate_relpath_len("src/a\0b", 7u), DM_INVALID);
  T_EQ_INT(bf_tool_git_validate_relpath("src/biz/tool/bf_biz_tool.c"), DM_OK);

  /* 4.2 初始化真实 Git 仓库并执行 status / diff / stage-hunk / log */
  {
    const char *apcInit[] = {"init", NULL};
    const char *apcCfgName[] = {"config", "user.name", "BotFlow Tester", NULL};
    const char *apcCfgEmail[] = {"config", "user.email", "tester@botflow.local", NULL};
    const char *apcAdd[] = {"add", "hello.txt", NULL};
    const char *apcCommit[] = {"commit", "-m", "initial commit", NULL};

    run_git_setup_cmd(pcRepoDir, apcInit);
    run_git_setup_cmd(pcRepoDir, apcCfgName);
    run_git_setup_cmd(pcRepoDir, apcCfgEmail);
    (void)snprintf(acFilePath, sizeof(acFilePath), "%s/hello.txt", pcRepoDir);
    T_EQ_INT(dm_fs_write_atomic(acFilePath, "line1\nline2\n", 12u, 0644), DM_OK);
    run_git_setup_cmd(pcRepoDir, apcAdd);
    run_git_setup_cmd(pcRepoDir, apcCommit);
  }

  /* 制造 1 处改动 */
  T_EQ_INT(dm_fs_write_atomic(acFilePath, "line1\nline2_changed\n", 20u, 0644), DM_OK);

  /* git status */
  T_EQ_INT(bf_biz_tool_git_status(pcRepoDir, &stStatus), DM_OK);
  T_EQ_INT(stStatus.bIsRepo, DM_TRUE);
  T_EQ_INT(stStatus.u32FileCount, 1);
  T_CHECK(0 == strcmp(stStatus.pastFiles[0].acPath, "hello.txt"));
  bf_biz_tool_git_status_free(&stStatus);

  /* git diff 恶意路径被拒 + 合法路径返回 patch */
  T_EQ_INT(bf_biz_tool_git_diff_ex(pcRepoDir, "-exec=id", DM_FALSE, &pcDiff, &uDiffLen),
           DM_INVALID);
  T_EQ_INT(bf_biz_tool_git_diff_ex(pcRepoDir, "hello.txt", DM_FALSE, &pcDiff, &uDiffLen), DM_OK);
  T_CHECK((NULL != pcDiff) && (uDiffLen > 0u));
  T_CHECK(NULL != strstr(pcDiff, "+line2_changed"));

  /* git stage-hunk（git apply --cached） */
  T_EQ_INT(bf_biz_tool_git_stage_hunk(pcRepoDir, pcDiff, uDiffLen), DM_OK);
  bf_biz_tool_free_buf(pcDiff);
  pcDiff = NULL;

  /* 暂存后 status 应显示暂存区已变更（XY[0] == 'M'） */
  T_EQ_INT(bf_biz_tool_git_status(pcRepoDir, &stStatus), DM_OK);
  T_EQ_INT(stStatus.u32FileCount, 1);
  T_CHECK('M' == stStatus.pastFiles[0].acXY[0]);
  bf_biz_tool_git_status_free(&stStatus);

  /* git log */
  T_EQ_INT(bf_biz_tool_git_log(pcRepoDir, 10u, astCommits, 8u, &u32CommitCnt), DM_OK);
  T_EQ_INT(u32CommitCnt, 1);
  T_CHECK(0 == strcmp(astCommits[0].acSubject, "initial commit"));
  T_CHECK(astCommits[0].i64DateMs > 0);
  T_EQ_INT(bf_biz_tool_git_log(pcRepoDir, 101u, astCommits, 8u, &u32CommitCnt), DM_RANGE);

  /* 4.3 代码审查批注新增、查询、附 reply_note 解决闭环 */
  memset(&stRevReq, 0, sizeof(stRevReq));
  stRevReq.i64ProjID = 2;
  stRevReq.pcFilePath = "../escape.c";
  stRevReq.i32LineNo = 10;
  stRevReq.pcBody = "bad path";
  T_EQ_INT(bf_biz_tool_git_review_add_db(pstDb, &stRevReq, &i64RevID), DM_INVALID);

  stRevReq.pcFilePath = "hello.txt";
  stRevReq.i32LineNo = 2;
  stRevReq.pcBody = "请核对边界条件";
  T_EQ_INT(bf_biz_tool_git_review_add_db(pstDb, &stRevReq, &i64RevID), DM_OK);
  T_CHECK(i64RevID > 0);

  T_EQ_INT(bf_biz_tool_git_review_list_db(pstDb, 2, "open", astRevs, 8u, &u32RevCnt), DM_OK);
  T_EQ_INT(u32RevCnt, 1);
  T_EQ_INT(astRevs[0].i64ID, i64RevID);
  T_CHECK(0 == strcmp(astRevs[0].acStatus, "open"));

  T_EQ_INT(bf_biz_tool_git_review_resolve_db(pstDb, i64RevID, "已补充单测并修复"), DM_OK);
  T_EQ_INT(bf_biz_tool_git_review_list_db(pstDb, 2, "resolved", astRevs, 8u, &u32RevCnt), DM_OK);
  T_EQ_INT(u32RevCnt, 1);
  T_CHECK(0 == strcmp(astRevs[0].acReplyNote, "已补充单测并修复"));

  (void)printf("[PASS] test_git_security_exec_and_review\n");
}

typedef struct git_async_test_ctx
{
  int iPending;
  int iRc;
  bool_t bIsRepo;
  uint32 u32Count;
} git_async_test_ctx_st;

static void on_git_status_async(dm_in int iRc, dm_in const bf_tool_git_status_st *pstStatus,
                                dm_io void *pvUser)
{
  git_async_test_ctx_st *pstC = (git_async_test_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstStatus)
  {
    pstC->bIsRepo = pstStatus->bIsRepo;
    pstC->u32Count = pstStatus->u32FileCount;
  }
  pstC->iPending--;
}

static void on_git_log_async(dm_in int iRc, dm_in const bf_tool_git_commit_st *pastCommits,
                             dm_in uint32 u32Count, dm_io void *pvUser)
{
  git_async_test_ctx_st *pstC = (git_async_test_ctx_st *)pvUser;
  (void)pastCommits;
  pstC->iRc = iRc;
  pstC->u32Count = u32Count;
  pstC->iPending--;
}

static void test_git_async_and_loop_guard(const char *pcRepoDir)
{
  bf_tool_git_status_st stSt;
  git_async_test_ctx_st stCtx;

  /* P1-5 回归：主循环线程调用同步 Git 入口必须拒返 DM_PERM，严禁阻塞主线程 */
  T_EQ_INT(bf_biz_tool_git_status(pcRepoDir, &stSt), DM_PERM);

  /* 主循环通过 *_async 经 dm_queue_work 非阻塞执行 */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  T_EQ_INT(bf_biz_tool_git_status_async(pcRepoDir, on_git_status_async, &stCtx), DM_OK);
  while (stCtx.iPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  T_EQ_INT(stCtx.iRc, DM_OK);
  T_EQ_INT(stCtx.bIsRepo, DM_TRUE);
  T_EQ_INT(stCtx.u32Count, 1);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  T_EQ_INT(bf_biz_tool_git_log_async(pcRepoDir, 10u, on_git_log_async, &stCtx), DM_OK);
  while (stCtx.iPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  T_EQ_INT(stCtx.iRc, DM_OK);
  T_EQ_INT(stCtx.u32Count, 1);

  (void)printf("[PASS] test_git_async_and_loop_guard\n");
}

/* ==================== 5. 附件防穿越、保留策略、5 分钟保护与 3 次预览令牌 ==================== */

static void test_attachments_policy_cleanup_and_tokens(dm_db_st *pstDb, const char *pcWorkDir)
{
  char acDotBf[512];
  char acAttachDir[512];
  char acGitignore[512];
  char acSrcFile[512];
  char acFreshFile[640];
  char acOldFile[640];
  char acResolved[512];
  bf_tool_attach_policy_st stPol;
  bf_tool_attach_add_st stAdd;
  bf_tool_attach_item_st astAtt[8];
  uint32 u32AttCnt = 0u;
  bf_tool_preview_token_st stTok;
  uint32 u32Rem = 0u;
  bf_tool_cleanup_req_st stCleanReq;
  bf_tool_cleanup_res_st stCleanRes;
  dm_fs_st stUtime;
  int64 i64NowMs = 1765000000000LL;
  double dFreshSec = (double)((i64NowMs - 60000LL) / 1000LL);         /* 1 分钟前 */
  double dOldSec = (double)((i64NowMs - 40LL * 86400000LL) / 1000LL); /* 40 天前 */

  (void)snprintf(acDotBf, sizeof(acDotBf), "%s/.botflow", pcWorkDir);
  (void)snprintf(acAttachDir, sizeof(acAttachDir), "%s/.botflow/attachments", pcWorkDir);
  (void)snprintf(acGitignore, sizeof(acGitignore), "%s/.botflow/.gitignore", pcWorkDir);
  (void)snprintf(acSrcFile, sizeof(acSrcFile), "%s/main_src.c", pcWorkDir);
  (void)snprintf(acFreshFile, sizeof(acFreshFile), "%s/fresh_1min.bin", acAttachDir);
  (void)snprintf(acOldFile, sizeof(acOldFile), "%s/old_40d.bin", acAttachDir);

  T_EQ_INT(dm_fs_mkdir_p(acAttachDir, 0700), DM_OK);
  T_EQ_INT(dm_fs_write_atomic(acGitignore, "attachments/\n", 13u, 0644), DM_OK);
  T_EQ_INT(dm_fs_write_atomic(acSrcFile, "int main(void){return 0;}\n", 26u, 0644), DM_OK);
  T_EQ_INT(dm_fs_write_atomic(acFreshFile, "fresh-data-123", 14u, 0644), DM_OK);
  T_EQ_INT(dm_fs_write_atomic(acOldFile, "expired-cache-data-999", 22u, 0644), DM_OK);

  memset(&stUtime, 0, sizeof(stUtime));
  T_EQ_INT(dm_fs_utime(NULL, &stUtime, acFreshFile, dFreshSec, dFreshSec, NULL), 0);
  dm_fs_req_cleanup(&stUtime);
  memset(&stUtime, 0, sizeof(stUtime));
  T_EQ_INT(dm_fs_utime(NULL, &stUtime, acOldFile, dOldSec, dOldSec, NULL), 0);
  dm_fs_req_cleanup(&stUtime);

  /* 5.1 保留策略校验（schema/rpc_api.json: 0..3650，超界返 DM_RANGE） */
  T_EQ_INT(bf_biz_tool_attach_policy_set_db(pstDb, 0, NULL), DM_OK);
  T_EQ_INT(bf_biz_tool_attach_policy_set_db(pstDb, 30, NULL), DM_OK);
  T_EQ_INT(bf_biz_tool_attach_policy_get_db(pstDb, &stPol), DM_OK);
  T_EQ_INT(stPol.i32RetentionDays, 30);
  T_EQ_INT(bf_biz_tool_attach_policy_set_db(pstDb, 3651, NULL), DM_RANGE);
  T_EQ_INT(bf_biz_tool_attach_policy_set_db(pstDb, -1, NULL), DM_RANGE);

  /* 5.2 工作区防穿越（未配工作目录、越界相对/绝对路径与越界软链均返
   * BF_TOOL_E_PATH_ESCAPE(-206002)） */
  T_EQ_INT(bf_biz_tool_check_workspace_path("", "main_src.c", acResolved, sizeof(acResolved)),
           BF_TOOL_E_PATH_ESCAPE);
  T_EQ_INT(bf_biz_tool_check_workspace_path(pcWorkDir, "../../etc/passwd", acResolved,
                                            sizeof(acResolved)),
           BF_TOOL_E_PATH_ESCAPE);
  T_EQ_INT(
      bf_biz_tool_check_workspace_path(pcWorkDir, "/etc/passwd", acResolved, sizeof(acResolved)),
      BF_TOOL_E_PATH_ESCAPE);
  {
    char acEvilLink[512];
    char acDanglingLink[512];
    dm_fs_st stSym;
    (void)snprintf(acEvilLink, sizeof(acEvilLink), "%s/evil_link", pcWorkDir);
    memset(&stSym, 0, sizeof(stSym));
    if (0 == dm_fs_symlink(NULL, &stSym, "/etc/hosts", acEvilLink, 0, NULL))
    {
      T_EQ_INT(
          bf_biz_tool_check_workspace_path(pcWorkDir, "evil_link", acResolved, sizeof(acResolved)),
          BF_TOOL_E_PATH_ESCAPE);
    }
    dm_fs_req_cleanup(&stSym);

    /* 悬空软链逃逸回归（跨 Win11/macOS/Linux 必拦，严禁回退父目录放行） */
    (void)snprintf(acDanglingLink, sizeof(acDanglingLink), "%s/dangling_evil_link", pcWorkDir);
    memset(&stSym, 0, sizeof(stSym));
    if (0 ==
        dm_fs_symlink(NULL, &stSym, "/nonexistent_bf_escape_99999/secret", acDanglingLink, 0, NULL))
    {
      T_EQ_INT(bf_biz_tool_check_workspace_path(pcWorkDir, "dangling_evil_link", acResolved,
                                                sizeof(acResolved)),
               BF_TOOL_E_PATH_ESCAPE);
    }
    dm_fs_req_cleanup(&stSym);
  }
  T_EQ_INT(
      bf_biz_tool_check_workspace_path(pcWorkDir, "main_src.c", acResolved, sizeof(acResolved)),
      DM_OK);

  /* 附件登记与列表 */
  T_EQ_INT(bf_biz_tool_attach_dir_register_db(pstDb, 2, acAttachDir), DM_OK);
  memset(&stAdd, 0, sizeof(stAdd));
  stAdd.i64ProjID = 2;
  stAdd.i64BotID = 7;
  stAdd.pcFilePath = "../../etc/passwd";
  T_EQ_INT(bf_biz_tool_attach_add_db(pstDb, pcWorkDir, &stAdd, NULL), BF_TOOL_E_PATH_ESCAPE);

  stAdd.pcFilePath = "main_src.c";
  stAdd.pcMimeType = "text/plain";
  stAdd.pcStorageMode = "ref";
  T_EQ_INT(bf_biz_tool_attach_add_db(pstDb, pcWorkDir, &stAdd, NULL), DM_OK);

  stAdd.pcFilePath = ".botflow/attachments/old_40d.bin";
  stAdd.pcStorageMode = "copy";
  T_EQ_INT(bf_biz_tool_attach_add_db(pstDb, pcWorkDir, &stAdd, NULL), DM_OK);

  T_EQ_INT(bf_biz_tool_attach_list_db(pstDb, 2, 7, astAtt, 8u, &u32AttCnt), DM_OK);
  T_EQ_INT(u32AttCnt, 2);

  /* 5.3 3 次限次预览令牌（前 3 次成功，第 4 次拒返 DM_PERM / DM_NOT_FOUND） */
  T_EQ_INT(bf_biz_tool_file_preview_token_issue(pcWorkDir, 2, "../../etc/passwd", i64NowMs, &stTok),
           BF_TOOL_E_PATH_ESCAPE);
  T_EQ_INT(bf_biz_tool_file_preview_token_issue(pcWorkDir, 2, "main_src.c", i64NowMs, &stTok),
           DM_OK);
  T_EQ_INT(stTok.u32MaxUses, 3);
  T_EQ_INT(stTok.i64TtlMs, BF_PREVIEW_TOKEN_TTL_MS);

  T_EQ_INT(bf_biz_tool_file_preview_token_consume(stTok.acToken, i64NowMs + 1000LL, acResolved,
                                                  sizeof(acResolved), &u32Rem),
           DM_OK);
  T_EQ_INT(u32Rem, 2);
  T_EQ_INT(bf_biz_tool_file_preview_token_consume(stTok.acToken, i64NowMs + 2000LL, acResolved,
                                                  sizeof(acResolved), &u32Rem),
           DM_OK);
  T_EQ_INT(u32Rem, 1);
  T_EQ_INT(bf_biz_tool_file_preview_token_consume(stTok.acToken, i64NowMs + 3000LL, acResolved,
                                                  sizeof(acResolved), &u32Rem),
           DM_OK);
  T_EQ_INT(u32Rem, 0);
  /* 第 4 次读取强拦截 */
  {
    int iRc4 = bf_biz_tool_file_preview_token_consume(stTok.acToken, i64NowMs + 4000LL, acResolved,
                                                      sizeof(acResolved), &u32Rem);
    T_CHECK((DM_PERM == iRc4) || (DM_NOT_FOUND == iRc4));
  }
  /* 超过 120s TTL 过期令牌强拦截 */
  T_EQ_INT(bf_biz_tool_file_preview_token_issue(pcWorkDir, 2, "main_src.c", i64NowMs, &stTok),
           DM_OK);
  T_EQ_INT(bf_biz_tool_file_preview_token_consume(stTok.acToken,
                                                  i64NowMs + BF_PREVIEW_TOKEN_TTL_MS + 1LL,
                                                  acResolved, sizeof(acResolved), &u32Rem),
           DM_NOT_FOUND);

  /* 5.4 安全清理：dry_run 不删文件；实删仅删 40 天旧缓存，保护 5 分钟新文件、.gitignore 与源码 */
  /* P1-6 回归：Mode A 跨项目 ID 拒删 & 5 分钟内新文件不删 DB 防孤儿 */
  {
    char acOtherOld[640];
    char acProj2Old[640];
    int64 i64FreshId = 0;
    int64 i64OtherProjId = 0;
    int64 i64Proj2OldId = 0;
    int64 ai64CrossIds[2];
    int64 ai64OwnIds[1];

    (void)snprintf(acOtherOld, sizeof(acOtherOld), "%s/other_proj_old.bin", acAttachDir);
    (void)snprintf(acProj2Old, sizeof(acProj2Old), "%s/proj2_id_old.bin", acAttachDir);
    T_EQ_INT(dm_fs_write_atomic(acOtherOld, "other-proj-secret", 17u, 0644), DM_OK);
    T_EQ_INT(dm_fs_write_atomic(acProj2Old, "proj2-mode-a-old", 16u, 0644), DM_OK);
    memset(&stUtime, 0, sizeof(stUtime));
    T_EQ_INT(dm_fs_utime(NULL, &stUtime, acOtherOld, dOldSec, dOldSec, NULL), 0);
    dm_fs_req_cleanup(&stUtime);
    memset(&stUtime, 0, sizeof(stUtime));
    T_EQ_INT(dm_fs_utime(NULL, &stUtime, acProj2Old, dOldSec, dOldSec, NULL), 0);
    dm_fs_req_cleanup(&stUtime);

    memset(&stAdd, 0, sizeof(stAdd));
    stAdd.i64ProjID = 2;
    stAdd.i64BotID = 7;
    stAdd.pcFilePath = ".botflow/attachments/fresh_1min.bin";
    stAdd.pcStorageMode = "copy";
    T_EQ_INT(bf_biz_tool_attach_add_db(pstDb, pcWorkDir, &stAdd, &i64FreshId), DM_OK);

    stAdd.pcFilePath = ".botflow/attachments/proj2_id_old.bin";
    T_EQ_INT(bf_biz_tool_attach_add_db(pstDb, pcWorkDir, &stAdd, &i64Proj2OldId), DM_OK);

    stAdd.i64ProjID = 99; /* 他项目归属 */
    stAdd.pcFilePath = ".botflow/attachments/other_proj_old.bin";
    T_EQ_INT(bf_biz_tool_attach_add_db(pstDb, pcWorkDir, &stAdd, &i64OtherProjId), DM_OK);

    /* 项目 2 试图按 ID 清理项目 99 的附件 + 自身 5 分钟内新文件 -> 均被拦截 0 删除且不留孤儿 */
    ai64CrossIds[0] = i64OtherProjId;
    ai64CrossIds[1] = i64FreshId;
    memset(&stCleanReq, 0, sizeof(stCleanReq));
    stCleanReq.i64ProjID = 2;
    stCleanReq.pi64Ids = ai64CrossIds;
    stCleanReq.u32IdCount = 2u;
    stCleanReq.bDryRun = DM_FALSE;
    stCleanReq.i32Days = 30;
    stCleanReq.i64NowMs = i64NowMs;
    T_EQ_INT(bf_biz_tool_attach_cleanup_db(pstDb, pcWorkDir, &stCleanReq, &stCleanRes), DM_OK);
    T_EQ_INT(stCleanRes.u32RemovedCount, 0);
    T_EQ_INT(path_exists(acOtherOld), DM_TRUE);
    T_EQ_INT(path_exists(acFreshFile), DM_TRUE);
    T_EQ_INT(bf_biz_tool_attach_list_db(pstDb, 99, 0, astAtt, 8u, &u32AttCnt), DM_OK);
    T_EQ_INT(u32AttCnt, 1);

    /* 项目 2 按 ID 清理自身 40 天旧缓存 -> 磁盘与 DB 原子双清 */
    ai64OwnIds[0] = i64Proj2OldId;
    stCleanReq.pi64Ids = ai64OwnIds;
    stCleanReq.u32IdCount = 1u;
    T_EQ_INT(bf_biz_tool_attach_cleanup_db(pstDb, pcWorkDir, &stCleanReq, &stCleanRes), DM_OK);
    T_EQ_INT(stCleanRes.u32RemovedCount, 1);
    T_EQ_INT(path_exists(acProj2Old), DM_FALSE);

    /* 清理测试辅助文件，避免影响下方 Mode B 精确计数断言 */
    {
      dm_fs_st stUnl;
      memset(&stUnl, 0, sizeof(stUnl));
      (void)dm_fs_unlink(NULL, &stUnl, acOtherOld, NULL);
      dm_fs_req_cleanup(&stUnl);
    }
  }

  memset(&stCleanReq, 0, sizeof(stCleanReq));
  stCleanReq.i64ProjID = 2;
  stCleanReq.bDryRun = DM_TRUE;
  stCleanReq.i32Days = 30;
  stCleanReq.i64NowMs = i64NowMs;
  T_EQ_INT(bf_biz_tool_attach_cleanup_db(pstDb, pcWorkDir, &stCleanReq, &stCleanRes), DM_OK);
  T_EQ_INT(stCleanRes.u32RemovedCount, 1);
  T_EQ_INT(stCleanRes.u64FreedBytes, 22);
  T_EQ_INT(path_exists(acOldFile), DM_TRUE);

  stCleanReq.bDryRun = DM_FALSE;
  T_EQ_INT(bf_biz_tool_attach_cleanup_db(pstDb, pcWorkDir, &stCleanReq, &stCleanRes), DM_OK);
  T_EQ_INT(stCleanRes.u32RemovedCount, 1);
  T_EQ_INT(path_exists(acOldFile), DM_FALSE);
  T_EQ_INT(path_exists(acFreshFile), DM_TRUE);
  T_EQ_INT(path_exists(acGitignore), DM_TRUE);
  T_EQ_INT(path_exists(acSrcFile), DM_TRUE);

  /* 单次 ids 超过 512 条返 DM_RANGE（TC-CLI-067） */
  stCleanReq.u32IdCount = 513u;
  T_EQ_INT(bf_biz_tool_attach_cleanup_db(pstDb, pcWorkDir, &stCleanReq, &stCleanRes), DM_RANGE);

  (void)printf("[PASS] test_attachments_policy_cleanup_and_tokens\n");
}

/* ==================== 6. CUA 2,000ms 让权、15s 独占租约与 AUD-15 ==================== */

static void test_cua_yield_lease_and_aud15(dm_db_st *pstDb)
{
  bf_tool_cua_action_req_st stReq;
  bf_cua_lease_st stLease;
  bf_tool_cu_audit_item_st astAudits[8];
  uint32 u32AuditCnt = 0u;
  int64 i64AuditID = 0;
  int64 i64T0 = 1765000100000LL;

  /* 6.1 本机人工键鼠 500ms 前活跃（< 2,000ms）-> 精准让权返 BF_TOOL_E_TAKEOVER_ACTIVE(-206004) */
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = 2;
  stReq.i64BotID = 10;
  stReq.i64TurnID = 101;
  stReq.pcAction = "click";
  stReq.pcTargetDesc = "Submit Button";
  stReq.i32X = 100;
  stReq.i32Y = 200;
  stReq.i64NowMs = i64T0;
  stReq.i64HumanIdleMs = 500;
  T_EQ_INT(bf_biz_tool_cua_action_db(pstDb, &stReq, &i64AuditID), BF_TOOL_E_TAKEOVER_ACTIVE);
  T_CHECK(i64AuditID > 0);

  /* 6.2 人工空闲 >= 2,000ms -> Bot 10 拿下 15s 全局独占租约 */
  stReq.i64HumanIdleMs = 3500;
  stReq.i64NowMs = i64T0 + 1000LL;
  T_EQ_INT(bf_biz_tool_cua_action_db(pstDb, &stReq, &i64AuditID), DM_OK);

  T_EQ_INT(bf_biz_tool_cua_lease_status(i64T0 + 2000LL, &stLease), DM_OK);
  T_EQ_INT(stLease.bHeld, DM_TRUE);
  T_EQ_INT(stLease.i64BotID, 10);

  /* 6.3 租约期内 Bot 20 并发抢占 -> 必返 DM_BUSY(-100005) */
  stReq.i64BotID = 20;
  stReq.i64TurnID = 202;
  stReq.i64NowMs = i64T0 + 5000LL;
  T_EQ_INT(bf_biz_tool_cua_action_db(pstDb, &stReq, &i64AuditID), DM_BUSY);

  /* 6.4 AUD-15 红线：MOBILE 角色调用 tool.cu.lease.release(5665) 必返 DM_PERM(-100008) 且不释放租约
   */
  T_EQ_INT(bf_biz_tool_cua_lease_release(DM_ROLE_MOBILE, DM_TRUE, 0), DM_PERM);
  T_EQ_INT(bf_biz_tool_cua_lease_status(i64T0 + 6000LL, &stLease), DM_OK);
  T_EQ_INT(stLease.bHeld, DM_TRUE);
  T_EQ_INT(stLease.i64BotID, 10);

  /* 桌面 UI / CLI 角色强释放成功 */
  T_EQ_INT(bf_biz_tool_cua_lease_release(DM_ROLE_CLI, DM_TRUE, 0), DM_OK);
  T_EQ_INT(bf_biz_tool_cua_lease_status(i64T0 + 7000LL, &stLease), DM_OK);
  T_EQ_INT(stLease.bHeld, DM_FALSE);

  /* 释放后 Bot 20 可成功获取，且 15s 后自然过期 */
  stReq.i64NowMs = i64T0 + 7000LL;
  T_EQ_INT(bf_biz_tool_cua_action_db(pstDb, &stReq, &i64AuditID), DM_OK);
  T_EQ_INT(bf_biz_tool_cua_lease_status(i64T0 + 7000LL + BF_CUA_LEASE_TTL_MS + 1LL, &stLease),
           DM_OK);
  T_EQ_INT(stLease.bHeld, DM_FALSE);

  /* 审计表查询（4 条记录：user_active / ok / busy / ok） */
  T_EQ_INT(bf_biz_tool_cua_audit_list_db(pstDb, 2, 50u, astAudits, 8u, &u32AuditCnt), DM_OK);
  T_EQ_INT(u32AuditCnt, 4);

  (void)printf("[PASS] test_cua_yield_lease_and_aud15\n");
}

static int g_iCuaHookCalls = 0;
static char g_acLastCuaAction[32] = "";
static char g_acLastCuaChan[32] = "";
static bool_t g_bLastCuaNorm = DM_FALSE;
static double g_dLastCuaNormX = 0.0;
static double g_dLastCuaNormY = 0.0;

static int mock_cua_exec_hook(dm_in const bf_tool_cua_action_req_st *pstReq, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL != pstReq)
  {
    (void)snprintf(g_acLastCuaAction, sizeof(g_acLastCuaAction), "%s",
                   (NULL != pstReq->pcAction) ? pstReq->pcAction : "");
    (void)snprintf(g_acLastCuaChan, sizeof(g_acLastCuaChan), "%s",
                   (NULL != pstReq->pcChannelKind) ? pstReq->pcChannelKind : "");
    g_bLastCuaNorm = pstReq->bNormCoord;
    g_dLastCuaNormX = pstReq->dNormX;
    g_dLastCuaNormY = pstReq->dNormY;
  }
  g_iCuaHookCalls++;
  return DM_OK;
}

static void test_w3_bf523_and_bf532_tool_unit(dm_db_st *pstDb, const char *pcRepoDir)
{
  bf_tool_cua_action_req_st stReq;
  bf_cua_lease_st stLease;
  bf_tool_cu_audit_item_st astAud[16];
  uint32 u32AudCnt = 0u;
  int64 i64AudID = 0;
  char acUntrackedDir[512];
  char acUntrackedFile[512];
  bf_tool_git_status_st stGitSt;
  bool_t bFoundStaged = DM_FALSE;
  uint32 u32I = 0u;

  /* 1. BF-523: Bot 101 持 15s 租约 + 本机活跃(100ms<2s) -> human_takeover(bot_id=0) 免让权且清空
   * Bot 租约 */
  bf_biz_tool_cua_set_takeover_paused(DM_FALSE);
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = 7;
  stReq.i64BotID = 101;
  stReq.i64TurnID = 501;
  stReq.pcAction = "click";
  stReq.pcChannelKind = "local";
  stReq.i64NowMs = 1765001000000LL;
  stReq.i64HumanIdleMs = 5000;
  T_EQ_INT(bf_biz_tool_cua_action_db(pstDb, &stReq, &i64AudID), DM_OK);
  T_EQ_INT(bf_biz_tool_cua_lease_status(1765001001000LL, &stLease), DM_OK);
  T_EQ_INT(stLease.bHeld, DM_TRUE);
  T_EQ_INT(stLease.i64BotID, 101);

  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = 7;
  stReq.i64BotID = 0;
  stReq.pcAction = "rclick";
  stReq.pcChannelKind = "human_takeover";
  stReq.bNormCoord = DM_TRUE;
  stReq.dNormX = 0.5;
  stReq.dNormY = 0.25;
  stReq.i64NowMs = 1765001002000LL;
  stReq.i64HumanIdleMs = 100; /* <2000ms，human_takeover 必须放行 */
  T_EQ_INT(bf_biz_tool_cua_action_db(pstDb, &stReq, &i64AudID), DM_OK);
  T_CHECK(i64AudID > 0);

  T_EQ_INT(bf_biz_tool_cua_lease_status(1765001002500LL, &stLease), DM_OK);
  T_EQ_INT(stLease.bHeld, DM_FALSE);
  T_EQ_INT(stLease.i64BotID, 0);
  T_EQ_INT(stLease.i64ProjID, 0);
  T_EQ_INT(stLease.i64TurnID, 0);
  T_EQ_INT(stLease.i64ExpireMs, 0);

  T_EQ_INT(bf_biz_tool_cua_audit_list_db(pstDb, 7, 16u, astAud, 16u, &u32AudCnt), DM_OK);
  T_CHECK(u32AudCnt >= 2u);
  T_CHECK(0 == strcmp(astAud[0].acChannelKind, "human_takeover"));
  T_CHECK(0 == strcmp(astAud[0].acStatus, "ok"));

  /* 2. BF-523: bTakeoverPaused 置位拦截 Bot 与 human_takeover，复位后恢复 */
  bf_biz_tool_cua_set_takeover_paused(DM_TRUE);
  T_EQ_INT(bf_biz_tool_cua_action_db(pstDb, &stReq, &i64AudID), BF_TOOL_E_TAKEOVER_ACTIVE);
  stReq.pcChannelKind = "local";
  stReq.i64BotID = 101;
  stReq.i64HumanIdleMs = 5000;
  T_EQ_INT(bf_biz_tool_cua_action_db(pstDb, &stReq, &i64AudID), BF_TOOL_E_TAKEOVER_ACTIVE);

  bf_biz_tool_cua_set_takeover_paused(DM_FALSE);
  T_EQ_INT(bf_biz_tool_cua_action_db(pstDb, &stReq, &i64AudID), DM_OK);
  T_EQ_INT(bf_biz_tool_cua_lease_release(DM_ROLE_UI, DM_TRUE, 0), DM_OK);

  /* 3. BF-532 #2: git add -- <rel_path> 合法未跟踪文件暂存 + 6 类恶意路径拦截（独立临时仓库防污染）
   */
  {
    char acW3Repo[256];
    const char *apcInit[] = {"init", NULL};
    (void)pcRepoDir;
    make_temp_dir("w3repo", acW3Repo, sizeof(acW3Repo));
    run_git_setup_cmd(acW3Repo, apcInit);

    T_EQ_INT(bf_biz_tool_git_stage_file(acW3Repo, ""), DM_INVALID);
    T_EQ_INT(bf_biz_tool_git_stage_file(acW3Repo, "/etc/passwd"), DM_INVALID);
    T_EQ_INT(bf_biz_tool_git_stage_file(acW3Repo, "../evil.txt"), DM_INVALID);
    T_EQ_INT(bf_biz_tool_git_stage_file(acW3Repo, "-u"), DM_INVALID);
    T_EQ_INT(bf_biz_tool_git_stage_file(acW3Repo, ".git/config"), DM_INVALID);
    T_EQ_INT(bf_biz_tool_git_stage_file(acW3Repo, "a\\b.txt"), DM_INVALID);

    (void)snprintf(acUntrackedDir, sizeof(acUntrackedDir), "%s/docs", acW3Repo);
    T_EQ_INT(dm_fs_mkdir_p(acUntrackedDir, 0700), DM_OK);
    (void)snprintf(acUntrackedFile, sizeof(acUntrackedFile), "%s/docs/new_note.md", acW3Repo);
    T_EQ_INT(dm_fs_write_atomic(acUntrackedFile, "# W3 untracked\n", 15u, 0600), DM_OK);
    T_EQ_INT(bf_biz_tool_git_stage_file(acW3Repo, "docs/new_note.md"), DM_OK);

    memset(&stGitSt, 0, sizeof(stGitSt));
    T_EQ_INT(bf_biz_tool_git_status(acW3Repo, &stGitSt), DM_OK);
    for (u32I = 0u; u32I < stGitSt.u32FileCount; u32I++)
    {
      if ((0 == strcmp(stGitSt.pastFiles[u32I].acPath, "docs/new_note.md")) &&
          ('A' == stGitSt.pastFiles[u32I].acXY[0]))
      {
        bFoundStaged = DM_TRUE;
      }
    }
    bf_biz_tool_git_status_free(&stGitSt);
    T_CHECK(DM_TRUE == bFoundStaged);
    (void)dm_fs_rm_rf(acW3Repo);
  }
  (void)printf("[PASS] test_w3_bf523_and_bf532_tool_unit\n");
}

static void test_bf609_win_backslash_path_regression(const char *pcWorkDir)
{
  char acResolved[512];
  char acWinWork[512];
  char acWinPath[640];
  size_t uI = 0u;

  /* 1. 工作区内带反斜杠的相对路径（已落盘 & 未落盘父目录回退）必须放行 */
  T_EQ_INT(bf_biz_tool_check_workspace_path(pcWorkDir, ".botflow\\attachments\\fresh_1min.bin",
                                            acResolved, sizeof(acResolved)),
           DM_OK);
  T_CHECK(NULL != strstr(acResolved, "/fresh_1min.bin"));
  T_EQ_INT(bf_biz_tool_check_workspace_path(pcWorkDir, ".botflow\\pending_draft.txt", acResolved,
                                            sizeof(acResolved)),
           DM_OK);
  T_CHECK(NULL != strstr(acResolved, "/pending_draft.txt"));

  /* 2. Windows 原生盘符反斜杠绝对路径（已落盘 & 未落盘）在 Windows 宿主下必须放行 */
  if (':' == pcWorkDir[1])
  {
    (void)snprintf(acWinWork, sizeof(acWinWork), "%s", pcWorkDir);
    for (uI = 0u; '\0' != acWinWork[uI]; uI++)
    {
      if ('/' == acWinWork[uI])
      {
        acWinWork[uI] = '\\';
      }
    }
    (void)snprintf(acWinPath, sizeof(acWinPath), "%s\\main_src.c", acWinWork);
    T_EQ_INT(bf_biz_tool_check_workspace_path(acWinWork, acWinPath, acResolved, sizeof(acResolved)),
             DM_OK);
    T_CHECK(NULL != strstr(acResolved, "/main_src.c"));

    (void)snprintf(acWinPath, sizeof(acWinPath), "%s\\new_not_created.txt", acWinWork);
    T_EQ_INT(bf_biz_tool_check_workspace_path(acWinWork, acWinPath, acResolved, sizeof(acResolved)),
             DM_OK);
    T_CHECK(NULL != strstr(acResolved, "/new_not_created.txt"));

    (void)snprintf(acWinPath, sizeof(acWinPath), "%s\\..\\secret.txt", acWinWork);
    T_EQ_INT(bf_biz_tool_check_workspace_path(acWinWork, acWinPath, acResolved, sizeof(acResolved)),
             BF_TOOL_E_PATH_ESCAPE);
  }

  /* 3. 反斜杠穿越、UNC 路径、设备路径、前导反斜杠、盘符相对路径与编码逃逸必须严格拦截 */
  T_EQ_INT(bf_biz_tool_check_workspace_path(pcWorkDir, "D:\\repo\\..\\secret.txt", acResolved,
                                            sizeof(acResolved)),
           BF_TOOL_E_PATH_ESCAPE);
  T_EQ_INT(
      bf_biz_tool_check_workspace_path(pcWorkDir, "..\\secret", acResolved, sizeof(acResolved)),
      BF_TOOL_E_PATH_ESCAPE);
  T_EQ_INT(bf_biz_tool_check_workspace_path(pcWorkDir, "sub\\..\\..\\secret", acResolved,
                                            sizeof(acResolved)),
           BF_TOOL_E_PATH_ESCAPE);
  T_EQ_INT(bf_biz_tool_check_workspace_path(pcWorkDir, "\\\\server\\share\\file", acResolved,
                                            sizeof(acResolved)),
           BF_TOOL_E_PATH_ESCAPE);
  T_EQ_INT(bf_biz_tool_check_workspace_path(pcWorkDir, "//server/share/file", acResolved,
                                            sizeof(acResolved)),
           BF_TOOL_E_PATH_ESCAPE);
  T_EQ_INT(bf_biz_tool_check_workspace_path(pcWorkDir, "\\\\?\\C:\\Windows\\win.ini", acResolved,
                                            sizeof(acResolved)),
           BF_TOOL_E_PATH_ESCAPE);
  T_EQ_INT(bf_biz_tool_check_workspace_path(pcWorkDir, "\\Windows\\win.ini", acResolved,
                                            sizeof(acResolved)),
           BF_TOOL_E_PATH_ESCAPE);
  T_EQ_INT(bf_biz_tool_check_workspace_path(pcWorkDir, "C:foo.txt", acResolved, sizeof(acResolved)),
           BF_TOOL_E_PATH_ESCAPE);
  T_EQ_INT(bf_biz_tool_check_workspace_path(pcWorkDir, "D:", acResolved, sizeof(acResolved)),
           BF_TOOL_E_PATH_ESCAPE);
  T_EQ_INT(
      bf_biz_tool_check_workspace_path(pcWorkDir, "..%5csecret", acResolved, sizeof(acResolved)),
      BF_TOOL_E_PATH_ESCAPE);

  (void)printf("[PASS] test_bf609_win_backslash_path_regression\n");
}

typedef struct cua_async_ctx
{
  int iPending;
  int iRc;
  int64 i64AuditID;
} cua_async_ctx_st;

static void on_cua_async_done(dm_in int iRc, dm_in int64 i64AuditID, dm_io void *pvUser)
{
  cua_async_ctx_st *pstC = (cua_async_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->i64AuditID = i64AuditID;
  pstC->iPending--;
}

static void test_p1_gap_be03_pty_secret_scrub(dm_in const char *pcWorkDir)
{
  bf_tool_term_open_req_st stReq;
  bf_tool_term_info_st stInfo;
  bf_tool_term_history_st stHist;
  const char *pcSec = "sk-pty-live-secret-998877";
  /* Base64("sk-pty-live-secret-998877") = "c2stcHR5LWxpdmUtc2VjcmV0LTk5ODg3Nw==" */
  const char *pcSecB64 = "c2stcHR5LWxpdmUtc2VjcmV0LTk5ODg3Nw==";
  const char *pcPrompt = "dev@box:~/ws$ ";
  char acEcho[256];
  size_t uI = 0u;
  uint32 u32S = 0u;

  /* Invalid term_id rejected fail-closed */
  T_EQ_INT(bf_biz_tool_term_register_secret(999999u, pcSec, strlen(pcSec)), DM_NOT_FOUND);

  memset(&stReq, 0, sizeof(stReq));
  memset(&stInfo, 0, sizeof(stInfo));
  stReq.i64ProjID = 42;
  stReq.pcProgram = "@shell";
  stReq.pcCwd = pcWorkDir;
  stReq.u16Cols = 100u;
  stReq.u16Rows = 24u;
  stReq.bPty = DM_TRUE;
  if (DM_OK != bf_biz_tool_term_open(&stReq, &stInfo))
  {
    return;
  }

  T_EQ_INT(bf_biz_tool_term_register_secret(stInfo.u32TermID, pcSec, strlen(pcSec)), DM_OK);

  /* 1. Prompt emits immediately with zero holdback */
  T_EQ_INT(bf_biz_tool_term_feed_output(stInfo.u32TermID, (const uint8 *)pcPrompt,
                                        (uint32)strlen(pcPrompt)),
           DM_OK);
  T_EQ_INT(bf_biz_tool_term_history(stInfo.u32TermID, 0u, &stHist), DM_OK);
  T_CHECK((NULL != stHist.pcRawRing) && (NULL != strstr(stHist.pcRawRing, pcPrompt)));
  bf_biz_tool_term_history_free(&stHist);

  /* 2. 1-byte split-chunk echo of raw + Base64 secret scrubbed across raw_ring & clean_cmds */
  (void)snprintf(acEcho, sizeof(acEcho), "echo %s %s\n", pcSec, pcSecB64);
  for (uI = 0u; uI < strlen(acEcho); uI++)
  {
    T_EQ_INT(bf_biz_tool_term_feed_output(stInfo.u32TermID, (const uint8 *)(acEcho + uI), 1u),
             DM_OK);
  }
  T_EQ_INT(bf_biz_tool_term_history(stInfo.u32TermID, 0u, &stHist), DM_OK);
  T_CHECK(NULL != stHist.pcRawRing);
  T_CHECK(NULL == strstr(stHist.pcRawRing, pcSec));
  T_CHECK(NULL == strstr(stHist.pcRawRing, pcSecB64));
  T_CHECK(NULL != strstr(stHist.pcRawRing, "[REDACTED_VAULT_SECRET]"));
  for (u32S = 0u; u32S < stHist.u32CleanCmdCount; u32S++)
  {
    T_CHECK(NULL == strstr(stHist.aacCleanCmds[u32S], pcSec));
    T_CHECK(NULL == strstr(stHist.aacCleanCmds[u32S], pcSecB64));
  }
  bf_biz_tool_term_history_free(&stHist);

  /* 3. Register 20 secrets (> BF_TERM_SECRET_RING_MAX=16) verifying ring eviction & 0B leak */
  for (u32S = 0u; u32S < 20u; u32S++)
  {
    char acRotSec[64];
    (void)snprintf(acRotSec, sizeof(acRotSec), "rot_secret_token_%02u_xyz", (unsigned)u32S);
    T_EQ_INT(bf_biz_tool_term_register_secret(stInfo.u32TermID, acRotSec, strlen(acRotSec)), DM_OK);
  }
  {
    const char *pcLast = "echo rot_secret_token_19_xyz\n";
    T_EQ_INT(bf_biz_tool_term_feed_output(stInfo.u32TermID, (const uint8 *)pcLast,
                                          (uint32)strlen(pcLast)),
             DM_OK);
    T_EQ_INT(bf_biz_tool_term_history(stInfo.u32TermID, 0u, &stHist), DM_OK);
    T_CHECK((NULL != stHist.pcRawRing) &&
            (NULL == strstr(stHist.pcRawRing, "rot_secret_token_19_xyz")));
    bf_biz_tool_term_history_free(&stHist);
  }

  T_EQ_INT(bf_biz_tool_term_close(stInfo.u32TermID), DM_OK);
  (void)printf("[PASS] GAP-BE-03 per-PTY secret scrubbing ring, split-chunk & 0B leak\n");
}

int main(void)
{
  char acDataDir[256];
  char acWorkDir[256];
  char acRepoDir[256];
  char acDbPath[512];
  bf_svc_proc_opt_st stProcOpt;
  bf_biz_tool_opt_st stToolOpt;
  bf_tool_diag_snapshot_st stSnap;
  dm_db_st *pstDb = NULL;

  dm_mem_tag_init();
  make_temp_dir("data", acDataDir, sizeof(acDataDir));
  make_temp_dir("work", acWorkDir, sizeof(acWorkDir));
  make_temp_dir("repo", acRepoDir, sizeof(acRepoDir));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow_tool.db", acDataDir);

  memset(&stProcOpt, 0, sizeof(stProcOpt));
  stProcOpt.pcDataDir = acDataDir;
  T_EQ_INT(bf_svc_proc_init(&stProcOpt), DM_OK);

  dm_set_init_phase(DM_TRUE);
  T_EQ_INT(dm_db_open(acDbPath), DM_OK);
  pstDb = dm_db_init_handle();
  T_CHECK(NULL != pstDb);

  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDataDir;
  stToolOpt.pfExecCua = mock_cua_exec_hook;
  T_EQ_INT(bf_biz_tool_init(&stToolOpt), DM_OK);

  test_migration_6_tables(pstDb);
  test_browser_acl_locks_and_redaction(pstDb);
  test_pty_term_ring_and_osc133(acWorkDir);
  test_git_security_exec_and_review(pstDb, acRepoDir);
  test_attachments_policy_cleanup_and_tokens(pstDb, acWorkDir);
  test_bf609_win_backslash_path_regression(acWorkDir);
  /* 回归：托管附件目录 (<dataDir>/attachments) 独立于项目 work_dir 时，
   * save_attachment_blob -> attach_add_db -> preview_token_issue -> preview_consume 全链路通过，
   * 且越界路径（/etc/hosts 及 .. 逃逸）仍严格拒返 BF_TOOL_E_PATH_ESCAPE。 */
  {
    static const uint8 s_au8Png[8] = {0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    bf_tool_attach_save_req_st stSaveReq;
    bf_tool_attach_save_res_st stSaveRes;
    bf_tool_attach_add_st stAddReq;
    bf_tool_preview_token_st stTok;
    char acConsumedPath[1024];
    char acEscapePath[1024];
    uint32 u32RemUses = 0u;
    int64 i64AttachID = 0;

    memset(&stSaveReq, 0, sizeof(stSaveReq));
    memset(&stSaveRes, 0, sizeof(stSaveRes));
    stSaveReq.pcFileName = "ui_upload_demo.png";
    stSaveReq.pcMimeType = "image/png";
    stSaveReq.pu8Raw = s_au8Png;
    stSaveReq.uRawLen = sizeof(s_au8Png);
    T_EQ_INT(bf_biz_tool_save_attachment_blob(&stSaveReq, &stSaveRes), DM_OK);
    T_CHECK(NULL != strstr(stSaveRes.acPath, "/attachments/"));

    memset(&stAddReq, 0, sizeof(stAddReq));
    stAddReq.i64ProjID = 9;
    stAddReq.i64BotID = 1;
    stAddReq.pcFilePath = stSaveRes.acPath;
    stAddReq.pcMimeType = "image/png";
    stAddReq.pcStorageMode = "managed";
    T_EQ_INT(bf_biz_tool_attach_add_db(pstDb, acWorkDir, &stAddReq, &i64AttachID), DM_OK);
    T_CHECK(i64AttachID > 0);

    memset(&stTok, 0, sizeof(stTok));
    T_EQ_INT(bf_biz_tool_file_preview_token_issue(acWorkDir, 9, stSaveRes.acPath, 1765000800000LL,
                                                  &stTok),
             DM_OK);
    T_CHECK('\0' != stTok.acToken[0]);

    memset(acConsumedPath, 0, sizeof(acConsumedPath));
    T_EQ_INT(bf_biz_tool_file_preview_token_consume(stTok.acToken, 1765000801000LL, acConsumedPath,
                                                    sizeof(acConsumedPath), &u32RemUses),
             DM_OK);
    T_CHECK(0 == strcmp(acConsumedPath, stSaveRes.acPath));
    T_EQ_INT(u32RemUses, BF_PREVIEW_TOKEN_MAX_USES - 1u);

    /* 越界绝对路径 /etc/hosts 与托管目录 .. 逃逸仍被严格拒绝 */
    stAddReq.pcFilePath = "/etc/hosts";
    T_EQ_INT(bf_biz_tool_attach_add_db(pstDb, acWorkDir, &stAddReq, &i64AttachID),
             BF_TOOL_E_PATH_ESCAPE);
    T_EQ_INT(
        bf_biz_tool_file_preview_token_issue(acWorkDir, 9, "/etc/hosts", 1765000800000LL, &stTok),
        BF_TOOL_E_PATH_ESCAPE);
    (void)snprintf(acEscapePath, sizeof(acEscapePath), "%s/attachments/../botflow.db", acDataDir);
    stAddReq.pcFilePath = acEscapePath;
    T_EQ_INT(bf_biz_tool_attach_add_db(pstDb, acWorkDir, &stAddReq, &i64AttachID),
             BF_TOOL_E_PATH_ESCAPE);
    T_EQ_INT(
        bf_biz_tool_file_preview_token_issue(acWorkDir, 9, acEscapePath, 1765000800000LL, &stTok),
        BF_TOOL_E_PATH_ESCAPE);
  }
  test_cua_yield_lease_and_aud15(pstDb);
  test_w3_bf523_and_bf532_tool_unit(pstDb, acRepoDir);
  /* P2-4 回归：bf_biz_tool_cua_action_db 绝不在 DB 线程内同步调用 pfExecCua */
  T_EQ_INT(g_iCuaHookCalls, 0);

  T_EQ_INT(bf_biz_tool_diag_snapshot(0, &stSnap), DM_OK);
  T_EQ_INT(stSnap.i32RetentionDays, 30);

  /* 进入运行态主循环线程，验证 P1-5 主循环同步 Git 拦截 + 异步 dm_queue_work + P2-4 CUA 非 DB
   * 线程执行 */
  dm_set_init_phase(DM_FALSE);
  dm_set_loop_thread();
  test_p1_gap_be03_pty_secret_scrub(acWorkDir);
  test_git_async_and_loop_guard(acRepoDir);
  {
    bf_tool_cua_action_req_st stExecReq;
    cua_async_ctx_st stCuaCtx;
    memset(&stExecReq, 0, sizeof(stExecReq));
    stExecReq.i64ProjID = 2;
    stExecReq.i64BotID = 30;
    stExecReq.i64TurnID = 303;
    stExecReq.pcAction = "shot";
    stExecReq.pcTargetDesc = "Main Window";
    stExecReq.i64NowMs = 1765000900000LL;
    stExecReq.i64HumanIdleMs = 5000;
    memset(&stCuaCtx, 0, sizeof(stCuaCtx));
    stCuaCtx.iPending = 1;
    T_EQ_INT(bf_biz_tool_cua_execute(&stExecReq, on_cua_async_done, &stCuaCtx), DM_OK);
    T_EQ_INT(g_iCuaHookCalls, 1);
    while (stCuaCtx.iPending > 0)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    T_EQ_INT(stCuaCtx.iRc, DM_OK);
    T_CHECK(stCuaCtx.i64AuditID > 0);
  }

  bf_biz_tool_fini();
  dm_db_close();
  bf_svc_proc_fini();

  /* 排空默认事件循环的残余异步句柄关闭回调并关闭默认循环 */
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_loop_close(dm_default_loop());

  (void)dm_fs_rm_rf(acDataDir);
  (void)dm_fs_rm_rf(acWorkDir);
  (void)dm_fs_rm_rf(acRepoDir);

  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
  }
  T_EQ_INT(dm_mem_leaked_bytes(), 0);
  (void)printf("[PASS] test_biz_tool ALL PASSED (0 leaked bytes)\n");
  return 0;
}
