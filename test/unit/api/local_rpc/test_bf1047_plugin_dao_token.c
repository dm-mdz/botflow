/**
 ******************************************************************************
 * @file    test_bf1047_plugin_dao_token.c
 * @brief   BF-1047 unit tests: real dao serve-<port>.json user-role token extraction,
 *          cross-platform DAO_LOCAL_DIR / LOCALAPPDATA / HOME lookup, header injection
 *          rejection, and /plugin/<ticket>/<id>/api/... server-side X-Dao-Token proxy auth.
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/tool/bf_biz_tool_plugin.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define B_CHECK(cond)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define B_CHECK_EQ(a, b)                                                                           \
  do                                                                                               \
  {                                                                                                \
    long long _a = (long long)(a), _b = (long long)(b);                                            \
    if (_a != _b)                                                                                  \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _a, #b,    \
              _b);                                                                                 \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct
{
  bool_t bDone;
  int iRc;
  char acJson[4096];
} rpc_cap_st;

static void on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                        dm_io void *pvUser)
{
  rpc_cap_st *pstC = (rpc_cap_st *)pvUser;
  size_t uCp = (uLen < (sizeof(pstC->acJson) - 1u)) ? uLen : (sizeof(pstC->acJson) - 1u);
  pstC->bDone = DM_TRUE;
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCp > 0u))
    memcpy(pstC->acJson, pcJson, uCp);
  pstC->acJson[uCp] = '\0';
}

static void drain_loop(void)
{
  int iN = 0;
  for (iN = 0; iN < 12; iN++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void run_rpc(dm_in uint32 u32Role, dm_in uint32 u32Method, dm_in const char *pcJson,
                    dm_out rpc_cap_st *pstC)
{
  int iSpin = 0;
  memset(pstC, 0, sizeof(*pstC));
  B_CHECK_EQ(bf_api_local_rpc_dispatch_async(u32Role, 0u, u32Method, pcJson, strlen(pcJson),
                                             on_rpc_done, pstC),
             DM_OK);
  while (!pstC->bDone && (iSpin++ < 800))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    bf_biz_tool_plugin_poll_tick();
  }
  B_CHECK(pstC->bDone);
}

static void write_file_str(dm_in const char *pcPath, dm_in const char *pcBody)
{
  B_CHECK_EQ(dm_fs_write_atomic(pcPath, pcBody, strlen(pcBody), 0600), DM_OK);
}

/* ==================== Strict Mock dao serve (verifies exact X-Dao-Token) ==================== */

typedef struct
{
  dm_tcp_st stTcp;
  char acReq[4096];
  size_t uLen;
} mock_cli_st;

static dm_tcp_st g_stMockSrv;
static char g_acExpectedTok[128];
static char g_acLastReq[4096];
static uint32 g_u32MockHits = 0u;

static void mock_on_close(dm_io dm_handle_st *pstH)
{
  dm_free_tag(pstH);
}
static void mock_on_wr(dm_io dm_write_st *pstW, dm_in int iSt)
{
  dm_stream_st *pstS = pstW->handle;
  (void)iSt;
  dm_free_tag(pstW);
  if ((NULL != pstS) && !dm_is_closing((dm_handle_st *)pstS))
    dm_close((dm_handle_st *)pstS, mock_on_close);
}
static void mock_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  pstB->base = (char *)dm_malloc_tag(2048u, DM_MEM_TAG_SCENARIO);
  pstB->len = 2048u;
}
static void mock_send(dm_io mock_cli_st *pstC, dm_in const char *pcResp)
{
  size_t uL = strlen(pcResp);
  char *pcBuf = (char *)dm_malloc_tag(uL, DM_MEM_TAG_SCENARIO);
  dm_write_st *pstW = (dm_write_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);
  dm_buf_st stB;
  memcpy(pcBuf, pcResp, uL);
  stB = dm_buf_init(pcBuf, (unsigned int)uL);
  if (0 != dm_write(pstW, (dm_stream_st *)&pstC->stTcp, &stB, 1u, mock_on_wr))
  {
    dm_free_tag(pstW);
    dm_close((dm_handle_st *)&pstC->stTcp, mock_on_close);
  }
  dm_free_tag(pcBuf);
}
static void mock_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nR, dm_in const dm_buf_st *pstB)
{
  mock_cli_st *pstC = (mock_cli_st *)pstS;
  if (nR > 0)
  {
    size_t uAdd = ((pstC->uLen + (size_t)nR) < (sizeof(pstC->acReq) - 1u))
                      ? (size_t)nR
                      : (sizeof(pstC->acReq) - 1u - pstC->uLen);
    memcpy(pstC->acReq + pstC->uLen, pstB->base, uAdd);
    pstC->uLen += uAdd;
    pstC->acReq[pstC->uLen] = '\0';
  }
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
  if (nR <= 0)
  {
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
      dm_close((dm_handle_st *)&pstC->stTcp, mock_on_close);
    return;
  }
  if (NULL == strstr(pstC->acReq, "\r\n\r\n"))
    return;
  g_u32MockHits++;
  bf_str_copy(g_acLastReq, sizeof(g_acLastReq), pstC->acReq);
  if (0 == strncmp(pstC->acReq, "GET / ", 6u))
  {
    mock_send(pstC, "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                    "Content-Length: 42\r\nConnection: close\r\n\r\n"
                    "<html><head></head><body>dao</body></html>");
    return;
  }
  {
    char acNeed[160];
    (void)snprintf(acNeed, sizeof(acNeed), "X-Dao-Token: %s\r\n", g_acExpectedTok);
    if (('\0' != g_acExpectedTok[0]) && (NULL != strstr(pstC->acReq, acNeed)))
    {
      if (0 == strncmp(pstC->acReq, "GET /api/whoami ", 16u))
        mock_send(pstC, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                        "Content-Length: 31\r\nConnection: close\r\n\r\n"
                        "{\"role\":\"user\",\"label\":\"\xe7\x94\xa8\xe6\x88\xb7\"}");
      else if (0 == strncmp(pstC->acReq, "GET /api/ti-overview ", 21u))
        mock_send(pstC, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                        "Content-Length: 16\r\nConnection: close\r\n\r\n"
                        "{\"overview\":true}");
      else
        mock_send(pstC, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                        "Content-Length: 13\r\nConnection: close\r\n\r\n"
                        "{\"panels\":[]}");
    }
    else
    {
      static const char s_ac401[] =
          "HTTP/1.1 401 Unauthorized\r\nContent-Type: application/json\r\n"
          "Content-Length: 92\r\nConnection: close\r\n\r\n"
          "{\"ok\":false,\"error\":{\"code\":\"unauthorized\","
          "\"message\":\"invalid or missing X-Dao-Token / Authorization\"}}";
      mock_send(pstC, s_ac401);
    }
  }
}
static void mock_on_conn(dm_io dm_stream_st *pstSrv, dm_in int iSt)
{
  mock_cli_st *pstC = NULL;
  if (0 != iSt)
    return;
  pstC = (mock_cli_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  (void)dm_tcp_init(dm_default_loop(), &pstC->stTcp);
  if (0 == dm_accept(pstSrv, (dm_stream_st *)&pstC->stTcp))
    (void)dm_read_start((dm_stream_st *)&pstC->stTcp, mock_on_alloc, mock_on_read);
  else
    dm_close((dm_handle_st *)&pstC->stTcp, mock_on_close);
}
static uint16 start_mock_dao(void)
{
  struct sockaddr_in stA;
  struct sockaddr_storage stG;
  int iL = (int)sizeof(stG);
  B_CHECK_EQ(dm_tcp_init(dm_default_loop(), &g_stMockSrv), 0);
  (void)dm_ip4_addr("127.0.0.1", 0, &stA);
  B_CHECK_EQ(dm_tcp_bind(&g_stMockSrv, (const struct sockaddr *)&stA, 0u), 0);
  B_CHECK_EQ(dm_listen((dm_stream_st *)&g_stMockSrv, 16, mock_on_conn), 0);
  B_CHECK_EQ(dm_tcp_getsockname(&g_stMockSrv, (struct sockaddr *)&stG, &iL), 0);
  return ntohs(((const struct sockaddr_in *)&stG)->sin_port);
}

/* ==================== Simple Async Loopback HTTP Client ==================== */

typedef struct
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWr;
  const char *pcReq;
  char *pcOut;
  size_t uCap, uLen;
  bool_t bDone;
} http_cli_st;

static void hcli_on_close(dm_io dm_handle_st *pstH)
{
  ((http_cli_st *)pstH->data)->bDone = DM_TRUE;
}
static void hcli_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  pstB->base = (char *)dm_malloc_tag(4096u, DM_MEM_TAG_SCENARIO);
  pstB->len = 4096u;
}
static void hcli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nR, dm_in const dm_buf_st *pstB)
{
  http_cli_st *pstC = (http_cli_st *)pstS->data;
  if (nR > 0)
  {
    size_t uAdd = ((pstC->uLen + (size_t)nR) < (pstC->uCap - 1u)) ? (size_t)nR
                                                                  : (pstC->uCap - 1u - pstC->uLen);
    memcpy(pstC->pcOut + pstC->uLen, pstB->base, uAdd);
    pstC->uLen += uAdd;
    pstC->pcOut[pstC->uLen] = '\0';
  }
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
  if (nR < 0)
    dm_close((dm_handle_st *)&pstC->stTcp, hcli_on_close);
}
static void hcli_on_wr(dm_io dm_write_st *pstW, dm_in int iSt)
{
  (void)pstW;
  (void)iSt;
}
static void hcli_on_conn(dm_io dm_connect_st *pstConn, dm_in int iSt)
{
  http_cli_st *pstC = container_of(pstConn, http_cli_st, stConn);
  dm_buf_st stB;
  if (0 != iSt)
  {
    dm_close((dm_handle_st *)&pstC->stTcp, hcli_on_close);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, hcli_on_alloc, hcli_on_read);
  stB = dm_buf_init((char *)pstC->pcReq, (unsigned int)strlen(pstC->pcReq));
  (void)dm_write(&pstC->stWr, (dm_stream_st *)&pstC->stTcp, &stB, 1u, hcli_on_wr);
}
static void http_roundtrip(dm_in uint16 u16Port, dm_in const char *pcReq, dm_out char *pcOut,
                           dm_in size_t uCap)
{
  http_cli_st stC;
  struct sockaddr_in stA;
  int iSpin = 0;
  memset(&stC, 0, sizeof(stC));
  pcOut[0] = '\0';
  stC.pcReq = pcReq;
  stC.pcOut = pcOut;
  stC.uCap = uCap;
  B_CHECK_EQ(dm_tcp_init(dm_default_loop(), &stC.stTcp), 0);
  stC.stTcp.data = &stC;
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stA);
  B_CHECK_EQ(dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stA, hcli_on_conn),
             0);
  while (!stC.bDone && (iSpin++ < 800))
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  B_CHECK(stC.bDone);
}

static void save_env(dm_in const char *pcK, dm_out char *pcOut, dm_in size_t uCap,
                     dm_out bool_t *pbHad)
{
  size_t uSz = uCap;
  pcOut[0] = '\0';
  *pbHad = (0 == dm_os_getenv(pcK, pcOut, &uSz)) ? DM_TRUE : DM_FALSE;
}
static void restore_env(dm_in const char *pcK, dm_in const char *pcVal, dm_in bool_t bHad)
{
  if (DM_TRUE == bHad)
    (void)dm_os_setenv(pcK, pcVal);
  else
    (void)dm_os_unsetenv(pcK);
}

static uint16 alloc_ephemeral_port(void)
{
  dm_tcp_st stT;
  struct sockaddr_in stA;
  struct sockaddr_storage stG;
  int iL = (int)sizeof(stG);
  uint16 u16P = 0u;
  B_CHECK_EQ(dm_tcp_init(dm_default_loop(), &stT), 0);
  (void)dm_ip4_addr("127.0.0.1", 0, &stA);
  B_CHECK_EQ(dm_tcp_bind(&stT, (const struct sockaddr *)&stA, 0u), 0);
  B_CHECK_EQ(dm_tcp_getsockname(&stT, (struct sockaddr *)&stG, &iL), 0);
  u16P = ntohs(((const struct sockaddr_in *)&stG)->sin_port);
  dm_close((dm_handle_st *)&stT, NULL);
  drain_loop();
  return u16P;
}

int main(void)
{
  char acTmp[384], acRoot[512], acData[560], acBlob[560], acDb[600], acHome[560];
  char acWinLocal[560], acDaoDir[560], acBuiltin[560], acPath[700], acJson[1024];
  char acReq[1024], acResp[4096], acTik[33];
  char acOrigHome[512], acOrigUp[512], acOrigLa[512], acOrigDl[512], acOrigPd[512];
  bool_t bHadHome = DM_FALSE, bHadUp = DM_FALSE, bHadLa = DM_FALSE, bHadDl = DM_FALSE,
         bHadPd = DM_FALSE;
  size_t uTmp = sizeof(acTmp);
  uint16 u16MockPort = 0u, u16HttpPort = 0u;
  bf_svc_blob_opt_st stBlobOpt;
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_tool_opt_st stToolOpt;
  bf_api_local_rpc_opt_st stOpt;
  rpc_cap_st stCap;
  dm_json_doc_t *pstDoc = NULL;

  B_CHECK_EQ(dm_os_tmpdir(acTmp, &uTmp), 0);
  (void)snprintf(acRoot, sizeof(acRoot), "%s/bf1047_dao_tok_%llu", acTmp,
                 (unsigned long long)bf_now_utc_ms());
  (void)snprintf(acData, sizeof(acData), "%s/data", acRoot);
  (void)snprintf(acBlob, sizeof(acBlob), "%s/blobs", acRoot);
  (void)snprintf(acDb, sizeof(acDb), "%s/test.db", acRoot);
  (void)snprintf(acHome, sizeof(acHome), "%s/home", acRoot);
  (void)snprintf(acWinLocal, sizeof(acWinLocal), "%s/win_localappdata", acRoot);
  (void)snprintf(acDaoDir, sizeof(acDaoDir), "%s/custom_dao_local", acRoot);
  (void)snprintf(acBuiltin, sizeof(acBuiltin), "%s/builtin", acRoot);
  B_CHECK_EQ(dm_fs_mkdir_p(acData, 0700), DM_OK);
  B_CHECK_EQ(dm_fs_mkdir_p(acBlob, 0700), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/.dao-local", acHome);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/dao", acWinLocal);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);
  B_CHECK_EQ(dm_fs_mkdir_p(acDaoDir, 0700), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/dao-botflow", acBuiltin);
  B_CHECK_EQ(dm_fs_mkdir_p(acPath, 0700), DM_OK);

  save_env("HOME", acOrigHome, sizeof(acOrigHome), &bHadHome);
  save_env("USERPROFILE", acOrigUp, sizeof(acOrigUp), &bHadUp);
  save_env("LOCALAPPDATA", acOrigLa, sizeof(acOrigLa), &bHadLa);
  save_env("DAO_LOCAL_DIR", acOrigDl, sizeof(acOrigDl), &bHadDl);
  save_env("BOTFLOW_PLUGIN_DIRS", acOrigPd, sizeof(acOrigPd), &bHadPd);
  (void)dm_os_setenv("HOME", acHome);
  (void)dm_os_setenv("USERPROFILE", acHome);
  (void)dm_os_unsetenv("LOCALAPPDATA");
  (void)dm_os_unsetenv("DAO_LOCAL_DIR");
  (void)dm_os_setenv("BOTFLOW_PLUGIN_DIRS", acBuiltin);

  u16MockPort = start_mock_dao();
  (void)snprintf(acPath, sizeof(acPath), "%s/dao-botflow/manifest.json", acBuiltin);
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"id\":\"dao-botflow\",\"name\":\"dao\",\"version\":\"1.0.0\","
                 "\"mode\":\"loopback\",\"portMode\":\"fixed\",\"loopbackPort\":%u,"
                 "\"entry\":\"http://127.0.0.1:%u\",\"trusted\":true,\"enabled\":true}",
                 (unsigned)u16MockPort, (unsigned)u16MockPort);
  write_file_str(acPath, acJson);

  /* 1. Real dao serve-<port>.json schema (UTF-8 "用户" + "roles":{"用户":...}, NO "/token") */
  bf_str_copy(g_acExpectedTok, sizeof(g_acExpectedTok),
              "aa11bb22cc33dd44ee55ff6600112233445566778899aabb");
  (void)snprintf(acPath, sizeof(acPath), "%s/.dao-local/serve-%u.json", acHome,
                 (unsigned)u16MockPort);
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"port\":%u,\"\xe6\x80\xbb\xe7\x9b\x91\":\"director-secret-must-not-use\","
                 "\"\xe7\x94\xa8\xe6\x88\xb7\":\"%s\","
                 "\"roles\":{\"\xe6\x80\xbb\xe7\x9b\x91\":\"director-secret-must-not-use\","
                 "\"\xe7\x94\xa8\xe6\x88\xb7\":\"%s\"},\"post_secret\":\"post-sec\"}",
                 (unsigned)u16MockPort, g_acExpectedTok, g_acExpectedTok);
  write_file_str(acPath, acJson);

  u16HttpPort = alloc_ephemeral_port();
  B_CHECK_EQ(dm_link_init(), DM_OK);
  B_CHECK_EQ(dm_db_open(acDb), DM_OK);
  dm_set_init_phase(DM_TRUE);
  B_CHECK_EQ(bf_svc_push_init(NULL), DM_OK);
  B_CHECK_EQ(bf_svc_sec_init(NULL), DM_OK);
  memset(&stBlobOpt, 0, sizeof(stBlobOpt));
  stBlobOpt.pcDataDir = acBlob;
  B_CHECK_EQ(bf_svc_blob_init(&stBlobOpt), DM_OK);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev-primary";
  B_CHECK_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  B_CHECK_EQ(bf_biz_chat_init(NULL), DM_OK);
  B_CHECK_EQ(bf_biz_workspace_init(NULL), DM_OK);
  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acData;
  B_CHECK_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalHost = "127.0.0.1";
  stOpt.pcDataDir = acData;
  stOpt.u16HttpPort = u16HttpPort;
  stOpt.pcLocalDeviceID = "dev-primary";
  stOpt.pcAuthToken = "bf1047-auth-token";
  B_CHECK_EQ(bf_api_local_rpc_init(&stOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Launch via DM_ROLE_MOBILE -> ZERO dao token leaked in 5732 response */
  run_rpc(DM_ROLE_MOBILE, BF_RPC_TOOL_PLUGIN_LAUNCH, "{\"plugin_id\":\"dao-botflow\"}", &stCap);
  B_CHECK_EQ(stCap.iRc, DM_OK);
  B_CHECK(NULL == strstr(stCap.acJson, g_acExpectedTok));
  B_CHECK(NULL == strstr(stCap.acJson, "director-secret-must-not-use"));
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 4096u, NULL);
  B_CHECK(NULL != pstDoc);
  bf_str_copy(acTik, sizeof(acTik), dm_json_str(dm_json_doc_root(pstDoc), "/proxy_ticket", ""));
  B_CHECK_EQ(strlen(acTik), 32u);
  dm_json_doc_free(pstDoc);

  /* Proxied /api/whoami, /api/ti-overview, /api/flow-panels all return HTTP 200 (0 HTTP 401!) */
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/%s/dao-botflow/api/whoami HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nX-Dao-Token: botflow-proxy\r\nConnection: close\r\n\r\n",
                 acTik, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));
  B_CHECK(NULL != strstr(acResp, "\"role\":\"user\""));
  B_CHECK(NULL == strstr(g_acLastReq, "botflow-proxy"));
  B_CHECK(NULL == strstr(g_acLastReq, "director-secret-must-not-use"));

  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/%s/dao-botflow/api/ti-overview HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nX-Dao-Token: botflow-proxy\r\nConnection: close\r\n\r\n",
                 acTik, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));
  B_CHECK(NULL != strstr(acResp, "\"overview\":true"));

  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/%s/dao-botflow/api/flow-panels HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nX-Dao-Token: botflow-proxy\r\nConnection: close\r\n\r\n",
                 acTik, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));
  B_CHECK(NULL != strstr(acResp, "\"panels\":[]"));

  /* 2. Negative auth: invalid ticket returns 403 and NEVER forwards to upstream */
  g_u32MockHits = 0u;
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/00000000000000000000000000000000/dao-botflow/api/whoami HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                 (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 403", 12u));
  B_CHECK_EQ(g_u32MockHits, 0u);

  /* 3. Nested roles["用户"]-only schema (without top-level "用户") + whitespace trim */
  bf_str_copy(g_acExpectedTok, sizeof(g_acExpectedTok), "roles-only-user-token-bf1047");
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"port\":%u,\"roles\":{\"\xe7\x94\xa8\xe6\x88\xb7\":\" %s \"}}",
                 (unsigned)u16MockPort, g_acExpectedTok);
  write_file_str(acPath, acJson);
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /plugin/%s/dao-botflow/api/whoami HTTP/1.1\r\n"
                 "Host: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                 acTik, (unsigned)u16HttpPort);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));

  /* 4. Win11 LOCALAPPDATA/dao/serve-<port>.json precedence over HOME */
  (void)dm_os_setenv("LOCALAPPDATA", acWinLocal);
  bf_str_copy(g_acExpectedTok, sizeof(g_acExpectedTok), "win11-localappdata-dao-user-tok");
  (void)snprintf(acPath, sizeof(acPath), "%s/dao/serve-%u.json", acWinLocal, (unsigned)u16MockPort);
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"port\":%u,\"roles\":{\"\xe7\x94\xa8\xe6\x88\xb7\":\"%s\"}}",
                 (unsigned)u16MockPort, g_acExpectedTok);
  write_file_str(acPath, acJson);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));

  /* 5. DAO_LOCAL_DIR precedence over LOCALAPPDATA + header-injection CRLF rejected cleanly */
  (void)dm_os_setenv("DAO_LOCAL_DIR", acDaoDir);
  (void)snprintf(acPath, sizeof(acPath), "%s/serve-%u.json", acDaoDir, (unsigned)u16MockPort);
  write_file_str(acPath, "{\"port\":1,\"\xe7\x94\xa8\xe6\x88\xb7\":\"bad\\r\\nX-Injected: 1\"}");
  /* CRLF token in DAO_LOCAL_DIR must be rejected (falls back to valid LOCALAPPDATA token) */
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));
  B_CHECK(NULL == strstr(g_acLastReq, "X-Injected"));

  bf_str_copy(g_acExpectedTok, sizeof(g_acExpectedTok), "dao-local-dir-user-token-bf1047");
  (void)snprintf(acJson, sizeof(acJson), "{\"port\":%u,\"\xe7\x94\xa8\xe6\x88\xb7\":\"%s\"}",
                 (unsigned)u16MockPort, g_acExpectedTok);
  write_file_str(acPath, acJson);
  http_roundtrip(u16HttpPort, acReq, acResp, sizeof(acResp));
  B_CHECK(0 == strncmp(acResp, "HTTP/1.1 200", 12u));

  /* 6. Env builder propagates DAO_LOCAL_DIR to spawned dao serve */
  {
    bf_tool_plugin_env_st stEnv;
    uint32 uI = 0u;
    bool_t bSawDaoLocal = DM_FALSE;
    B_CHECK_EQ(bf_biz_tool_plugin_build_env(u16MockPort, &stEnv), DM_OK);
    for (uI = 0u; uI < stEnv.u32Count; uI++)
      if ((NULL != stEnv.apcEntries[uI]) &&
          (0 == strncmp(stEnv.apcEntries[uI], "DAO_LOCAL_DIR=", 14u)))
        bSawDaoLocal = (0 == strcmp(stEnv.apcEntries[uI] + 14u, acDaoDir)) ? DM_TRUE : DM_FALSE;
    B_CHECK(bSawDaoLocal);
    bf_biz_tool_plugin_free_env(&stEnv);
  }

  dm_close((dm_handle_st *)&g_stMockSrv, NULL);
  bf_api_local_rpc_fini();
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

  restore_env("HOME", acOrigHome, bHadHome);
  restore_env("USERPROFILE", acOrigUp, bHadUp);
  restore_env("LOCALAPPDATA", acOrigLa, bHadLa);
  restore_env("DAO_LOCAL_DIR", acOrigDl, bHadDl);
  restore_env("BOTFLOW_PLUGIN_DIRS", acOrigPd, bHadPd);
  (void)dm_fs_rm_rf(acRoot);

  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    (void)fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("ALL BF-1047 PLUGIN DAO TOKEN TESTS PASSED (leaked=0B)\n");
  return 0;
}
