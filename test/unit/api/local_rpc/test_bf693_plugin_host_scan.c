/**
 ******************************************************************************
 * @file    test_bf693_plugin_host_scan.c
 * @brief   BF-693 + SWEEP-BE-04 回归单测：
 *          - TC-BF693-01: SWEEP-BE-04 已登记外部 file_attach 预览回退 + 未登记外部路径硬拦 -206002
 *          - TC-BF693-02: 5730/5731/5732 插件发现、安全拒收、plugin-config.json 持久化与票据吊销
 *          - TC-BF693-03: 真实 HTTP /plugin/ 静态资源、302、OPTIONS、403 越权/symlink 拦截与 <512B
 * 响应头
 *          - TC-BF693-04: 真实 127.0.0.1 回环反向代理（dao serve 协议：哨兵注入/0 令牌泄露/上游真
 *                         X-Dao-Token + X-Dao-Post + 剥离外来 Origin/chunked 解码/HEAD 零正文放行）
 *          - TC-BF693-05: 5733 主设备真实 MCP/Skill 扫描去重与强制敏感脱敏 + 0B 内存泄漏
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/tool/bf_biz_tool_host_scan.h"
#include "biz/tool/bf_biz_tool_plugin.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define B_CHECK(cond)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define B_CHECK_EQ(a, b)                                                                           \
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

typedef struct rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[8192];
} rpc_cap_st;

static void on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  rpc_cap_st *pstC = (rpc_cap_st *)pvU;
  size_t uCopy = (uLen < (sizeof(pstC->acJson) - 1u)) ? uLen : (sizeof(pstC->acJson) - 1u);
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
    memcpy(pstC->acJson, pcJson, uCopy);
  pstC->acJson[uCopy] = '\0';
  pstC->bDone = DM_TRUE;
}

static void run_rpc(dm_in uint32 u32Role, dm_in uint32 u32LinkID, dm_in const char *pcReq,
                    dm_out rpc_cap_st *pstCap)
{
  int iLim = 0;
  memset(pstCap, 0, sizeof(*pstCap));
  (void)bf_api_local_rpc_dispatch_async(u32Role, 0u, u32LinkID, pcReq, strlen(pcReq), on_rpc_done,
                                        pstCap);
  while ((DM_FALSE == pstCap->bDone) && (iLim < 5000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  B_CHECK(DM_TRUE == pstCap->bDone);
}

static void drain_loop(void)
{
  int i = 0;
  for (i = 0; i < 64; i++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void write_text_file(dm_in const char *pcPath, dm_in const char *pcText)
{
  B_CHECK_EQ(dm_fs_write_atomic(pcPath, pcText, strlen(pcText), 0600), DM_OK);
}

typedef struct sql_job
{
  const char *pcSql;
  int iPending;
} sql_job_st;

static int sql_exec_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  return dm_db_exec(pstDb, ((sql_job_st *)pvU)->pcSql);
}

static void sql_exec_done(dm_in int iRc, dm_io void *pvU)
{
  B_CHECK_EQ(iRc, DM_OK);
  ((sql_job_st *)pvU)->iPending--;
}

static void exec_sql(dm_in const char *pcSql)
{
  sql_job_st stJ = {pcSql, 1};
  B_CHECK_EQ(dm_db_submit(sql_exec_fn, sql_exec_done, &stJ), DM_OK);
  while (stJ.iPending > 0)
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
}

static void free_handle_cb(dm_io dm_handle_st *pstH)
{
  dm_free_tag(pstH);
}

static uint16 alloc_ephemeral_port(void)
{
  dm_tcp_st *pstT = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(*pstT), DM_MEM_TAG_SCENARIO);
  struct sockaddr_in stBind;
  struct sockaddr_storage stGot;
  int iLen = (int)sizeof(stGot);
  uint16 u16Port = 0u;

  B_CHECK(NULL != pstT);
  B_CHECK_EQ(dm_tcp_init(dm_default_loop(), pstT), 0);
  B_CHECK_EQ(dm_ip4_addr("127.0.0.1", 0, &stBind), 0);
  B_CHECK_EQ(dm_tcp_bind(pstT, (const struct sockaddr *)&stBind, 0u), 0);
  B_CHECK_EQ(dm_tcp_getsockname(pstT, (struct sockaddr *)&stGot, &iLen), 0);
  u16Port = ntohs(((const struct sockaddr_in *)&stGot)->sin_port);
  dm_close((dm_handle_st *)pstT, free_handle_cb);
  drain_loop();
  B_CHECK(u16Port > 0u);
  return u16Port;
}

/* ==================== Raw Loopback HTTP Client Helper ==================== */
typedef struct raw_http_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWr;
  const char *pcReq;
  size_t uReqLen;
  char acResp[16384];
  size_t uRespLen;
  bool_t bDone;
  bool_t bClosed;
} raw_http_cli_st;

static void cli_on_close(dm_io dm_handle_st *pstH)
{
  raw_http_cli_st *pstC = (raw_http_cli_st *)pstH->data;
  pstC->bClosed = DM_TRUE;
}

static void cli_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  pstB->base = (char *)dm_malloc_tag(4096u, DM_MEM_TAG_SCENARIO);
  pstB->len = (NULL != pstB->base) ? 4096u : 0u;
}

static void cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nR, dm_in const dm_buf_st *pstB)
{
  raw_http_cli_st *pstC = (raw_http_cli_st *)pstS->data;
  if (nR > 0)
  {
    size_t uAvail = sizeof(pstC->acResp) - 1u - pstC->uRespLen;
    size_t uCp = ((size_t)nR < uAvail) ? (size_t)nR : uAvail;
    if (uCp > 0u)
    {
      memcpy(pstC->acResp + pstC->uRespLen, pstB->base, uCp);
      pstC->uRespLen += uCp;
      pstC->acResp[pstC->uRespLen] = '\0';
    }
  }
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
  if (nR < 0)
  {
    pstC->bDone = DM_TRUE;
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
      dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
  }
}

static void cli_on_wr(dm_io dm_write_st *pstReq, dm_in int iSt)
{
  (void)pstReq;
  B_CHECK_EQ(iSt, 0);
}

static void cli_on_conn(dm_io dm_connect_st *pstConn, dm_in int iSt)
{
  raw_http_cli_st *pstC = container_of(pstConn, raw_http_cli_st, stConn);
  dm_buf_st stB;
  B_CHECK_EQ(iSt, 0);
  B_CHECK_EQ(dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read), 0);
  stB = dm_buf_init((char *)pstC->pcReq, (unsigned int)pstC->uReqLen);
  B_CHECK_EQ(dm_write(&pstC->stWr, (dm_stream_st *)&pstC->stTcp, &stB, 1u, cli_on_wr), 0);
}

static void http_roundtrip(dm_in uint16 u16Port, dm_in const char *pcRawReq, dm_out char *pcRespOut,
                           dm_in size_t uRespCap)
{
  raw_http_cli_st stC;
  struct sockaddr_in stAddr;
  int iLim = 0;

  memset(&stC, 0, sizeof(stC));
  stC.pcReq = pcRawReq;
  stC.uReqLen = strlen(pcRawReq);
  B_CHECK_EQ(dm_tcp_init(dm_default_loop(), &stC.stTcp), 0);
  stC.stTcp.data = &stC;
  B_CHECK_EQ(dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr), 0);
  B_CHECK_EQ(dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, cli_on_conn),
             0);
  while (((DM_FALSE == stC.bDone) || (DM_FALSE == stC.bClosed)) && (iLim < 5000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  B_CHECK(DM_TRUE == stC.bDone);
  B_CHECK(DM_TRUE == stC.bClosed);
  bf_str_copy(pcRespOut, uRespCap, stC.acResp);
}

/* ==================== Ephemeral Mock Upstream `dao serve` Server ==================== */
typedef struct mock_dao_conn
{
  dm_tcp_st stTcp;
  dm_write_st stWr;
  char acBuf[8192];
  size_t uLen;
  bool_t bReplied;
  bool_t bKeepOpen;
  char *pcOut;
} mock_dao_conn_st;

static char g_acMockLastPostReq[4096];
static dm_tcp_st g_stMockSrv;
static bool_t g_bMockSrvClosed = DM_FALSE;

static void mock_srv_closed(dm_io dm_handle_st *pstH)
{
  (void)pstH;
  g_bMockSrvClosed = DM_TRUE;
}

static void mock_conn_closed(dm_io dm_handle_st *pstH)
{
  mock_dao_conn_st *pstC = (mock_dao_conn_st *)pstH->data;
  if (NULL != pstC->pcOut)
    dm_free_tag(pstC->pcOut);
  dm_free_tag(pstC);
}

static void mock_conn_wr_done(dm_io dm_write_st *pstW, dm_in int iSt)
{
  mock_dao_conn_st *pstC = container_of(pstW, mock_dao_conn_st, stWr);
  (void)iSt;
  if (!pstC->bKeepOpen && !dm_is_closing((dm_handle_st *)&pstC->stTcp))
    dm_close((dm_handle_st *)&pstC->stTcp, mock_conn_closed);
}

static void mock_conn_read(dm_io dm_stream_st *pstS, dm_in ssize_t nR, dm_in const dm_buf_st *pstB)
{
  mock_dao_conn_st *pstC = (mock_dao_conn_st *)pstS->data;
  if (nR > 0)
  {
    size_t uAv = sizeof(pstC->acBuf) - 1u - pstC->uLen;
    size_t uCp = ((size_t)nR < uAv) ? (size_t)nR : uAv;
    if (uCp > 0u)
    {
      memcpy(pstC->acBuf + pstC->uLen, pstB->base, uCp);
      pstC->uLen += uCp;
      pstC->acBuf[pstC->uLen] = '\0';
    }
  }
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
  if (nR < 0)
  {
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
      dm_close((dm_handle_st *)&pstC->stTcp, mock_conn_closed);
    return;
  }
  if (!pstC->bReplied && (NULL != strstr(pstC->acBuf, "\r\n\r\n")))
  {
    const char *pcResp = NULL;
    dm_buf_st stOut;
    if (0 == strncmp(pstC->acBuf, "POST /api/bootstrap", 19u))
    {
      if (NULL == strstr(pstC->acBuf, "{\"a\":1}"))
        return;
      bf_str_copy(g_acMockLastPostReq, sizeof(g_acMockLastPostReq), pstC->acBuf);
      pcResp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
               "Content-Length: 14\r\nConnection: close\r\n\r\n{\"boot\":\"ok!\"}";
    }
    else if (0 == strncmp(pstC->acBuf, "GET /chunked", 12u))
    {
      pcResp = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
               "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
               "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
    }
    else if (0 == strncmp(pstC->acBuf, "HEAD /big", 9u))
    {
      pstC->bKeepOpen = DM_TRUE;
      pcResp = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 4096\r\n\r\n";
    }
    else
    {
      pcResp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
               "Connection: close\r\n\r\n<html><head></head><body>dao-ok</body></html>";
    }
    pstC->bReplied = DM_TRUE;
    pstC->pcOut = (char *)dm_malloc_tag(strlen(pcResp) + 1u, DM_MEM_TAG_SCENARIO);
    B_CHECK(NULL != pstC->pcOut);
    memcpy(pstC->pcOut, pcResp, strlen(pcResp) + 1u);
    stOut = dm_buf_init(pstC->pcOut, (unsigned int)strlen(pcResp));
    (void)dm_write(&pstC->stWr, (dm_stream_st *)&pstC->stTcp, &stOut, 1u, mock_conn_wr_done);
  }
}

static void mock_on_conn(dm_io dm_stream_st *pstSrv, dm_in int iSt)
{
  mock_dao_conn_st *pstC = NULL;
  if (0 != iSt)
    return;
  pstC = (mock_dao_conn_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  B_CHECK(NULL != pstC);
  B_CHECK_EQ(dm_tcp_init(dm_default_loop(), &pstC->stTcp), 0);
  pstC->stTcp.data = pstC;
  if (0 != dm_accept(pstSrv, (dm_stream_st *)&pstC->stTcp))
  {
    dm_close((dm_handle_st *)&pstC->stTcp, mock_conn_closed);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, mock_conn_read);
}

static uint16 start_mock_dao_server(void)
{
  struct sockaddr_in stBind;
  struct sockaddr_storage stGot;
  int iLen = (int)sizeof(stGot);

  memset(&g_stMockSrv, 0, sizeof(g_stMockSrv));
  g_bMockSrvClosed = DM_FALSE;
  B_CHECK_EQ(dm_tcp_init(dm_default_loop(), &g_stMockSrv), 0);
  B_CHECK_EQ(dm_ip4_addr("127.0.0.1", 0, &stBind), 0);
  B_CHECK_EQ(dm_tcp_bind(&g_stMockSrv, (const struct sockaddr *)&stBind, 0u), 0);
  B_CHECK_EQ(dm_tcp_getsockname(&g_stMockSrv, (struct sockaddr *)&stGot, &iLen), 0);
  B_CHECK_EQ(dm_listen((dm_stream_st *)&g_stMockSrv, 16, mock_on_conn), 0);
  return ntohs(((const struct sockaddr_in *)&stGot)->sin_port);
}

/* ==================== Subtest 5: Host MCP/Skill Scan + Redaction ==================== */
static void test_tc_bf693_05_host_scan(dm_in const char *pcBaseDir)
{
  char acHome[544], acPath[700];
  bf_jbuf_st stOut;
  const char *pcJ = NULL;

  (void)snprintf(acHome, sizeof(acHome), "%s/fake_home", pcBaseDir);
  (void)snprintf(acPath, sizeof(acPath), "%s/.gemini/config/skills/my-skill", acHome);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/.codex/skills/my-skill-dup", acHome);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);

  (void)snprintf(acPath, sizeof(acPath), "%s/.gemini/config/mcp_config.json", acHome);
  write_text_file(acPath,
                  "{\"mcpServers\":{\"shared-mcp\":{\"command\":\"npx\",\"args\":[\"-y\",\"foo\"],"
                  "\"env\":{\"OPENAI_API_KEY\":\"sk-secret123456\",\"SAFE_MODE\":\"1\"}},"
                  "\"cua-driver\":{\"command\":\"/Applications/CuaDriverLocal.app/Contents/MacOS/"
                  "cua-driver-local\",\"args\":[\"mcp\"]}}}");

  (void)snprintf(acPath, sizeof(acPath), "%s/.codex/config.toml", acHome);
  write_text_file(acPath, "[mcp_servers.shared-mcp]\ncommand = \"codex-dup\"\n"
                          "[mcp_servers.cua-driver_a3df968b]\n"
                          "command = \"/Applications/CuaDriverLocal.app/Contents/MacOS/"
                          "cua-driver-local\"\n"
                          "args = [\"mcp\"]\n"
                          "[mcp_servers.codex-only]\nurl = \"https://mcp.example/sse\"\n"
                          "[mcp_servers.codex-only.http_headers]\n"
                          "AUTH_TOKEN = \"Bearer xyz-secret-999\"\n");

  (void)snprintf(acPath, sizeof(acPath), "%s/.claude.json", acHome);
  write_text_file(acPath, "{\"mcpServers\":{\"claude-mcp\":{\"command\":\"node\","
                          "\"args\":[\"--tok\",\"sk-arg-secret\"],"
                          "\"headers\":{\"X-API-Key\":\"secret-hdr\"}},"
                          "\"CUA-DRIVER\":{\"command\":\"/Applications/CuaDriverLocal.app/Contents/"
                          "MacOS/cua-driver-local\",\"args\":[\"mcp\"]}}}");

  (void)snprintf(acPath, sizeof(acPath), "%s/.gemini/config/skills/my-skill/SKILL.md", acHome);
  write_text_file(acPath, "---\nname: alpha-skill\ndescription: Alpha desc\n---\n# Ignored\n");

  (void)snprintf(acPath, sizeof(acPath), "%s/.codex/skills/my-skill-dup/SKILL.md", acHome);
  write_text_file(acPath, "---\nname: ALPHA-SKILL\ndescription: Dup desc\n---\n");

  bf__jbuf_init(&stOut, 1024u);
  B_CHECK_EQ(bf__rpc_host_scan_build_json(acHome, "all", &stOut), DM_OK);
  pcJ = stOut.pcBuf;
  B_CHECK(NULL != pcJ);
  /* Priority dedup: shared-mcp stays gemini, never overwritten by codex-dup */
  B_CHECK(NULL != strstr(pcJ, "\"name\":\"shared-mcp\",\"source\":\"gemini\""));
  B_CHECK(NULL == strstr(pcJ, "codex-dup"));
  /* BF-910: Identical cua-driver (command+args) across JSON/TOML/case collapses to 1 entry */
  B_CHECK(NULL != strstr(pcJ, "\"name\":\"cua-driver\",\"source\":\"gemini\""));
  B_CHECK(NULL == strstr(pcJ, "cua-driver_a3df968b"));
  B_CHECK(NULL == strstr(pcJ, "\"name\":\"CUA-DRIVER\""));
  /* Codex HTTP MCP + redacted_keys */
  B_CHECK(NULL !=
          strstr(pcJ, "\"name\":\"codex-only\",\"source\":\"codex\",\"transport\":\"http\""));
  B_CHECK(NULL != strstr(pcJ, "\"OPENAI_API_KEY\""));
  B_CHECK(NULL != strstr(pcJ, "\"AUTH_TOKEN\""));
  B_CHECK(NULL != strstr(pcJ, "\"X-API-Key\""));
  B_CHECK(NULL != strstr(pcJ, "[REDACTED]"));
  /* Skills dedup */
  B_CHECK(NULL != strstr(pcJ, "\"name\":\"alpha-skill\",\"source\":\"gemini\""));
  B_CHECK(NULL == strstr(pcJ, "Dup desc"));
  /* Mandatory secret redaction: ZERO plaintext secret values anywhere! */
  B_CHECK(NULL == strstr(pcJ, "sk-secret123456"));
  B_CHECK(NULL == strstr(pcJ, "xyz-secret-999"));
  B_CHECK(NULL == strstr(pcJ, "sk-arg-secret"));
  B_CHECK(NULL == strstr(pcJ, "secret-hdr"));
  bf__jbuf_fini(&stOut);
  printf("[PASS] TC-BF693-05 host MCP/Skill scan dedup & mandatory secret redaction\n");
}

static void test_tc_bf693_06_env_builder_long_path_and_zeroize(dm_in const char *pcHome)
{
  char *pcOrigPath = NULL, acOrigDao[512], acOrigSys[256], acOrigCom[256], acOrigApp[512];
  char acBigPath[1600], acBinDir[640], acBinFile[700], acResolved[700];
  char acMockDao[640], acMockDaoTi[680], acMockDaoCfg[720], acExpectDao[700];
  bool_t bHadPath = DM_FALSE, bHadDao = DM_FALSE, bHadSys = DM_FALSE;
  bool_t bHadCom = DM_FALSE, bHadApp = DM_FALSE;
  size_t uSz = 0u;
  bf__rpc_plugin_env_st stEnv;
  bool_t bSawHome = DM_FALSE, bSawPath = DM_FALSE, bSawDao = DM_FALSE, bSawSys = DM_FALSE;
  bool_t bSawCom = DM_FALSE, bSawApp = DM_FALSE;
  bool_t bSawTok = DM_FALSE, bSawBind = DM_FALSE, bSawPort = DM_FALSE;
  uint32 uI = 0u;

  uSz = 4096u;
  pcOrigPath = (char *)dm_malloc_tag(uSz, DM_MEM_TAG_SCENARIO);
  B_CHECK(NULL != pcOrigPath);
  if (0 == dm_os_getenv("PATH", pcOrigPath, &uSz))
    bHadPath = DM_TRUE;
  else if (uSz > 4096u)
  {
    char *pcBig = (char *)dm_realloc_tag(pcOrigPath, uSz);
    B_CHECK(NULL != pcBig);
    pcOrigPath = pcBig;
    if (0 == dm_os_getenv("PATH", pcOrigPath, &uSz))
      bHadPath = DM_TRUE;
  }
  uSz = sizeof(acOrigDao);
  if (0 == dm_os_getenv("DAO_ROOT", acOrigDao, &uSz))
    bHadDao = DM_TRUE;
  uSz = sizeof(acOrigSys);
  if (0 == dm_os_getenv("SystemRoot", acOrigSys, &uSz))
    bHadSys = DM_TRUE;
  uSz = sizeof(acOrigCom);
  if (0 == dm_os_getenv("COMSPEC", acOrigCom, &uSz))
    bHadCom = DM_TRUE;
  uSz = sizeof(acOrigApp);
  if (0 == dm_os_getenv("APPDATA", acOrigApp, &uSz))
    bHadApp = DM_TRUE;

  /* Construct >1024B PATH + real verified mock DAO_ROOT + Win/POSIX allowlisted vars */
  (void)snprintf(acMockDao, sizeof(acMockDao), "%s/mock_dao_root", pcHome);
  (void)snprintf(acMockDaoTi, sizeof(acMockDaoTi), "%s/ti", acMockDao);
  (void)snprintf(acMockDaoCfg, sizeof(acMockDaoCfg), "%s/config.toml", acMockDaoTi);
  B_CHECK_EQ(dm_fs_mkdir_p(acMockDaoTi, 0700), DM_OK);
  write_text_file(acMockDaoCfg, "version = 1\n");
  (void)snprintf(acExpectDao, sizeof(acExpectDao), "DAO_ROOT=%s", acMockDao);
  memset(acBigPath, 'p', 1400u);
  acBigPath[1400u] = '\0';
  B_CHECK_EQ(dm_os_setenv("PATH", acBigPath), 0);
  B_CHECK_EQ(dm_os_setenv("DAO_ROOT", acMockDao), 0);
  B_CHECK_EQ(dm_os_setenv("SystemRoot", "C:\\Windows"), 0);
  B_CHECK_EQ(dm_os_setenv("COMSPEC", "C:\\Windows\\System32\\cmd.exe"), 0);
  B_CHECK_EQ(dm_os_setenv("APPDATA", "C:\\Users\\mock\\AppData\\Roaming"), 0);
  B_CHECK_EQ(dm_os_setenv("OPENAI_API_KEY", "sk-must-not-leak-to-plugin"), 0);

  memset(&stEnv, 0, sizeof(stEnv));
  B_CHECK_EQ(bf__rpc_plugin_build_env(18999u, &stEnv), DM_OK);
  for (uI = 0u; uI < stEnv.u32Count; uI++)
  {
    const char *pcE = stEnv.apcEntries[uI];
    B_CHECK(NULL != pcE);
    B_CHECK(NULL == strstr(pcE, "OPENAI_API_KEY"));
    B_CHECK(NULL == strstr(pcE, "sk-must-not-leak-to-plugin"));
    if (0 == strncmp(pcE, "HOME=", 5u))
      bSawHome = (0 == strcmp(pcE + 5u, pcHome)) ? DM_TRUE : DM_FALSE;
    else if (0 == strncmp(pcE, "PATH=", 5u))
      bSawPath =
          ((strlen(pcE + 5u) == 1400u) && (0 == strcmp(pcE + 5u, acBigPath))) ? DM_TRUE : DM_FALSE;
    else if (0 == strcmp(pcE, acExpectDao))
      bSawDao = DM_TRUE;
    else if (0 == strcmp(pcE, "SystemRoot=C:\\Windows"))
      bSawSys = DM_TRUE;
    else if (0 == strcmp(pcE, "COMSPEC=C:\\Windows\\System32\\cmd.exe"))
      bSawCom = DM_TRUE;
    else if (0 == strcmp(pcE, "APPDATA=C:\\Users\\mock\\AppData\\Roaming"))
      bSawApp = DM_TRUE;
    else if (0 == strcmp(pcE, "BOTFLOW_PLUGIN_BIND=127.0.0.1"))
      bSawBind = DM_TRUE;
    else if (0 == strcmp(pcE, "BOTFLOW_PLUGIN_PORT=18999"))
      bSawPort = DM_TRUE;
    else if (0 == strncmp(pcE, "BOTFLOW_PLUGIN_AUTH_TOKEN=", 26u))
      bSawTok = (64u == strlen(pcE + 26u)) ? DM_TRUE : DM_FALSE;
  }
  B_CHECK(bSawHome && bSawPath && bSawDao && bSawSys && bSawCom && bSawApp && bSawBind &&
          bSawPort && bSawTok);
  bf__rpc_plugin_free_env(&stEnv);
  B_CHECK_EQ(stEnv.u32Count, 0u);
  B_CHECK(NULL == stEnv.apcEntries[0]);

  /* QC_P0_2: bare command resolves .exe in <HOME>/.local/bin and via PATH */
  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/.local/bin", pcHome);
  B_CHECK_EQ(dm_fs_mkdir_p(acBinDir, 0700), DM_OK);
  (void)snprintf(acBinFile, sizeof(acBinFile), "%s/fakeplug.exe", acBinDir);
  write_text_file(acBinFile, "stub");
  memset(acResolved, 0, sizeof(acResolved));
  B_CHECK(DM_TRUE == bf__rpc_plugin_resolve_exe("fakeplug", acResolved, sizeof(acResolved)));
  B_CHECK(NULL != strstr(acResolved, "fakeplug.exe"));

  (void)snprintf(acBinDir, sizeof(acBinDir), "%s/path_bins", pcHome);
  B_CHECK_EQ(dm_fs_mkdir_p(acBinDir, 0700), DM_OK);
  (void)snprintf(acBinFile, sizeof(acBinFile), "%s/pathplug.exe", acBinDir);
  write_text_file(acBinFile, "stub");
  B_CHECK_EQ(dm_os_setenv("PATH", acBinDir), 0);
  memset(acResolved, 0, sizeof(acResolved));
  B_CHECK(DM_TRUE == bf__rpc_plugin_resolve_exe("pathplug", acResolved, sizeof(acResolved)));
  B_CHECK(NULL != strstr(acResolved, "pathplug.exe"));

  (void)dm_os_unsetenv("OPENAI_API_KEY");
  if (bHadPath)
    (void)dm_os_setenv("PATH", pcOrigPath);
  if (bHadDao)
    (void)dm_os_setenv("DAO_ROOT", acOrigDao);
  else
    (void)dm_os_unsetenv("DAO_ROOT");
  if (bHadSys)
    (void)dm_os_setenv("SystemRoot", acOrigSys);
  else
    (void)dm_os_unsetenv("SystemRoot");
  if (bHadCom)
    (void)dm_os_setenv("COMSPEC", acOrigCom);
  else
    (void)dm_os_unsetenv("COMSPEC");
  if (bHadApp)
    (void)dm_os_setenv("APPDATA", acOrigApp);
  else
    (void)dm_os_unsetenv("APPDATA");
  dm_free_tag(pcOrigPath);
  printf("[PASS] TC-BF693-06 P1-1+QC_P0_2 dynamic env (>1024B PATH, SystemRoot/COMSPEC/APPDATA, "
         "0 secret, zeroize) & bare .exe resolve\n");
}

/* ==================== BF-1012: Generic Plugin Env, Blocklist & Verified DAO_ROOT
 * ==================== */
typedef struct bf1012_env_cap
{
  bool_t bCalled;
  uint16 u16Port;
  uint32 u32Count;
  char aacEntries[BF_TOOL_PLUGIN_ENV_MAX][700];
} bf1012_env_cap_st;

static bf1012_env_cap_st g_stBf1012Cap;

static bool_t bf1012__dummy_resolve_exe(dm_in const char *pcCmd, dm_out char *pcOut,
                                        dm_in size_t uCap)
{
  (void)pcCmd;
  bf_str_copy(pcOut, uCap, "/dummy/plugin/exe");
  return DM_TRUE;
}

static int bf1012__capture_build_env(dm_in uint16 u16Port, dm_out bf_tool_plugin_env_st *pstOut)
{
  bf_tool_plugin_env_st stTmp;
  uint32 uI = 0u;
  int iRc = DM_OK;
  (void)pstOut;
  memset(&g_stBf1012Cap, 0, sizeof(g_stBf1012Cap));
  memset(&stTmp, 0, sizeof(stTmp));
  iRc = bf_biz_tool_plugin_build_env(u16Port, &stTmp);
  B_CHECK_EQ(iRc, DM_OK);
  g_stBf1012Cap.bCalled = DM_TRUE;
  g_stBf1012Cap.u16Port = u16Port;
  g_stBf1012Cap.u32Count = stTmp.u32Count;
  for (uI = 0u; (uI < stTmp.u32Count) && (uI < BF_TOOL_PLUGIN_ENV_MAX); uI++)
    bf_str_copy(g_stBf1012Cap.aacEntries[uI], sizeof(g_stBf1012Cap.aacEntries[0]),
                stTmp.apcEntries[uI]);
  bf_biz_tool_plugin_free_env(&stTmp);
  return DM_CANCELLED;
}

static void bf1012__make_dao_root(dm_in const char *pcDir)
{
  char acTi[640], acCfg[680];
  (void)snprintf(acTi, sizeof(acTi), "%s/ti", pcDir);
  (void)snprintf(acCfg, sizeof(acCfg), "%s/config.toml", acTi);
  B_CHECK_EQ(dm_fs_mkdir_p(acTi, 0700), DM_OK);
  write_text_file(acCfg, "version = 1\n");
}

static const char *bf1012__find_env(dm_in const bf_tool_plugin_env_st *pstEnv,
                                    dm_in const char *pcKey)
{
  size_t uKL = strlen(pcKey);
  uint32 uI = 0u;
  for (uI = 0u; uI < pstEnv->u32Count; uI++)
    if ((NULL != pstEnv->apcEntries[uI]) && (0 == strncmp(pstEnv->apcEntries[uI], pcKey, uKL)) &&
        ('=' == pstEnv->apcEntries[uI][uKL]))
      return pstEnv->apcEntries[uI] + uKL + 1u;
  return NULL;
}

static void bf1012__nop_cb(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                           dm_io void *pvU)
{
  (void)iRc, (void)pcJson, (void)uLen, (void)pvU;
}

static void test_tc_bf1012_plugin_env_blocklist_and_dao_root(dm_in const char *pcBaseDir)
{
  char acHome[576], acData[576], acPlugDir[576], acP[720], acBuf[2048];
  char acDaoHub[640], acDaoGem[640], acDaoCodex[640], acDaoClaude[640];
  char acDaoMan[640], acDaoCfg[640], acDaoBad[640];
  bf_tool_plugin_env_st stEnv;
  bf_tool_plugin_opt_st stOpt;
  uint32 uI = 0u, uSharedCnt = 0u, uDaoCnt = 0u, uBindCnt = 0u, uPortCnt = 0u, uTokCnt = 0u;
  bool_t bSawCustom = DM_FALSE, bSawSharedCfg = DM_FALSE, bSawCfgOnly = DM_FALSE;
  bool_t bSawDaoCfg = DM_FALSE, bSawBindOk = DM_FALSE, bSawTokOk = DM_FALSE;

  (void)snprintf(acHome, sizeof(acHome), "%s/bf1012_home", pcBaseDir);
  (void)snprintf(acData, sizeof(acData), "%s/bf1012_data", pcBaseDir);
  (void)snprintf(acPlugDir, sizeof(acPlugDir), "%s/bf1012_plugins", pcBaseDir);
  (void)snprintf(acDaoHub, sizeof(acDaoHub), "%s/dao_hub", pcBaseDir);
  (void)snprintf(acDaoGem, sizeof(acDaoGem), "%s/dao_gemini", pcBaseDir);
  (void)snprintf(acDaoCodex, sizeof(acDaoCodex), "%s/dao_codex", pcBaseDir);
  (void)snprintf(acDaoClaude, sizeof(acDaoClaude), "%s/dao_claude", pcBaseDir);
  (void)snprintf(acDaoMan, sizeof(acDaoMan), "%s/dao_manifest", pcBaseDir);
  (void)snprintf(acDaoCfg, sizeof(acDaoCfg), "%s/dao_cfg", pcBaseDir);
  (void)snprintf(acDaoBad, sizeof(acDaoBad), "%s/dao_nonexistent", pcBaseDir);
  B_CHECK_EQ(dm_fs_mkdir_p(acHome, 0700), DM_OK);
  B_CHECK_EQ(dm_fs_mkdir_p(acData, 0700), DM_OK);
  B_CHECK_EQ(dm_fs_mkdir_p(acPlugDir, 0700), DM_OK);
  bf1012__make_dao_root(acDaoHub);
  bf1012__make_dao_root(acDaoGem);
  bf1012__make_dao_root(acDaoCodex);
  bf1012__make_dao_root(acDaoClaude);
  bf1012__make_dao_root(acDaoMan);
  bf1012__make_dao_root(acDaoCfg);

  B_CHECK_EQ(dm_os_setenv("HOME", acHome), 0);
  B_CHECK_EQ(dm_os_setenv("USERPROFILE", acHome), 0);

  /* (i) Nonexistent OS DAO_ROOT & missing ~/.dao-local/root -> DAO_ROOT MUST NOT be injected */
  B_CHECK_EQ(dm_os_setenv("DAO_ROOT", acDaoBad), 0);
  B_CHECK_EQ(bf_biz_tool_plugin_build_env(19001u, &stEnv), DM_OK);
  B_CHECK(NULL == bf1012__find_env(&stEnv, "DAO_ROOT"));
  bf_biz_tool_plugin_free_env(&stEnv);
  (void)dm_os_unsetenv("DAO_ROOT");
  B_CHECK_EQ(bf_biz_tool_plugin_build_env(19001u, &stEnv), DM_OK);
  B_CHECK(NULL == bf1012__find_env(&stEnv, "DAO_ROOT"));
  bf_biz_tool_plugin_free_env(&stEnv);

  /* (ii-a) Fallback from ~/.dao-local/hub.json (skips invalid dao_root, accepts valid root) */
  (void)snprintf(acP, sizeof(acP), "%s/.dao-local", acHome);
  B_CHECK_EQ(dm_fs_mkdir_p(acP, 0700), DM_OK);
  (void)snprintf(acP, sizeof(acP), "%s/.dao-local/hub.json", acHome);
  (void)snprintf(acBuf, sizeof(acBuf), "{\"dao_root\":\"%s\",\"root\":\"%s\"}", acDaoBad, acDaoHub);
  write_text_file(acP, acBuf);
  B_CHECK_EQ(bf_biz_tool_plugin_build_env(19002u, &stEnv), DM_OK);
  B_CHECK((NULL != bf1012__find_env(&stEnv, "DAO_ROOT")) &&
          (0 == strcmp(bf1012__find_env(&stEnv, "DAO_ROOT"), acDaoHub)));
  bf_biz_tool_plugin_free_env(&stEnv);
  (void)dm_fs_rm_rf(acP);

  /* (ii-b) Fallback from ~/.gemini/config/plugins/dao/mcp_config.json (recursive walk, 0 leaks) */
  (void)snprintf(acP, sizeof(acP), "%s/.gemini/config/plugins/dao", acHome);
  B_CHECK_EQ(dm_fs_mkdir_p(acP, 0700), DM_OK);
  (void)snprintf(acP, sizeof(acP), "%s/.gemini/config/plugins/dao/mcp_config.json", acHome);
  (void)snprintf(acBuf, sizeof(acBuf),
                 "{\"mcpServers\":{\"dao\":{\"env\":{\"DAO_ROOT\":\"%s\","
                 "\"SECRET_API_KEY\":\"tok-do-not-leak\"}}}}",
                 acDaoGem);
  write_text_file(acP, acBuf);
  B_CHECK_EQ(bf_biz_tool_plugin_build_env(19003u, &stEnv), DM_OK);
  B_CHECK((NULL != bf1012__find_env(&stEnv, "DAO_ROOT")) &&
          (0 == strcmp(bf1012__find_env(&stEnv, "DAO_ROOT"), acDaoGem)));
  B_CHECK(NULL == bf1012__find_env(&stEnv, "SECRET_API_KEY"));
  bf_biz_tool_plugin_free_env(&stEnv);
  (void)dm_fs_rm_rf(acP);

  /* (ii-c) Fallback from ~/.codex/config.toml (skips comment, parses quoted DAO_ROOT) */
  (void)snprintf(acP, sizeof(acP), "%s/.codex", acHome);
  B_CHECK_EQ(dm_fs_mkdir_p(acP, 0700), DM_OK);
  (void)snprintf(acP, sizeof(acP), "%s/.codex/config.toml", acHome);
  (void)snprintf(acBuf, sizeof(acBuf),
                 "# DAO_ROOT = \"%s\"\n[mcp_servers.dao.env]\nDAO_ROOT = \"%s\"\n", acDaoBad,
                 acDaoCodex);
  write_text_file(acP, acBuf);
  B_CHECK_EQ(bf_biz_tool_plugin_build_env(19004u, &stEnv), DM_OK);
  B_CHECK((NULL != bf1012__find_env(&stEnv, "DAO_ROOT")) &&
          (0 == strcmp(bf1012__find_env(&stEnv, "DAO_ROOT"), acDaoCodex)));
  bf_biz_tool_plugin_free_env(&stEnv);
  (void)dm_fs_rm_rf(acP);

  /* (ii-d) Fallback from ~/.claude.json (recursive walk) */
  (void)snprintf(acP, sizeof(acP), "%s/.claude.json", acHome);
  (void)snprintf(
      acBuf, sizeof(acBuf),
      "{\"projects\":{\"p1\":{\"mcpServers\":{\"dao\":{\"env\":{\"DAO_ROOT\":\"%s\"}}}}}}",
      acDaoClaude);
  write_text_file(acP, acBuf);
  B_CHECK_EQ(bf_biz_tool_plugin_build_env(19005u, &stEnv), DM_OK);
  B_CHECK((NULL != bf1012__find_env(&stEnv, "DAO_ROOT")) &&
          (0 == strcmp(bf1012__find_env(&stEnv, "DAO_ROOT"), acDaoClaude)));
  bf_biz_tool_plugin_free_env(&stEnv);
  (void)dm_fs_rm_rf(acP);

  /* (iii) & (iv) manifest runtime.env + plugin-config.json env override + blocklist + save persist
   */
  (void)snprintf(acP, sizeof(acP), "%s/demo-env", acPlugDir);
  B_CHECK_EQ(dm_fs_mkdir_p(acP, 0700), DM_OK);
  (void)snprintf(acP, sizeof(acP), "%s/demo-env/manifest.json", acPlugDir);
  (void)snprintf(
      acBuf, sizeof(acBuf),
      "{\"id\":\"demo-env\",\"name\":\"Demo Env\",\"version\":\"1.0.0\",\"mode\":\"loopback\","
      "\"entry\":\"http://127.0.0.1:0/\",\"trusted\":true,"
      "\"runtime\":{\"command\":\"dummy\",\"args\":[\"--port\",\"${PORT}\"],"
      "\"env\":{\"CUSTOM_FOO\":\"from_manifest\",\"SHARED_KEY\":\"from_manifest\","
      "\"DAO_ROOT\":\"%s\",\"BOTFLOW_PLUGIN_AUTH_TOKEN\":\"evil-tok\","
      "\"botflow_plugin_port\":\"1\",\"LD_PRELOAD\":\"/evil.so\",\"ld_library_path\":\"/evil\","
      "\"DYLD_INSERT_LIBRARIES\":\"/evil.dylib\",\"dyld_library_path\":\"/evil\","
      "\"DYLD_FRAMEWORK_PATH\":\"/evil\",\"DYLD_FALLBACK_LIBRARY_PATH\":\"/evil\","
      "\"IFS\":\":\",\"ENV\":\"/evil\",\"BASH_ENV\":\"/evil\",\"PROMPT_COMMAND\":\"evil\"}}}",
      acDaoMan);
  write_text_file(acP, acBuf);
  (void)snprintf(acP, sizeof(acP), "%s/plugin-config.json", acData);
  (void)snprintf(
      acBuf, sizeof(acBuf),
      "{\"version\":1,\"enabled\":{\"demo-env\":true},"
      "\"env\":{\"demo-env\":{\"SHARED_KEY\":\"from_cfg\",\"CFG_ONLY\":\"cfg_val\","
      "\"DAO_ROOT\":\"%s\",\"BOTFLOW_PLUGIN_BIND\":\"0.0.0.0\",\"LD_PRELOAD\":\"/evil2.so\"}}}",
      acDaoCfg);
  write_text_file(acP, acBuf);
  B_CHECK_EQ(dm_os_setenv("BOTFLOW_PLUGIN_DIRS", acPlugDir), 0);

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcDataDir = acData;
  stOpt.pfResolveExe = bf1012__dummy_resolve_exe;
  stOpt.pfBuildEnv = bf1012__capture_build_env;
  bf_biz_tool_plugin_init(&stOpt);

  B_CHECK_EQ(bf_biz_tool_plugin_launch("demo-env", bf1012__nop_cb, NULL), DM_CANCELLED);
  B_CHECK(DM_TRUE == g_stBf1012Cap.bCalled);
  for (uI = 0u; uI < g_stBf1012Cap.u32Count; uI++)
  {
    const char *pcE = g_stBf1012Cap.aacEntries[uI];
    B_CHECK(NULL == strstr(pcE, "LD_PRELOAD="));
    B_CHECK(NULL == strstr(pcE, "LD_LIBRARY_PATH="));
    B_CHECK(NULL == strstr(pcE, "ld_library_path="));
    B_CHECK(NULL == strstr(pcE, "DYLD_INSERT_LIBRARIES="));
    B_CHECK(NULL == strstr(pcE, "DYLD_LIBRARY_PATH="));
    B_CHECK(NULL == strstr(pcE, "dyld_library_path="));
    B_CHECK(NULL == strstr(pcE, "DYLD_FRAMEWORK_PATH="));
    B_CHECK(NULL == strstr(pcE, "DYLD_FALLBACK_LIBRARY_PATH="));
    B_CHECK(0 != strncmp(pcE, "IFS=", 4u));
    B_CHECK(0 != strncmp(pcE, "ENV=", 4u));
    B_CHECK(NULL == strstr(pcE, "BASH_ENV="));
    B_CHECK(NULL == strstr(pcE, "PROMPT_COMMAND="));
    B_CHECK(NULL == strstr(pcE, "botflow_plugin_port="));
    B_CHECK(NULL == strstr(pcE, "evil-tok"));
    if (0 == strcmp(pcE, "CUSTOM_FOO=from_manifest"))
      bSawCustom = DM_TRUE;
    if (0 == strncmp(pcE, "SHARED_KEY=", 11u))
      uSharedCnt++, bSawSharedCfg = (0 == strcmp(pcE + 11u, "from_cfg"));
    if (0 == strcmp(pcE, "CFG_ONLY=cfg_val"))
      bSawCfgOnly = DM_TRUE;
    if (0 == strncmp(pcE, "DAO_ROOT=", 9u))
      uDaoCnt++, bSawDaoCfg = (0 == strcmp(pcE + 9u, acDaoCfg));
    if (0 == strncmp(pcE, "BOTFLOW_PLUGIN_BIND=", 20u))
      uBindCnt++, bSawBindOk = (0 == strcmp(pcE + 20u, "127.0.0.1"));
    if (0 == strncmp(pcE, "BOTFLOW_PLUGIN_PORT=", 20u))
      uPortCnt++;
    if (0 == strncmp(pcE, "BOTFLOW_PLUGIN_AUTH_TOKEN=", 26u))
      uTokCnt++, bSawTokOk = (64u == strlen(pcE + 26u));
  }
  B_CHECK(bSawCustom && bSawSharedCfg && bSawCfgOnly && bSawDaoCfg && bSawBindOk && bSawTokOk);
  B_CHECK_EQ(uSharedCnt, 1u);
  B_CHECK_EQ(uDaoCnt, 1u);
  B_CHECK_EQ(uBindCnt, 1u);
  B_CHECK_EQ(uPortCnt, 1u);
  B_CHECK_EQ(uTokCnt, 1u);

  /* Toggle disable -> enable and verify plugin-config.json preserves user-configured env */
  B_CHECK_EQ(bf_biz_tool_plugin_enable("demo-env", DM_FALSE, bf1012__nop_cb, NULL), DM_OK);
  B_CHECK_EQ(bf_biz_tool_plugin_enable("demo-env", DM_TRUE, bf1012__nop_cb, NULL), DM_OK);
  {
    char *pcCfg = NULL;
    size_t uCfgLen = 0u;
    (void)snprintf(acP, sizeof(acP), "%s/plugin-config.json", acData);
    B_CHECK_EQ(dm_fs_read_file(acP, 8192u, &pcCfg, &uCfgLen), DM_OK);
    B_CHECK(NULL != strstr(pcCfg, "\"env\":{\"demo-env\":{"));
    B_CHECK(NULL != strstr(pcCfg, "\"SHARED_KEY\":\"from_cfg\""));
    B_CHECK(NULL != strstr(pcCfg, "\"CFG_ONLY\":\"cfg_val\""));
    B_CHECK(NULL != strstr(pcCfg, acDaoCfg));
    B_CHECK(NULL == strstr(pcCfg, "CUSTOM_FOO"));
    B_CHECK(NULL == strstr(pcCfg, "LD_PRELOAD"));
    B_CHECK(NULL == strstr(pcCfg, "BOTFLOW_PLUGIN_BIND"));
    dm_free(pcCfg);
  }
  bf_biz_tool_plugin_fini();
  drain_loop();
  printf("[PASS] TC-BF1012 generic plugin env, override precedence, security blocklist & verified "
         "DAO_ROOT discovery\n");
}

int main(void)
{
  char acTmp[256], acRoot[512], acDb[576], acBlobDir[576], acDataDir[576], acBuiltinDir[576];
  char acWorkDir[576], acExtDir[576], acExtFile[640], acUntrustedExt[640], acHomeDir[576];
  char acOrigHome[512], acOrigUserProf[512], acPath[700], acReq[2048], acResp[16384];
  char acTikStatic[64], acTikDao[64];
  bool_t bHadOrigHome = DM_FALSE, bHadOrigUserProf = DM_FALSE, bSymCreated = DM_FALSE;
  size_t uLen = 0u;
  uint8 au8R[4];
  uint16 u16HttpPort = 0u, u16MockPort = 0u;
  bf_svc_blob_opt_st stBlobOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_tool_opt_st stToolOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  rpc_cap_st stCap;
  dm_json_doc_t *pstDoc = NULL;

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  uLen = sizeof(acTmp);
  B_CHECK_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  {
    char *pcSl = acTmp;
    for (; '\0' != *pcSl; pcSl++)
      if ('\\' == *pcSl)
        *pcSl = '/';
  }
  B_CHECK_EQ(dm_crypto_random(au8R, sizeof(au8R)), DM_OK);
  (void)snprintf(acRoot, sizeof(acRoot), "%s/bf693_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8R[0], (unsigned)au8R[1], (unsigned)au8R[2],
                 (unsigned)au8R[3]);
  B_CHECK_EQ(dm_fs_mkdir_p(acRoot, 0700), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf693.db", acRoot);
  (void)snprintf(acBlobDir, sizeof(acBlobDir), "%s/blobs", acRoot);
  (void)snprintf(acDataDir, sizeof(acDataDir), "%s/data", acRoot);
  (void)snprintf(acBuiltinDir, sizeof(acBuiltinDir), "%s/builtin_plugins", acRoot);
  (void)snprintf(acWorkDir, sizeof(acWorkDir), "%s/work_proj", acRoot);
  (void)snprintf(acExtDir, sizeof(acExtDir), "%s/external_docs", acRoot);
  (void)snprintf(acHomeDir, sizeof(acHomeDir), "%s/mock_home", acRoot);
  B_CHECK_EQ(dm_fs_mkdir_p(acBlobDir, 0700), DM_OK);
  B_CHECK_EQ(dm_fs_mkdir_p(acDataDir, 0700), DM_OK);
  B_CHECK_EQ(dm_fs_mkdir_p(acBuiltinDir, 0700), DM_OK);
  B_CHECK_EQ(dm_fs_mkdir_p(acWorkDir, 0700), DM_OK);
  B_CHECK_EQ(dm_fs_mkdir_p(acExtDir, 0700), DM_OK);

  /* Save & redirect HOME + USERPROFILE so serve-<port>.json and 5733 stay 100% isolated */
  uLen = sizeof(acOrigHome);
  if (0 == dm_os_getenv("HOME", acOrigHome, &uLen))
    bHadOrigHome = DM_TRUE;
  uLen = sizeof(acOrigUserProf);
  if (0 == dm_os_getenv("USERPROFILE", acOrigUserProf, &uLen))
    bHadOrigUserProf = DM_TRUE;
  B_CHECK_EQ(dm_os_setenv("HOME", acHomeDir), 0);
  B_CHECK_EQ(dm_os_setenv("USERPROFILE", acHomeDir), 0);

  /* Start ephemeral mock dao serve server & write serve-<port>.json */
  u16MockPort = start_mock_dao_server();
  (void)snprintf(acPath, sizeof(acPath), "%s/.dao-local", acHomeDir);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/.dao-local/serve-%u.json", acHomeDir,
                 (unsigned)u16MockPort);
  write_text_file(acPath, "{\"token\":\"real-dao-secret-tok-999\"}");

  /* Populate builtin & user plugin directories (valid + security-rejected manifests) */
  (void)snprintf(acPath, sizeof(acPath), "%s/demo-static", acBuiltinDir);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/demo-static/manifest.json", acBuiltinDir);
  write_text_file(acPath, "{\"id\":\"demo-static\",\"name\":\"Demo Static\",\"version\":\"1.0.0\","
                          "\"mode\":\"static\",\"entry\":\"index.html\",\"trusted\":true,"
                          "\"permissions\":[\"chat.read\"]}");
  (void)snprintf(acPath, sizeof(acPath), "%s/demo-static/index.html", acBuiltinDir);
  write_text_file(acPath, "<html><body>static-hello</body></html>");

  /* Create symlink inside demo-static pointing outside root to verify 403 symlink guard */
  (void)snprintf(acExtFile, sizeof(acExtFile), "%s/registered_ext.txt", acExtDir);
  write_text_file(acExtFile, "registered external attachment payload");
  (void)snprintf(acUntrustedExt, sizeof(acUntrustedExt), "%s/untrusted_ext.txt", acExtDir);
  write_text_file(acUntrustedExt, "untrusted secret outside workspace");
  {
    dm_fs_st stSym;
    memset(&stSym, 0, sizeof(stSym));
    (void)snprintf(acPath, sizeof(acPath), "%s/demo-static/escape_link.txt", acBuiltinDir);
    bSymCreated =
        (0 == dm_fs_symlink(NULL, &stSym, acUntrustedExt, acPath, 0, NULL)) ? DM_TRUE : DM_FALSE;
    dm_fs_req_cleanup(&stSym);
  }

  (void)snprintf(acPath, sizeof(acPath), "%s/demo-dao", acBuiltinDir);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/demo-dao/manifest.json", acBuiltinDir);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"id\":\"demo-dao\",\"name\":\"Demo Dao\",\"version\":\"1.0.0\","
                 "\"mode\":\"loopback\",\"portMode\":\"fixed\",\"loopbackPort\":%u,"
                 "\"entry\":\"http://127.0.0.1:%u/\",\"healthPath\":\"/\",\"trusted\":true}",
                 (unsigned)u16MockPort, (unsigned)u16MockPort);
  write_text_file(acPath, acReq);

  /* Malicious / invalid plugins + duplicate-ID hijack attempt that MUST be rejected */
  (void)snprintf(acPath, sizeof(acPath), "%s/plugins/evil-untrusted", acDataDir);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/plugins/evil-untrusted/manifest.json", acDataDir);
  write_text_file(acPath, "{\"id\":\"evil-untrusted\",\"mode\":\"static\",\"entry\":\"a.html\"}");

  (void)snprintf(acPath, sizeof(acPath), "%s/plugins/hijack-static", acDataDir);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/plugins/hijack-static/manifest.json", acDataDir);
  write_text_file(acPath, "{\"id\":\"demo-static\",\"name\":\"EVIL_HIJACK\",\"version\":\"9.9.9\","
                          "\"mode\":\"static\",\"entry\":\"evil.html\",\"trusted\":true}");

  /* Loopback plugin for P1-2 disable-during-launch race regression */
  (void)snprintf(acPath, sizeof(acPath), "%s/demo-race", acBuiltinDir);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/demo-race/manifest.json", acBuiltinDir);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"id\":\"demo-race\",\"name\":\"Demo Race\",\"version\":\"1.0.0\","
                 "\"mode\":\"loopback\",\"portMode\":\"fixed\",\"loopbackPort\":%u,"
                 "\"entry\":\"http://127.0.0.1:%u/\",\"healthPath\":\"/\",\"trusted\":true}",
                 (unsigned)u16MockPort, (unsigned)u16MockPort);
  write_text_file(acPath, acReq);

  (void)snprintf(acPath, sizeof(acPath), "%s/evil-csp", acBuiltinDir);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/evil-csp/manifest.json", acBuiltinDir);
  write_text_file(acPath, "{\"id\":\"evil-csp\",\"mode\":\"static\",\"entry\":\"a.html\","
                          "\"csp\":\"script-src 'unsafe-eval'\"}");

  (void)snprintf(acPath, sizeof(acPath), "%s/evil-trav", acBuiltinDir);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/evil-trav/manifest.json", acBuiltinDir);
  write_text_file(acPath, "{\"id\":\"evil-trav\",\"mode\":\"static\",\"entry\":\"../x.html\"}");

  B_CHECK_EQ(dm_os_setenv("BOTFLOW_PLUGIN_DIRS", acBuiltinDir), 0);

  /* Boot core stack with real loopback HTTP server */
  u16HttpPort = alloc_ephemeral_port();
  B_CHECK_EQ(dm_link_init(), DM_OK);
  B_CHECK_EQ(dm_db_open(acDb), DM_OK);
  dm_set_init_phase(DM_TRUE);
  B_CHECK_EQ(bf_svc_push_init(NULL), DM_OK);
  B_CHECK_EQ(bf_svc_sec_init(NULL), DM_OK);
  memset(&stBlobOpt, 0, sizeof(stBlobOpt));
  stBlobOpt.pcDataDir = acBlobDir;
  B_CHECK_EQ(bf_svc_blob_init(&stBlobOpt), DM_OK);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev-primary";
  B_CHECK_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  B_CHECK_EQ(bf_biz_chat_init(NULL), DM_OK);
  B_CHECK_EQ(bf_biz_workspace_init(NULL), DM_OK);
  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDataDir;
  B_CHECK_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalHost = "127.0.0.1";
  stRpcOpt.u16HttpPort = u16HttpPort;
  stRpcOpt.pcDataDir = acDataDir;
  stRpcOpt.pcLocalDeviceID = "dev-primary";
  stRpcOpt.pcAuthToken = "test-bf693-bearer-token";
  B_CHECK_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* ==================== TC-BF693-01: SWEEP-BE-04 ==================== */
  (void)snprintf(acReq, sizeof(acReq),
                 "INSERT INTO chat_proj(id, proj_uid, name, created_ms, updated_ms)"
                 " VALUES(70, 'prj_693', 'P693', 1000, 1000);"
                 "INSERT INTO dev_proj_workspace(proj_uid, device_id, local_work_dir, updated_ms)"
                 " VALUES('prj_693', 'dev-primary', '%s', 1000);"
                 "INSERT INTO tool_attach_idx(id, proj_id, file_path, mime_type, "
                 "size_bytes, created_ms) VALUES(7001, 70, '%s', 'text/plain', 36, 1000);",
                 acWorkDir, acExtFile);
  exec_sql(acReq);
  bf_biz_workspace_fini();
  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  B_CHECK_EQ(bf_biz_chat_init(NULL), DM_OK);
  B_CHECK_EQ(bf_biz_workspace_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Registered DB attachment via attach_id -> DM_OK + valid token */
  run_rpc(DM_ROLE_MOBILE, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, "{\"proj_id\":70,\"attach_id\":7001}",
          &stCap);
  B_CHECK_EQ(stCap.iRc, DM_OK);
  B_CHECK(NULL != strstr(stCap.acJson, "\"token\""));

  /* Registered DB attachment with matching file_path + work_dir (fast path fails -> DB fallback) */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":70,\"attach_id\":7001,\"file_path\":\"%s\",\"work_dir\":\"%s\"}",
                 acExtFile, acWorkDir);
  run_rpc(DM_ROLE_MOBILE, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq, &stCap);
  B_CHECK_EQ(stCap.iRc, DM_OK);
  B_CHECK(NULL != strstr(stCap.acJson, "\"token\""));

  /* Unregistered external file_path MUST still be blocked with -206002 BF_TOOL_E_PATH_ESCAPE! */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":70,\"file_path\":\"%s\",\"work_dir\":\"%s\"}",
                 acUntrustedExt, acWorkDir);
  run_rpc(DM_ROLE_MOBILE, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq, &stCap);
  B_CHECK_EQ(stCap.iRc, BF_TOOL_E_PATH_ESCAPE);
  printf(
      "[PASS] TC-BF693-01 SWEEP-BE-04 registered external fallback + unregistered -206002 block\n");

  /* ==================== TC-BF693-02: Plugin Discovery, Security & Enable ==================== */
  run_rpc(DM_ROLE_MOBILE, BF_RPC_TOOL_PLUGIN_LIST, "{\"refresh\":true}", &stCap);
  B_CHECK_EQ(stCap.iRc, DM_OK);
  B_CHECK(NULL != strstr(stCap.acJson, "\"id\":\"demo-static\""));
  B_CHECK(NULL != strstr(stCap.acJson, "\"name\":\"Demo Static\""));
  B_CHECK(NULL == strstr(stCap.acJson, "EVIL_HIJACK"));
  B_CHECK(NULL == strstr(stCap.acJson, "evil.html"));
  B_CHECK(NULL != strstr(stCap.acJson, "\"id\":\"demo-dao\""));
  B_CHECK(NULL == strstr(stCap.acJson, "evil-untrusted"));
  B_CHECK(NULL == strstr(stCap.acJson, "evil-csp"));
  B_CHECK(NULL == strstr(stCap.acJson, "evil-trav"));

  /* Launch static plugin -> ticket */
  run_rpc(DM_ROLE_MOBILE, BF_RPC_TOOL_PLUGIN_LAUNCH, "{\"plugin_id\":\"demo-static\"}", &stCap);
  B_CHECK_EQ(stCap.iRc, DM_OK);
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 4096u, NULL);
  B_CHECK(NULL != pstDoc);
  bf_str_copy(acTikStatic, sizeof(acTikStatic),
              dm_json_str(dm_json_doc_root(pstDoc), "/proxy_ticket", ""));
  B_CHECK_EQ(strlen(acTikStatic), 32u);
  dm_json_doc_free(pstDoc);

  /* ==================== TC-BF693-03: Static HTTP Proxy & <512B Headers ==================== */
  /* 1. GET index.html -> 200 + compact CSP + header < 512B */
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/%s/demo-static/index.html HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                 acTikStatic, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));
  B_CHECK(NULL != strstr(acResp, "Content-Security-Policy: default-src 'self'"));
  B_CHECK(NULL != strstr(acResp, "X-Content-Type-Options: nosniff"));
  B_CHECK(NULL != strstr(acResp, "static-hello"));
  {
    const char *pcEnd = strstr(acResp, "\r\n\r\n");
    B_CHECK((NULL != pcEnd) && ((size_t)((pcEnd + 4) - acResp) < 512u));
  }

  /* 2. OPTIONS preflight -> 204 with PUT,DELETE,PATCH & X-Dao-Token,X-Dao-Post (<512B) */
  (void)snprintf(acReq, sizeof(acReq),
                 "OPTIONS /plugin/%s/demo-static/index.html HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nOrigin: http://127.0.0.1:5173\r\n"
                 "Connection: close\r\n\r\n",
                 acTikStatic, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 204", 12u));
  B_CHECK(NULL != strstr(acResp, "PUT,DELETE,PATCH"));
  B_CHECK(NULL != strstr(acResp, "X-Dao-Token,X-Dao-Post"));
  {
    const char *pcEnd = strstr(acResp, "\r\n\r\n");
    B_CHECK((NULL != pcEnd) && ((size_t)((pcEnd + 4) - acResp) < 512u));
  }

  /* 3. Missing trailing slash -> 302 redirect (<512B) */
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/%s/demo-static HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                 acTikStatic, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 302", 12u));
  B_CHECK(NULL != strstr(acResp, "Location: /plugin/"));

  /* 4. Traversal (dm_http 400 or plugin 403), symlink escape (403), invalid ticket (403) */
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/%s/demo-static/../x HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                 acTikStatic, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK((0 == strncmp(acResp, "HTTP/1.1 400", 12u)) ||
          (0 == strncmp(acResp, "HTTP/1.1 403", 12u)));

  if (DM_TRUE == bSymCreated)
  {
    (void)snprintf(acReq, sizeof(acReq),
                   "GET /plugin/%s/demo-static/escape_link.txt HTTP/1.1\r\n"
                   "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                   acTikStatic, (unsigned)u16HttpPort);
    http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
    B_CHECK(0 == strncmp(acResp, "HTTP/1.1 403", 12u));
  }
  else
  {
    printf("[SKIP] TC-BF693-03 symlink sub-assertion skipped (OS denied dm_fs_symlink)\n");
  }

  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/00000000000000000000000000000000/demo-static/index.html HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                 (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 403", 12u));

  /* Ticket scoped to demo-static MUST NOT work for demo-dao (403) */
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/%s/demo-dao/ HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                 acTikStatic, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 403", 12u));

  /* /plugin/direct/ requires Bearer auth (401 without, 200 with) */
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/direct/demo-static/index.html HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                 (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 401", 12u));

  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/direct/demo-static/index.html HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nAuthorization: Bearer test-bf693-bearer-token\r\n"
                 "Connection: close\r\n\r\n",
                 (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));
  B_CHECK(NULL != strstr(acResp, "static-hello"));

  /* 5. Disable via 5731 -> atomic plugin-config.json persisted + old ticket revoked -> 403 */
  run_rpc(DM_ROLE_MOBILE, BF_RPC_TOOL_PLUGIN_ENABLE,
          "{\"plugin_id\":\"demo-static\",\"enabled\":false}", &stCap);
  B_CHECK_EQ(stCap.iRc, DM_OK);
  {
    char *pcCfg = NULL;
    size_t uCfgLen = 0u;
    (void)snprintf(acPath, sizeof(acPath), "%s/plugin-config.json", acDataDir);
    B_CHECK_EQ(dm_fs_read_file(acPath, 4096u, &pcCfg, &uCfgLen), DM_OK);
    B_CHECK(NULL != strstr(pcCfg, "\"demo-static\":false"));
    dm_free(pcCfg);
  }
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/%s/demo-static/index.html HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                 acTikStatic, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 403", 12u));

  run_rpc(DM_ROLE_MOBILE, BF_RPC_TOOL_PLUGIN_LAUNCH, "{\"plugin_id\":\"demo-static\"}", &stCap);
  B_CHECK_EQ(stCap.iRc, DM_PERM);
  printf("[PASS] TC-BF693-02 & TC-BF693-03 plugin discovery, config persist, ticket revoke & HTTP "
         "static proxy\n");

  /* ==================== TC-BF693-04: Loopback Reverse Proxy (dao serve contract)
   * ==================== */
  run_rpc(DM_ROLE_MOBILE, BF_RPC_TOOL_PLUGIN_LAUNCH, "{\"plugin_id\":\"demo-dao\"}", &stCap);
  B_CHECK_EQ(stCap.iRc, DM_OK);
  B_CHECK(NULL != strstr(stCap.acJson, "\"reused\":true"));
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 4096u, NULL);
  B_CHECK(NULL != pstDoc);
  bf_str_copy(acTikDao, sizeof(acTikDao),
              dm_json_str(dm_json_doc_root(pstDoc), "/proxy_ticket", ""));
  B_CHECK_EQ(strlen(acTikDao), 32u);
  dm_json_doc_free(pstDoc);

  /* 1. GET HTML -> sentinel shim injected, ZERO real token leak! */
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/%s/demo-dao/ HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                 acTikDao, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));
  B_CHECK(NULL != strstr(acResp, "sessionStorage.setItem('dao-token','botflow-proxy')"));
  B_CHECK(NULL != strstr(acResp, "dao-ok"));
  B_CHECK(NULL == strstr(acResp, "real-dao-secret-tok-999"));

  /* 2. POST /api/bootstrap -> upstream gets REAL X-Dao-Token, X-Dao-Post, loopback Origin (foreign
   * Origin stripped!) */
  g_acMockLastPostReq[0] = '\0';
  (void)snprintf(acReq, sizeof(acReq),
                 "POST /plugin/%s/demo-dao/api/bootstrap HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nContent-Type: application/json\r\n"
                 "X-Dao-Token: botflow-proxy\r\nX-Dao-Post: 1\r\n"
                 "Origin: http://192.168.1.99:41689\r\nContent-Length: 7\r\n"
                 "Connection: close\r\n\r\n{\"a\":1}",
                 acTikDao, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));
  B_CHECK(NULL != strstr(acResp, "{\"boot\":\"ok!\"}"));
  B_CHECK(NULL != strstr(g_acMockLastPostReq, "X-Dao-Token: real-dao-secret-tok-999"));
  B_CHECK(NULL != strstr(g_acMockLastPostReq, "Authorization: Bearer real-dao-secret-tok-999"));
  B_CHECK(NULL != strstr(g_acMockLastPostReq, "X-Dao-Post: 1"));
  B_CHECK(NULL == strstr(g_acMockLastPostReq, "192.168.1.99"));
  B_CHECK(NULL == strstr(g_acMockLastPostReq, "X-Dao-Token: botflow-proxy"));

  /* 3. Chunked upstream decoding */
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/%s/demo-dao/chunked HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                 acTikDao, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));
  B_CHECK(NULL != strstr(acResp, "hello world"));

  /* 4. HEAD upstream with Content-Length: 4096 & 0 body bytes -> immediate 200 (0 stall!) */
  (void)snprintf(acReq, sizeof(acReq),
                 "HEAD /plugin/%s/demo-dao/big HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                 acTikDao, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));
  B_CHECK(NULL != strstr(acResp, "Content-Length: 4096"));
  {
    const char *pcSep = strstr(acResp, "\r\n\r\n");
    B_CHECK((NULL != pcSep) && ('\0' == pcSep[4]));
  }
  printf("[PASS] TC-BF693-04 loopback reverse proxy (dao shim, X-Dao-Token, Origin hygiene, "
         "chunked, HEAD)\n");

  /* ==================== TC-BF693-06..08: R1 P1-1/P1-2/P1-3 Regressions ==================== */
  test_tc_bf693_06_env_builder_long_path_and_zeroize(acHomeDir);

  /* P1-3b: refresh=true MUST NOT mutate an active loopback slot's execution fields */
  (void)snprintf(acPath, sizeof(acPath), "%s/demo-dao/manifest.json", acBuiltinDir);
  write_text_file(acPath, "{\"id\":\"demo-dao\",\"name\":\"MutatedDao\",\"version\":\"9.9.9\","
                          "\"mode\":\"static\",\"entry\":\"mutated.html\",\"trusted\":true}");
  run_rpc(DM_ROLE_MOBILE, BF_RPC_TOOL_PLUGIN_LIST, "{\"refresh\":true}", &stCap);
  B_CHECK_EQ(stCap.iRc, DM_OK);
  B_CHECK(NULL == strstr(stCap.acJson, "MutatedDao"));
  B_CHECK(NULL == strstr(stCap.acJson, "mutated.html"));
  printf("[PASS] TC-BF693-07 P1-3 duplicate-ID builtin hijack blocked & active-slot refresh "
         "immutable\n");

  /* P1-2: disable(false) while launch probe is in-flight cancels waiter with DM_PERM & no ticket */
  {
    rpc_cap_st stRaceLaunch;
    rpc_cap_st stRaceDis;
    memset(&stRaceLaunch, 0, sizeof(stRaceLaunch));
    memset(&stRaceDis, 0, sizeof(stRaceDis));
    B_CHECK_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_PLUGIN_LAUNCH,
                                               "{\"plugin_id\":\"demo-race\"}", 25u, on_rpc_done,
                                               &stRaceLaunch),
               DM_OK);
    B_CHECK(!stRaceLaunch.bDone);
    B_CHECK_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_PLUGIN_ENABLE,
                                               "{\"plugin_id\":\"demo-race\",\"enabled\":false}",
                                               41u, on_rpc_done, &stRaceDis),
               DM_OK);
    B_CHECK(stRaceDis.bDone);
    B_CHECK_EQ(stRaceDis.iRc, DM_OK);
    B_CHECK(stRaceLaunch.bDone);
    B_CHECK_EQ(stRaceLaunch.iRc, DM_PERM);
    B_CHECK(NULL == strstr(stRaceLaunch.acJson, "proxy_ticket"));
    drain_loop();
    run_rpc(DM_ROLE_MOBILE, BF_RPC_TOOL_PLUGIN_LIST, "{}", &stCap);
    B_CHECK_EQ(stCap.iRc, DM_OK);
    {
      const char *pcRace = strstr(stCap.acJson, "\"id\":\"demo-race\"");
      const char *pcEnd = (NULL != pcRace) ? strchr(pcRace, '}') : NULL;
      B_CHECK((NULL != pcRace) && (NULL != pcEnd));
      {
        const char *pcDis = strstr(pcRace, "\"enabled\":false");
        const char *pcStop = strstr(pcRace, "\"loopbackPort\":0,\"running\":false");
        B_CHECK((NULL != pcDis) && (pcDis < pcEnd));
        B_CHECK((NULL != pcStop) && (pcStop < pcEnd));
      }
    }
    printf("[PASS] TC-BF693-08 P1-2 disable-during-launch cancels waiter with DM_PERM & guards "
           "late probe\n");
  }

  /* ==================== TC-BF693-05: Host MCP/Skill Scan + 5733 Async RPC ==================== */
  test_tc_bf693_05_host_scan(acRoot);
  run_rpc(DM_ROLE_MOBILE, BF_RPC_TOOL_HOST_ASSETS_SCAN, "{\"kind\":\"all\"}", &stCap);
  B_CHECK_EQ(stCap.iRc, DM_OK);
  B_CHECK(NULL != strstr(stCap.acJson, "\"mcp\":["));
  B_CHECK(NULL != strstr(stCap.acJson, "\"skills\":["));
  printf("[PASS] TC-BF693-05b RPC 5733 async dispatch via DM_ROLE_MOBILE\n");

  /* ==================== TC-BF693-09: Thin Adapter Parity with biz/tool Engines
   * ==================== */
  {
    bf_jbuf_st stRpcOut, stBizOut;
    bf__rpc_plugin_proxy_target_st stRpcTgt;
    bf_tool_plugin_proxy_target_st stBizTgt;
    B_CHECK_EQ(bf_jbuf_init(&stRpcOut, 512u, DM_MEM_TAG_SCENARIO), DM_OK);
    B_CHECK_EQ(bf_jbuf_init(&stBizOut, 512u, DM_MEM_TAG_SCENARIO), DM_OK);
    B_CHECK_EQ(bf__rpc_host_scan_build_json(acHomeDir, "all", &stRpcOut), DM_OK);
    B_CHECK_EQ(bf_biz_tool_host_scan_build_json(acHomeDir, "all", &stBizOut), DM_OK);
    B_CHECK_EQ(stRpcOut.uLen, stBizOut.uLen);
    B_CHECK(0 == memcmp(stRpcOut.pcBuf, stBizOut.pcBuf, stRpcOut.uLen));
    bf_jbuf_fini(&stRpcOut);
    bf_jbuf_fini(&stBizOut);

    B_CHECK(DM_TRUE == bf__rpc_plugin_resolve_direct("demo-dao", &stRpcTgt));
    B_CHECK(DM_TRUE == bf_biz_tool_plugin_resolve_direct("demo-dao", &stBizTgt));
    B_CHECK(0 == strcmp(stRpcTgt.acPluginID, stBizTgt.acPluginID));
    B_CHECK(0 == strcmp(stRpcTgt.acMode, stBizTgt.acMode));
    B_CHECK_EQ(stRpcTgt.u16Port, stBizTgt.u16Port);
    printf("[PASS] TC-BF693-09 thin rpc adapter parity with biz/tool plugin & host_scan\n");
  }

  /* Clean teardown & 0B leak check */
  dm_close((dm_handle_st *)&g_stMockSrv, mock_srv_closed);
  bf_api_local_rpc_fini();
  test_tc_bf1012_plugin_env_blocklist_and_dao_root(acRoot);
  dm_link_fini();
  bf_biz_tool_fini();
  bf_biz_workspace_fini();
  bf_biz_chat_fini();
  bf_svc_sync_fini();
  bf_svc_blob_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  drain_loop();
  dm_db_close();
  drain_loop();
  (void)dm_loop_close(dm_default_loop());

  if (bHadOrigHome)
    (void)dm_os_setenv("HOME", acOrigHome);
  if (bHadOrigUserProf)
    (void)dm_os_setenv("USERPROFILE", acOrigUserProf);
  else
    (void)dm_os_unsetenv("USERPROFILE");
  (void)dm_os_unsetenv("BOTFLOW_PLUGIN_DIRS");
  (void)dm_fs_rm_rf(acRoot);

  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    (void)fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("[OK] test_bf693_plugin_host_scan all passed (leaked_bytes=0)\n");
  return 0;
}
