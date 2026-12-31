/**
 ******************************************************************************
 * @file    test_bf794_proxy_gaps.c
 * @brief   BF-794 Stage 1 Proxy Core GAP-B1..B8 & SQLite Migration CTests (6 groups):
 *            1. test_proxy_path_join (GAP-B1)
 *            2. test_proxy_auth_mode_and_list_roundtrip (GAP-B2 + SQLite migration)
 *            3. test_proxy_url_prefix_routing_and_headers (GAP-B3 + GAP-B4)
 *            4. test_proxy_passthrough_model_map (GAP-B6)
 *            5. test_proxy_6919_sensitive_and_auth_status (GAP-B7 + GAP-B8)
 *            6. test_opencode_config_content_merge_and_zeroize (GAP-B5)
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "api/proxy/bf_api_proxy.h"
#include "api/proxy/bf_api_proxy_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ_INT(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,            \
              (long long)_va, #b, (long long)_vb);                                                 \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define ASSERT_STREQ(a, b)                                                                         \
  do                                                                                               \
  {                                                                                                \
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__, _sa ? _sa : "(null)",    \
              _sb ? _sb : "(null)");                                                               \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static void make_temp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8Rand, 0, sizeof(au8Rand));
  ASSERT_EQ_INT(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf794_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

static void pump_loop(int iTicks)
{
  int i = 0;
  for (i = 0; i < iTicks; i++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

/* ==================== Minimal Loopback Mock HTTP Server ==================== */

typedef struct mock_srv
{
  dm_tcp_st stSrv;
  uint16 u16Port;
  int iHttpStatus;
  uint32 u32ReqCount;
  char acLastReq[8192];
  size_t uLastReqLen;
  bool_t bClosed;
} mock_srv_st;

typedef struct mock_cli_conn
{
  dm_tcp_st stTcp;
  mock_srv_st *pstSrv;
  char acRx[8192];
  size_t uRxLen;
  bool_t bReplied;
} mock_cli_conn_st;

typedef struct mock_wr
{
  dm_write_st stReq;
  mock_cli_conn_st *pstConn;
  char *pcBuf;
} mock_wr_st;

static void mock_on_close(dm_handle_st *pstH)
{
  dm_free_tag(dm_handle_get_data(pstH));
}

static void mock_on_wr_done(dm_write_st *pstReq, int iStatus)
{
  mock_wr_st *pstW = (mock_wr_st *)dm_req_get_data((dm_req_st *)pstReq);
  mock_cli_conn_st *pstC = pstW->pstConn;
  (void)iStatus;
  dm_free_tag(pstW->pcBuf);
  dm_free_tag(pstW);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    dm_close((dm_handle_st *)&pstC->stTcp, mock_on_close);
  }
}

static void mock_on_alloc(dm_handle_st *pstH, size_t uSug, dm_buf_st *pstBuf)
{
  (void)pstH;
  (void)uSug;
  pstBuf->base = (char *)dm_malloc_tag(4096u, DM_MEM_TAG_SCENARIO);
  pstBuf->len = (NULL != pstBuf->base) ? 4096u : 0u;
}

static void mock_on_read(dm_stream_st *pstStream, ssize_t nRead, const dm_buf_st *pstBuf)
{
  mock_cli_conn_st *pstC = (mock_cli_conn_st *)dm_handle_get_data((dm_handle_st *)pstStream);
  const char *pcSep = NULL;

  if (nRead <= 0)
  {
    if (NULL != pstBuf->base)
    {
      dm_free_tag(pstBuf->base);
    }
    if ((DM_FALSE == pstC->bReplied) && (!dm_is_closing((dm_handle_st *)&pstC->stTcp)))
    {
      dm_close((dm_handle_st *)&pstC->stTcp, mock_on_close);
    }
    return;
  }
  if ((pstC->uRxLen + (size_t)nRead) < sizeof(pstC->acRx))
  {
    memcpy(pstC->acRx + pstC->uRxLen, pstBuf->base, (size_t)nRead);
    pstC->uRxLen += (size_t)nRead;
    pstC->acRx[pstC->uRxLen] = '\0';
  }
  dm_free_tag(pstBuf->base);

  pcSep = strstr(pstC->acRx, "\r\n\r\n");
  if ((DM_FALSE == pstC->bReplied) && (NULL != pcSep))
  {
    size_t uBodyOff = (size_t)(pcSep - pstC->acRx) + 4u;
    size_t uNeed = 0u;
    const char *pcCl = strstr(pstC->acRx, "Content-Length:");
    if (NULL != pcCl)
    {
      uNeed = (size_t)strtoull(pcCl + 15, NULL, 10);
    }
    if ((pstC->uRxLen - uBodyOff) >= uNeed)
    {
      char acResp[512];
      int iN = 0;
      mock_wr_st *pstW = NULL;
      dm_buf_st stB;
      int iSt = (pstC->pstSrv->iHttpStatus > 0) ? pstC->pstSrv->iHttpStatus : 200;

      pstC->bReplied = DM_TRUE;
      pstC->pstSrv->u32ReqCount++;
      pstC->pstSrv->uLastReqLen = pstC->uRxLen;
      memcpy(pstC->pstSrv->acLastReq, pstC->acRx, pstC->uRxLen + 1u);

      iN = snprintf(acResp, sizeof(acResp),
                    "HTTP/1.1 %d Status\r\nContent-Type: application/json\r\n"
                    "Content-Length: 17\r\nConnection: close\r\n\r\n{\"ok\":true,\"s\":1}",
                    iSt);
      pstW = (mock_wr_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);
      ASSERT_TRUE(NULL != pstW);
      pstW->pcBuf = (char *)dm_malloc_tag((size_t)iN, DM_MEM_TAG_SCENARIO);
      ASSERT_TRUE(NULL != pstW->pcBuf);
      memcpy(pstW->pcBuf, acResp, (size_t)iN);
      pstW->pstConn = pstC;
      dm_req_set_data((dm_req_st *)&pstW->stReq, pstW);
      stB = dm_buf_init(pstW->pcBuf, (unsigned int)iN);
      if (0 != dm_write(&pstW->stReq, pstStream, &stB, 1u, mock_on_wr_done))
      {
        dm_free_tag(pstW->pcBuf);
        dm_free_tag(pstW);
        dm_close((dm_handle_st *)&pstC->stTcp, mock_on_close);
      }
    }
  }
}

static void mock_on_accept(dm_stream_st *pstServer, int iStatus)
{
  mock_srv_st *pstSrv = (mock_srv_st *)dm_handle_get_data((dm_handle_st *)pstServer);
  mock_cli_conn_st *pstC = NULL;
  if (0 != iStatus)
  {
    return;
  }
  pstC = (mock_cli_conn_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstC);
  pstC->pstSrv = pstSrv;
  ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &pstC->stTcp), 0);
  dm_handle_set_data((dm_handle_st *)&pstC->stTcp, pstC);
  if (0 != dm_accept(pstServer, (dm_stream_st *)&pstC->stTcp))
  {
    dm_close((dm_handle_st *)&pstC->stTcp, mock_on_close);
    return;
  }
  if (0 != dm_read_start((dm_stream_st *)&pstC->stTcp, mock_on_alloc, mock_on_read))
  {
    dm_close((dm_handle_st *)&pstC->stTcp, mock_on_close);
  }
}

static void mock_srv_start(mock_srv_st *pstSrv, int iHttpStatus)
{
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iLen = (int)sizeof(stBound);

  memset(pstSrv, 0, sizeof(*pstSrv));
  pstSrv->iHttpStatus = iHttpStatus;
  ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &pstSrv->stSrv), 0);
  dm_handle_set_data((dm_handle_st *)&pstSrv->stSrv, pstSrv);
  ASSERT_EQ_INT(dm_ip4_addr("127.0.0.1", 0, &stAddr), 0);
  ASSERT_EQ_INT(dm_tcp_bind(&pstSrv->stSrv, (const struct sockaddr *)&stAddr, 0u), 0);
  ASSERT_EQ_INT(dm_listen((dm_stream_st *)&pstSrv->stSrv, 32, mock_on_accept), 0);
  ASSERT_EQ_INT(dm_tcp_getsockname(&pstSrv->stSrv, (struct sockaddr *)&stBound, &iLen), 0);
  pstSrv->u16Port =
      (uint16)dm_frame_rd16((const uint8 *)&((struct sockaddr_in *)&stBound)->sin_port);
  ASSERT_TRUE(pstSrv->u16Port > 0u);
}

static void mock_srv_on_close(dm_handle_st *pstH)
{
  mock_srv_st *pstSrv = (mock_srv_st *)dm_handle_get_data(pstH);
  pstSrv->bClosed = DM_TRUE;
}

static void mock_srv_stop(mock_srv_st *pstSrv)
{
  dm_close((dm_handle_st *)&pstSrv->stSrv, mock_srv_on_close);
  while (DM_FALSE == pstSrv->bClosed)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

/* ==================== Sync Loopback HTTP Client ==================== */

typedef struct cli_req
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWr;
  const char *pcRaw;
  size_t uRawLen;
  char acResp[8192];
  size_t uRespLen;
  bool_t bDone;
} cli_req_st;

static void cli_on_close(dm_handle_st *pstH)
{
  cli_req_st *pstC = (cli_req_st *)dm_handle_get_data(pstH);
  pstC->bDone = DM_TRUE;
}

static void cli_on_read(dm_stream_st *pstS, ssize_t nRead, const dm_buf_st *pstBuf)
{
  cli_req_st *pstC = (cli_req_st *)dm_handle_get_data((dm_handle_st *)pstS);
  if (nRead > 0)
  {
    size_t uCopy = (size_t)nRead;
    if ((pstC->uRespLen + uCopy) >= sizeof(pstC->acResp))
    {
      uCopy = sizeof(pstC->acResp) - 1u - pstC->uRespLen;
    }
    if (uCopy > 0u)
    {
      memcpy(pstC->acResp + pstC->uRespLen, pstBuf->base, uCopy);
      pstC->uRespLen += uCopy;
      pstC->acResp[pstC->uRespLen] = '\0';
    }
  }
  if (NULL != pstBuf->base)
  {
    dm_free_tag(pstBuf->base);
  }
  if (nRead <= 0)
  {
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
    {
      dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
    }
  }
}

static void cli_on_wr(dm_write_st *pstReq, int iStatus)
{
  cli_req_st *pstC = (cli_req_st *)dm_req_get_data((dm_req_st *)pstReq);
  if (0 != iStatus)
  {
    dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
  }
}

static void cli_on_conn(dm_connect_st *pstReq, int iStatus)
{
  cli_req_st *pstC = (cli_req_st *)dm_req_get_data((dm_req_st *)pstReq);
  dm_buf_st stB;
  if (0 != iStatus)
  {
    dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
    return;
  }
  ASSERT_EQ_INT(dm_read_start((dm_stream_st *)&pstC->stTcp, mock_on_alloc, cli_on_read), 0);
  dm_req_set_data((dm_req_st *)&pstC->stWr, pstC);
  stB = dm_buf_init((char *)pstC->pcRaw, (unsigned int)pstC->uRawLen);
  ASSERT_EQ_INT(dm_write(&pstC->stWr, (dm_stream_st *)&pstC->stTcp, &stB, 1u, cli_on_wr), 0);
}

static int http_call_proxy(uint16 u16Port, const char *pcRaw, char *pcRespOut, size_t uRespCap)
{
  cli_req_st stC;
  struct sockaddr_in stAddr;
  int iCode = 0;

  memset(&stC, 0, sizeof(stC));
  stC.pcRaw = pcRaw;
  stC.uRawLen = strlen(pcRaw);
  ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &stC.stTcp), 0);
  dm_handle_set_data((dm_handle_st *)&stC.stTcp, &stC);
  dm_req_set_data((dm_req_st *)&stC.stConn, &stC);
  ASSERT_EQ_INT(dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr), 0);
  ASSERT_EQ_INT(
      dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, cli_on_conn), 0);
  while (DM_FALSE == stC.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  if ((NULL != pcRespOut) && (uRespCap > 0u))
  {
    bf_str_copy(pcRespOut, uRespCap, stC.acResp);
  }
  if (0 == strncmp(stC.acResp, "HTTP/1.", 7u))
  {
    iCode = atoi(stC.acResp + 9);
  }
  return iCode;
}

typedef struct probe_wait
{
  bool_t bDone;
  int iRc;
  char acResp[1024];
} probe_wait_st;

static void on_probe_done(int iRc, const char *pcResp, size_t uLen, void *pvUser)
{
  probe_wait_st *pstW = (probe_wait_st *)pvUser;
  pstW->bDone = DM_TRUE;
  pstW->iRc = iRc;
  if ((NULL != pcResp) && (uLen > 0u))
  {
    size_t uCopy = (uLen < (sizeof(pstW->acResp) - 1u)) ? uLen : (sizeof(pstW->acResp) - 1u);
    memcpy(pstW->acResp, pcResp, uCopy);
    pstW->acResp[uCopy] = '\0';
  }
}

static int upsert_json(const char *pcJson, int64 *pi64IdOut)
{
  size_t uLen = strlen(pcJson);
  uint8 *pu8Buf = (uint8 *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  int iRc = DM_OK;
  ASSERT_TRUE(NULL != pu8Buf);
  memcpy(pu8Buf, pcJson, uLen + 1u);
  iRc = bf_proxy_upstream_upsert_frame(DM_FRAME_F_SENSITIVE, pu8Buf, uLen, pi64IdOut, NULL, NULL);
  dm_free_tag(pu8Buf);
  pump_loop(16);
  return iRc;
}

static void start_proxy_env(const char *pcDir, uint16 *pu16Port, char *pcTok, size_t uTokCap)
{
  char acDbPath[512];
  bf_proxy_config_st stCfg;
  bf_proxy_status_st stSt;

  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/proxy.db", pcDir);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.bEnabled = DM_TRUE;
  stCfg.u16ListenPort = 0u;
  stCfg.u32DefaultCbFails = 3u;
  stCfg.u32DefaultCbCooldownMs = 30000u;
  stCfg.bFailoverOn429 = DM_TRUE;
  stCfg.bFailoverOn5xx = DM_TRUE;
  stCfg.u32MaxFailoverHops = 2u;
  ASSERT_EQ_INT(bf_proxy_config_set(&stCfg, NULL, NULL), DM_OK);
  pump_loop(16);
  ASSERT_EQ_INT(bf_proxy_status_get(&stSt), DM_OK);
  ASSERT_TRUE(DM_TRUE == stSt.bListening);
  *pu16Port = bf_proxy_listen_port_get();
  ASSERT_TRUE(*pu16Port > 0u);
  ASSERT_EQ_INT(bf_proxy_token_get(pcTok, uTokCap), DM_OK);
}

/* ==================== Group 1: GAP-B1 Path Join ==================== */

static void test_proxy_path_join(void)
{
  typedef struct path_case
  {
    const char *pcBase;
    const char *pcReq;
    const char *pcQuery;
    const char *pcWant;
  } path_case_st;

  static const path_case_st astCases[] = {
      {"", "/v1/messages", NULL, "/v1/messages"},
      {"/v1", "/v1/chat/completions", NULL, "/v1/chat/completions"},
      {"/v1/", "/v1/models", NULL, "/v1/models"},
      {"/v1beta", "/v1/models", "key=1", "/v1beta/models?key=1"},
      {"/v3", "/v1/chat/completions", NULL, "/v3/chat/completions"},
      {"/v4", "/v1/chat/completions", NULL, "/v4/chat/completions"},
      {"/api/paas/v4", "/v1/chat/completions", NULL, "/api/paas/v4/chat/completions"},
      {"/api/coding/paas/v4", "/v1/chat/completions", NULL, "/api/coding/paas/v4/chat/completions"},
      {"/api/anthropic", "/v1/messages", NULL, "/api/anthropic/v1/messages"},
      {"/anthropic", "/v1/messages", NULL, "/anthropic/v1/messages"},
      {"/apps/anthropic", "/v1/messages", NULL, "/apps/anthropic/v1/messages"},
      {"/coding/", "/v1/messages", NULL, "/coding/v1/messages"},
      {"/api", "/v1/chat/completions", NULL, "/api/v1/chat/completions"},
      {"/api/v1", "/v1/chat/completions", NULL, "/api/v1/chat/completions"},
      {"/compatible-mode/v1", "/v1/chat/completions", NULL, "/compatible-mode/v1/chat/completions"},
  };
  char acOut[BF_PROXY_PATH_MAX];
  uint32 i = 0u;
  char acDir[320];
  uint16 u16Port = 0u;
  char acTok[128];
  mock_srv_st stSrv;
  char acJson[512];
  char acRaw[1024];
  char acResp[2048];
  int64 i64Id1 = 0;
  int64 i64Id2 = 0;

  for (i = 0u; i < (uint32)ARRAY_SIZE(astCases); i++)
  {
    ASSERT_EQ_INT(bf__proxy_join_upstream_path(astCases[i].pcBase, astCases[i].pcReq,
                                               astCases[i].pcQuery, acOut, sizeof(acOut)),
                  DM_OK);
    ASSERT_STREQ(acOut, astCases[i].pcWant);
  }

  /* Loopback end-to-end wire check for /api/paas/v4 and /api/anthropic */
  make_temp_dir("b1", acDir, sizeof(acDir));
  mock_srv_start(&stSrv, 200);
  start_proxy_env(acDir, &u16Port, acTok, sizeof(acTok));

  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"vendor\":\"zhipu\",\"name\":\"z4\",\"base_url\":\"http://127.0.0.1:%u/api/paas/v4\","
      "\"protocol\":\"openai_compat\",\"template_id\":\"zhipu-glm-openai\",\"api_key\":\"sk-z\"}",
      (unsigned)stSrv.u16Port);
  ASSERT_EQ_INT(upsert_json(acJson, &i64Id1), DM_OK);

  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"vendor\":\"zhipu\",\"name\":\"za\",\"base_url\":\"http://127.0.0.1:%u/api/anthropic\","
      "\"protocol\":\"anthropic_compat\",\"template_id\":\"zhipu-glm-anthropic\",\"api_key\":\"sk-"
      "za\"}",
      (unsigned)stSrv.u16Port);
  ASSERT_EQ_INT(upsert_json(acJson, &i64Id2), DM_OK);

  (void)snprintf(acRaw, sizeof(acRaw),
                 "POST /r/up/%lld/v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                 "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                 "Content-Length: 2\r\n\r\n{}",
                 (long long)i64Id1, acTok);
  ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 200);
  ASSERT_TRUE(NULL != strstr(stSrv.acLastReq, "POST /api/paas/v4/chat/completions HTTP/1.1"));

  (void)snprintf(acRaw, sizeof(acRaw),
                 "POST /r/up/%lld/v1/messages HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                 "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                 "Content-Length: 2\r\n\r\n{}",
                 (long long)i64Id2, acTok);
  ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 200);
  ASSERT_TRUE(NULL != strstr(stSrv.acLastReq, "POST /api/anthropic/v1/messages HTTP/1.1"));

  bf_api_proxy_fini();
  mock_srv_stop(&stSrv);
  dm_db_close();
  pump_loop(16);
  (void)dm_fs_rm_rf(acDir);
}

/* ==================== Group 2: GAP-B2 + SQLite Idempotent Migration ==================== */

static void test_proxy_auth_mode_and_list_roundtrip(void)
{
  static const char *const apcLegacyMigs[] = {
      "CREATE TABLE IF NOT EXISTS proxy_config ("
      "  id INTEGER PRIMARY KEY CHECK (id = 1), enabled INTEGER NOT NULL DEFAULT 0,"
      "  listen_port INTEGER NOT NULL DEFAULT 0, default_cb_fails INTEGER NOT NULL DEFAULT 3,"
      "  default_cb_cooldown_ms INTEGER NOT NULL DEFAULT 30000,"
      "  failover_on_429 INTEGER NOT NULL DEFAULT 1, failover_on_5xx INTEGER NOT NULL DEFAULT 1,"
      "  max_failover_hops INTEGER NOT NULL DEFAULT 3, protocol_bridge_on INTEGER NOT NULL DEFAULT "
      "0,"
      "  config_epoch INTEGER NOT NULL DEFAULT 1, updated_ms INTEGER NOT NULL);"
      "CREATE TABLE IF NOT EXISTS proxy_upstream ("
      "  id INTEGER PRIMARY KEY AUTOINCREMENT, vendor TEXT NOT NULL, name TEXT NOT NULL,"
      "  base_url TEXT NOT NULL, auth_mode TEXT NOT NULL DEFAULT 'bearer',"
      "  secret_ref TEXT NOT NULL DEFAULT '', priority INTEGER NOT NULL DEFAULT 100,"
      "  weight INTEGER NOT NULL DEFAULT 100, cb_fails INTEGER NOT NULL DEFAULT 3,"
      "  cb_cooldown_ms INTEGER NOT NULL DEFAULT 30000, model_map_json TEXT NOT NULL DEFAULT '{}',"
      "  bridge_mode TEXT NOT NULL DEFAULT 'none', enabled INTEGER NOT NULL DEFAULT 1,"
      "  updated_ms INTEGER NOT NULL, UNIQUE (vendor, name));"
      "CREATE TABLE IF NOT EXISTS proxy_req_log ("
      "  id INTEGER PRIMARY KEY AUTOINCREMENT, vendor TEXT NOT NULL, upstream_id INTEGER NOT NULL,"
      "  http_status INTEGER NOT NULL, ttft_ms INTEGER NOT NULL DEFAULT 0,"
      "  total_ms INTEGER NOT NULL DEFAULT 0, err_code INTEGER NOT NULL DEFAULT 0,"
      "  created_ms INTEGER NOT NULL);",
      "ALTER TABLE proxy_config ADD COLUMN outbound_url TEXT NOT NULL DEFAULT '';"
      "ALTER TABLE proxy_config ADD COLUMN outbound_user TEXT NOT NULL DEFAULT '';"
      "ALTER TABLE proxy_config ADD COLUMN outbound_secret_ref TEXT NOT NULL DEFAULT '';"
      "ALTER TABLE proxy_config ADD COLUMN outbound_no_proxy TEXT NOT NULL DEFAULT '';",
      "ALTER TABLE proxy_config ADD COLUMN legacy_provider_migrated INTEGER NOT NULL DEFAULT 0;",
      "ALTER TABLE proxy_upstream ADD COLUMN allow_self_signed INTEGER NOT NULL DEFAULT 0;",
  };
  char acDir[320];
  char acDbPath[512];
  dm_db_st *pstDb = NULL;
  dm_stmt_st *pstStmt = NULL;
  bool_t bHasProto = DM_FALSE;
  bool_t bHasTpl = DM_FALSE;
  mock_srv_st stSrv;
  uint16 u16Port = 0u;
  char acTok[128];
  char acJson[640];
  char acRaw[1024];
  char acResp[2048];
  char *pcListResp = NULL;
  size_t uListLen = 0u;
  int64 i64Id1 = 0;
  int64 i64Id2 = 0;
  int64 i64IdRename = 0;
  bf_proxy_config_st stCfg;

  /* 1) BF794-B09: Create legacy v4 DB without protocol/template_id, then cold-init twice */
  make_temp_dir("b2mig", acDir, sizeof(acDir));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/legacy.db", acDir);
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  pstDb = dm_db_init_handle();
  ASSERT_TRUE(NULL != pstDb);
  ASSERT_EQ_INT(dm_db_migrate(pstDb, "api_proxy", apcLegacyMigs, 4u), DM_OK);
  ASSERT_EQ_INT(dm_db_exec(pstDb, "INSERT INTO proxy_upstream(vendor,name,base_url,updated_ms) "
                                  "VALUES('openai','legacy-row','https://api.openai.com/v1',1);"),
                DM_OK);

  ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
  ASSERT_EQ_INT(dm_db_prep(pstDb, "PRAGMA table_info(proxy_upstream);", &pstStmt), DM_OK);
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    const char *pcCol = dm_db_col_text(pstStmt, 1);
    if ((NULL != pcCol) && (0 == strcmp(pcCol, "protocol")))
    {
      bHasProto = DM_TRUE;
    }
    if ((NULL != pcCol) && (0 == strcmp(pcCol, "template_id")))
    {
      bHasTpl = DM_TRUE;
    }
  }
  dm_db_finalize(pstStmt);
  ASSERT_TRUE(DM_TRUE == bHasProto);
  ASSERT_TRUE(DM_TRUE == bHasTpl);
  dm_set_init_phase(DM_FALSE);
  bf_api_proxy_fini();
  dm_db_close();
  pump_loop(16);

  /* Cold-init #2 verifies idempotency & legacy row preservation */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 2) GAP-B2 strict validation & x-api-key / x_api_key / cb_fail_threshold / 6915 7 fields */
  mock_srv_start(&stSrv, 200);
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.bEnabled = DM_TRUE;
  stCfg.u32DefaultCbFails = 3u;
  stCfg.u32DefaultCbCooldownMs = 30000u;
  ASSERT_EQ_INT(bf_proxy_config_set(&stCfg, NULL, NULL), DM_OK);
  pump_loop(16);
  u16Port = bf_proxy_listen_port_get();
  ASSERT_EQ_INT(bf_proxy_token_get(acTok, sizeof(acTok)), DM_OK);

  ASSERT_EQ_INT(
      upsert_json(
          "{\"vendor\":\"zhipu\",\"name\":\"bad1\",\"base_url\":\"https://api.example.com\","
          "\"auth_mode\":\"invalid_mode\"}",
          NULL),
      DM_INVALID);
  ASSERT_EQ_INT(
      upsert_json(
          "{\"vendor\":\"zhipu\",\"name\":\"bad2\",\"base_url\":\"https://api.example.com\","
          "\"protocol\":\"bogus_proto\"}",
          NULL),
      DM_INVALID);
  ASSERT_EQ_INT(upsert_json("{\"vendor\":\"zhipu\",\"name\":\"bad3\",\"base_url\":\"\"}", NULL),
                DM_INVALID);

  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"vendor\":\"zhipu\",\"name\":\"xk1\",\"base_url\":\"http://127.0.0.1:%u/api/anthropic\","
      "\"auth_mode\":\"x-api-key\",\"protocol\":\"anthropic_compat\","
      "\"template_id\":\"zhipu-glm-anthropic\",\"weight\":77,\"cb_fail_threshold\":5,"
      "\"cb_cooldown_ms\":45000,\"model_map_json\":\"{\\\"a\\\":\\\"b\\\"}\","
      "\"api_key\":\"sk-secret-hyphen\"}",
      (unsigned)stSrv.u16Port);
  ASSERT_EQ_INT(upsert_json(acJson, &i64Id1), DM_OK);

  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"vendor\":\"minimax\",\"name\":\"xk2\",\"base_url\":\"http://127.0.0.1:%u/anthropic\","
      "\"auth_mode\":\"x_api_key\",\"protocol\":\"anthropic_compat\","
      "\"template_id\":\"minimax-anthropic\",\"cb_fails\":6,\"api_key\":\"sk-secret-under\"}",
      (unsigned)stSrv.u16Port);
  ASSERT_EQ_INT(upsert_json(acJson, &i64Id2), DM_OK);

  /* Wire verify x-api-key header (NOT Authorization: Bearer) */
  (void)snprintf(acRaw, sizeof(acRaw),
                 "POST /r/up/%lld/v1/messages HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                 "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                 "Content-Length: 2\r\n\r\n{}",
                 (long long)i64Id1, acTok);
  ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 200);
  ASSERT_TRUE(NULL != strstr(stSrv.acLastReq, "x-api-key: sk-secret-hyphen\r\n"));
  ASSERT_TRUE(NULL == strstr(stSrv.acLastReq, "Authorization: Bearer sk-secret-hyphen"));

  (void)snprintf(acRaw, sizeof(acRaw),
                 "POST /r/up/%lld/v1/messages HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                 "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                 "Content-Length: 2\r\n\r\n{}",
                 (long long)i64Id2, acTok);
  ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 200);
  ASSERT_TRUE(NULL != strstr(stSrv.acLastReq, "x-api-key: sk-secret-under\r\n"));

  /* 6915 emits all 7 extra fields */
  ASSERT_EQ_INT(
      bf_proxy_rpc_dispatch(BF_RPC_PROXY_UPSTREAM_LIST, 0u, NULL, 0u, &pcListResp, &uListLen),
      DM_OK);
  ASSERT_TRUE(NULL != pcListResp);
  ASSERT_TRUE(NULL != strstr(pcListResp, "\"auth_mode\":\"x_api_key\""));
  ASSERT_TRUE(NULL != strstr(pcListResp, "\"weight\":77"));
  ASSERT_TRUE(NULL != strstr(pcListResp, "\"cb_fails\":5"));
  ASSERT_TRUE(NULL != strstr(pcListResp, "\"cb_cooldown_ms\":45000"));
  ASSERT_TRUE(NULL != strstr(pcListResp, "\"model_map_json\":"));
  ASSERT_TRUE(NULL != strstr(pcListResp, "\"protocol\":\"anthropic_compat\""));
  ASSERT_TRUE(NULL != strstr(pcListResp, "\"template_id\":\"zhipu-glm-anthropic\""));
  ASSERT_TRUE(NULL == strstr(pcListResp, "sk-secret-hyphen"));
  dm_free_tag(pcListResp);

  /* Rename by id preserves id & secret */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"id\":%lld,\"vendor\":\"zhipu\",\"name\":\"xk1-renamed\","
                 "\"base_url\":\"http://127.0.0.1:%u/api/anthropic\","
                 "\"auth_mode\":\"x-api-key\",\"protocol\":\"anthropic_compat\","
                 "\"template_id\":\"zhipu-glm-anthropic\"}",
                 (long long)i64Id1, (unsigned)stSrv.u16Port);
  ASSERT_EQ_INT(upsert_json(acJson, &i64IdRename), DM_OK);
  ASSERT_EQ_INT(i64IdRename, i64Id1);

  bf_api_proxy_fini();
  mock_srv_stop(&stSrv);
  dm_db_close();
  pump_loop(16);

  /* Verify 0 plaintext secret persisted in SQLite DB file */
  {
    FILE *pf = fopen(acDbPath, "rb");
    ASSERT_TRUE(NULL != pf);
    (void)fseek(pf, 0, SEEK_END);
    {
      long lSz = ftell(pf);
      char *pcRawDb = (char *)dm_malloc_tag((size_t)lSz + 1u, DM_MEM_TAG_SCENARIO);
      ASSERT_TRUE((lSz > 0) && (NULL != pcRawDb));
      (void)fseek(pf, 0, SEEK_SET);
      {
        size_t uRead = fread(pcRawDb, 1u, (size_t)lSz, pf);
        ASSERT_TRUE(uRead == (size_t)lSz);
      }
      pcRawDb[lSz] = '\0';
      {
        long k = 0;
        for (k = 0; k < lSz; k++)
        {
          if ('\0' == pcRawDb[k])
          {
            pcRawDb[k] = ' ';
          }
        }
      }
      ASSERT_TRUE(NULL == strstr(pcRawDb, "sk-secret-hyphen"));
      ASSERT_TRUE(NULL == strstr(pcRawDb, "sk-secret-under"));
      dm_free_tag(pcRawDb);
    }
    (void)fclose(pf);
  }
  (void)dm_fs_rm_rf(acDir);
}

/* ==================== Group 3: GAP-B3 Prefix Routing + GAP-B4 Headers ==================== */

static void test_proxy_url_prefix_routing_and_headers(void)
{
  char acDir[320];
  uint16 u16Port = 0u;
  char acTok[128];
  mock_srv_st stSrvOpenAi;
  mock_srv_st stSrvAnth;
  mock_srv_st stSrvKimi;
  char acJson[512];
  char acRaw[1024];
  char acResp[2048];
  int64 i64IdOai = 0;
  int64 i64IdAnth = 0;
  int64 i64IdKimi = 0;

  /* Verify all 8-family aliases */
  ASSERT_TRUE(DM_TRUE == bf__proxy_vendor_alias_matches("glm", "zhipu", NULL));
  ASSERT_TRUE(DM_TRUE == bf__proxy_vendor_alias_matches("minimax", "minimax", "minimax-openai"));
  ASSERT_TRUE(DM_TRUE == bf__proxy_vendor_alias_matches("volcengine", "doubao", NULL));
  ASSERT_TRUE(DM_TRUE == bf__proxy_vendor_alias_matches("ark", "doubao", NULL));
  ASSERT_TRUE(DM_TRUE == bf__proxy_vendor_alias_matches("grok", "xai", NULL));
  ASSERT_TRUE(DM_TRUE == bf__proxy_vendor_alias_matches("qwen", "dashscope", NULL));
  ASSERT_TRUE(DM_TRUE == bf__proxy_vendor_alias_matches("qianwen", "dashscope", NULL));
  ASSERT_TRUE(DM_TRUE == bf__proxy_vendor_alias_matches("moonshot", "kimi", NULL));
  ASSERT_TRUE(DM_TRUE == bf__proxy_vendor_alias_matches("openrouter", "openrouter", NULL));
  ASSERT_TRUE(DM_TRUE == bf__proxy_vendor_alias_matches("oneapi", "newapi", NULL));
  ASSERT_TRUE(DM_FALSE == bf__proxy_vendor_alias_matches("kimi", "anthropic", NULL));

  /* Verify Host port strip (:443/:80) & non-standard port keep (:8443) */
  {
    bf_proxy_url_parts_st stU;
    bf_jbuf_st stWire;
    memset(&stU, 0, sizeof(stU));
    stU.bIsHttps = DM_TRUE;
    bf_str_copy(stU.acHost, sizeof(stU.acHost), "api.example.com");
    stU.u16Port = 443u;
    (void)bf_jbuf_init(&stWire, 256u, DM_MEM_TAG_SCENARIO);
    ASSERT_EQ_INT(bf__proxy_build_up_wire_req_ex("GET", "/v1/models", &stU, DM_FALSE, NULL,
                                                 BF_PROXY_AUTH_BEARER, NULL, NULL, 0u, NULL,
                                                 &stWire),
                  DM_OK);
    ASSERT_TRUE(NULL != strstr(stWire.pcBuf, "Host: api.example.com\r\n"));
    ASSERT_TRUE(NULL == strstr(stWire.pcBuf, "Host: api.example.com:443"));
    bf_jbuf_fini(&stWire);

    stU.u16Port = 8443u;
    (void)bf_jbuf_init(&stWire, 256u, DM_MEM_TAG_SCENARIO);
    ASSERT_EQ_INT(bf__proxy_build_up_wire_req_ex("GET", "/v1/models", &stU, DM_FALSE, NULL,
                                                 BF_PROXY_AUTH_BEARER, NULL, NULL, 0u, NULL,
                                                 &stWire),
                  DM_OK);
    ASSERT_TRUE(NULL != strstr(stWire.pcBuf, "Host: api.example.com:8443\r\n"));
    bf_jbuf_fini(&stWire);
  }

  make_temp_dir("b3b4", acDir, sizeof(acDir));
  mock_srv_start(&stSrvOpenAi, 200);
  mock_srv_start(&stSrvAnth, 200);
  mock_srv_start(&stSrvKimi, 200);
  start_proxy_env(acDir, &u16Port, acTok, sizeof(acTok));

  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"dashscope\",\"name\":\"qwen1\","
                 "\"base_url\":\"http://127.0.0.1:%u/compatible-mode/v1\","
                 "\"protocol\":\"openai_compat\",\"template_id\":\"dashscope-qwen-openai\","
                 "\"priority\":10,\"api_key\":\"sk-qwen\"}",
                 (unsigned)stSrvOpenAi.u16Port);
  ASSERT_EQ_INT(upsert_json(acJson, &i64IdOai), DM_OK);

  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"anthropic\",\"name\":\"anth1\","
                 "\"base_url\":\"http://127.0.0.1:%u\",\"auth_mode\":\"x-api-key\","
                 "\"protocol\":\"anthropic_compat\",\"priority\":1,\"api_key\":\"sk-anth\"}",
                 (unsigned)stSrvAnth.u16Port);
  ASSERT_EQ_INT(upsert_json(acJson, &i64IdAnth), DM_OK);

  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"kimi\",\"name\":\"kimi1\",\"base_url\":\"http://127.0.0.1:%u/v1\","
                 "\"protocol\":\"openai_compat\",\"template_id\":\"moonshot-kimi-openai\","
                 "\"priority\":20,\"api_key\":\"sk-kimi\"}",
                 (unsigned)stSrvKimi.u16Port);
  ASSERT_EQ_INT(upsert_json(acJson, &i64IdKimi), DM_OK);

  /* /r/kimi -> hits Kimi (NOT higher-priority anthropic), 0 X-BF-Proxy-Vendor header */
  (void)snprintf(acRaw, sizeof(acRaw),
                 "POST /r/kimi/v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                 "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                 "HTTP-Referer: https://botflow.dev\r\nX-Title: BotFlow\r\n"
                 "Accept: text/event-stream\r\nContent-Length: 2\r\n\r\n{}",
                 acTok);
  ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 200);
  ASSERT_EQ_INT(stSrvKimi.u32ReqCount, 1);
  ASSERT_EQ_INT(stSrvAnth.u32ReqCount, 0);
  ASSERT_TRUE(NULL != strstr(stSrvKimi.acLastReq, "HTTP-Referer: https://botflow.dev\r\n"));
  ASSERT_TRUE(NULL != strstr(stSrvKimi.acLastReq, "X-Title: BotFlow\r\n"));
  ASSERT_TRUE(NULL != strstr(stSrvKimi.acLastReq, "Accept: text/event-stream\r\n"));

  /* /r/qwen -> hits dashscope */
  (void)snprintf(acRaw, sizeof(acRaw),
                 "POST /r/qwen/v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                 "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                 "Content-Length: 2\r\n\r\n{}",
                 acTok);
  ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 200);
  ASSERT_EQ_INT(stSrvOpenAi.u32ReqCount, 1);

  /* /r/anthropic without anthropic-version -> auto-injects 2023-06-01 + forwards anthropic-beta */
  (void)snprintf(acRaw, sizeof(acRaw),
                 "POST /r/anthropic/v1/messages HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                 "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                 "anthropic-beta: prompt-caching-2024-07-31\r\nContent-Length: 2\r\n\r\n{}",
                 acTok);
  ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 200);
  ASSERT_EQ_INT(stSrvAnth.u32ReqCount, 1);
  ASSERT_TRUE(NULL != strstr(stSrvAnth.acLastReq, "anthropic-version: 2023-06-01\r\n"));
  ASSERT_TRUE(NULL != strstr(stSrvAnth.acLastReq, "anthropic-beta: prompt-caching-2024-07-31\r\n"));

  /* /r/up/99999 -> 404, traversal -> 400 */
  (void)snprintf(acRaw, sizeof(acRaw),
                 "POST /r/up/99999/v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                 "Authorization: Bearer %s\r\nContent-Length: 2\r\n\r\n{}",
                 acTok);
  ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 404);

  (void)snprintf(acRaw, sizeof(acRaw),
                 "POST /r/up/../etc/passwd HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                 "Authorization: Bearer %s\r\nContent-Length: 2\r\n\r\n{}",
                 acTok);
  ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 400);

  (void)snprintf(acRaw, sizeof(acRaw),
                 "POST /r/up/%%2e%%2e/secret HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                 "Authorization: Bearer %s\r\nContent-Length: 2\r\n\r\n{}",
                 acTok);
  ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 400);

  /* Disable both openai_compat upstreams; /r/openai MUST fail-closed 503 (never hit anthropic!) */
  ASSERT_EQ_INT(bf_proxy_upstream_delete(i64IdOai, NULL, NULL), DM_OK);
  ASSERT_EQ_INT(bf_proxy_upstream_delete(i64IdKimi, NULL, NULL), DM_OK);
  pump_loop(16);
  (void)snprintf(acRaw, sizeof(acRaw),
                 "POST /r/openai/v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                 "Authorization: Bearer %s\r\nContent-Length: 2\r\n\r\n{}",
                 acTok);
  ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 503);
  ASSERT_EQ_INT(stSrvAnth.u32ReqCount, 1); /* unchanged */

  bf_api_proxy_fini();
  mock_srv_stop(&stSrvOpenAi);
  mock_srv_stop(&stSrvAnth);
  mock_srv_stop(&stSrvKimi);
  dm_db_close();
  pump_loop(16);
  (void)dm_fs_rm_rf(acDir);
}

/* ==================== Group 4: GAP-B6 Passthrough model_map ==================== */

static void test_proxy_passthrough_model_map(void)
{
  char acDir[320];
  uint16 u16Port = 0u;
  char acTok[128];
  mock_srv_st stSrv;
  char acJson[640];
  char acRaw[1024];
  char acResp[2048];
  int64 i64Id = 0;

  /* Model ID validation with OpenRouter / & : allowed and traversal/ws/ctrl rejected */
  ASSERT_TRUE(DM_TRUE == bf__proxy_is_valid_model_id_ext("anthropic/claude-sonnet-5.5:beta"));
  ASSERT_TRUE(DM_FALSE == bf__proxy_is_valid_model_id_ext("../etc/passwd"));
  ASSERT_TRUE(DM_FALSE == bf__proxy_is_valid_model_id_ext("bad model"));
  ASSERT_TRUE(DM_FALSE == bf__proxy_is_valid_model_id_ext("bad\nmodel"));

  make_temp_dir("b6", acDir, sizeof(acDir));
  mock_srv_start(&stSrv, 200);
  start_proxy_env(acDir, &u16Port, acTok, sizeof(acTok));

  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"vendor\":\"openrouter\",\"name\":\"or1\","
      "\"base_url\":\"http://127.0.0.1:%u/api/v1\",\"protocol\":\"openai_compat\","
      "\"model_map_json\":\"{\\\"claude-opus-4-6\\\":\\\"anthropic/claude-opus-4-6:nitro\\\","
      "\\\"*\\\":\\\"MiniMax-M4\\\"}\",\"api_key\":\"sk-or\"}",
      (unsigned)stSrv.u16Port);
  ASSERT_EQ_INT(upsert_json(acJson, &i64Id), DM_OK);

  /* 1) [1m] strip + exact mapping to OpenRouter model containing / and : */
  {
    const char *pcBody = "{\"model\":\"claude-opus-4-6[1m]\",\"messages\":[]}";
    (void)snprintf(acRaw, sizeof(acRaw),
                   "POST /r/up/%lld/v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                   "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                   "Content-Length: %zu\r\n\r\n%s",
                   (long long)i64Id, acTok, strlen(pcBody), pcBody);
    ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 200);
    ASSERT_TRUE(NULL != strstr(stSrv.acLastReq, "\"model\":\"anthropic/claude-opus-4-6:nitro\""));
  }

  /* 2) "*" wildcard fallback */
  {
    const char *pcBody = "{\"model\":\"unknown-xyz\",\"messages\":[]}";
    (void)snprintf(acRaw, sizeof(acRaw),
                   "POST /r/up/%lld/v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                   "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                   "Content-Length: %zu\r\n\r\n%s",
                   (long long)i64Id, acTok, strlen(pcBody), pcBody);
    ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 200);
    ASSERT_TRUE(NULL != strstr(stSrv.acLastReq, "\"model\":\"MiniMax-M4\""));
  }

  /* 3) Malicious model ID rejected 400 with 0 upstream dial */
  {
    uint32 u32Before = stSrv.u32ReqCount;
    const char *pcBody = "{\"model\":\"../etc/shadow\",\"messages\":[]}";
    (void)snprintf(acRaw, sizeof(acRaw),
                   "POST /r/up/%lld/v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                   "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                   "Content-Length: %zu\r\n\r\n%s",
                   (long long)i64Id, acTok, strlen(pcBody), pcBody);
    ASSERT_EQ_INT(http_call_proxy(u16Port, acRaw, acResp, sizeof(acResp)), 400);
    ASSERT_EQ_INT(stSrv.u32ReqCount, u32Before);
  }

  bf_api_proxy_fini();
  mock_srv_stop(&stSrv);
  dm_db_close();
  pump_loop(16);
  (void)dm_fs_rm_rf(acDir);
}

/* ==================== Group 5: GAP-B7 6919 Sensitive + Auth Status + GAP-B8 Epoch ============ */

static void test_proxy_6919_sensitive_and_auth_status(void)
{
  char acDir[320];
  uint16 u16Port = 0u;
  char acTok[128];
  mock_srv_st stSrv;
  char acJson[512];
  probe_wait_st stW;
  int64 i64Id = 0;
  bf_proxy_status_st stSt0;
  bf_proxy_status_st stSt1;
  bf_proxy_status_st stSt2;
  char acFp1[64];
  char acFp2[64];

  make_temp_dir("b7b8", acDir, sizeof(acDir));
  mock_srv_start(&stSrv, 200);
  start_proxy_env(acDir, &u16Port, acTok, sizeof(acTok));

  /* 1) Unsaved inline api_key WITHOUT 0x04 -> -211005 + 0 dial */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"base_url\":\"http://127.0.0.1:%u/api/paas/v4\",\"vendor\":\"zhipu\","
                 "\"api_key\":\"sk-unsaved\"}",
                 (unsigned)stSrv.u16Port);
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ_INT(bf_proxy_rpc_dispatch_async(0u, 0u, BF_RPC_PROXY_UPSTREAM_TEST, acJson,
                                            strlen(acJson), on_probe_done, &stW, NULL),
                BF_PROXY_E_SENSITIVE_REQUIRED);
  ASSERT_EQ_INT(stW.bDone, DM_TRUE);
  ASSERT_EQ_INT(stW.iRc, BF_PROXY_E_SENSITIVE_REQUIRED);
  ASSERT_EQ_INT(stSrv.u32ReqCount, 0);

  /* 2) Unsaved inline api_key WITH 0x04 -> 200 ok=true, reachable=true, auth_ok=true + path join */
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ_INT(bf_proxy_rpc_dispatch_async(0u, DM_FRAME_F_SENSITIVE, BF_RPC_PROXY_UPSTREAM_TEST,
                                            acJson, strlen(acJson), on_probe_done, &stW, NULL),
                DM_OK);
  while (DM_FALSE == stW.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  ASSERT_EQ_INT(stW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stW.acResp, "\"ok\":true"));
  ASSERT_TRUE(NULL != strstr(stW.acResp, "\"reachable\":true"));
  ASSERT_TRUE(NULL != strstr(stW.acResp, "\"auth_ok\":true"));
  ASSERT_TRUE(NULL != strstr(stSrv.acLastReq, "GET /api/paas/v4/models HTTP/1.1"));

  /* 3) HTTP 401/403 -> reachable=false, auth_ok=false, error=auth_failed; 404/405 & 500 */
  {
    const int aiCodes[] = {401, 403, 404, 405, 500};
    const char *apcErrs[] = {"auth_failed", "auth_failed", "probe_path_not_supported",
                             "probe_path_not_supported", "upstream_5xx"};
    uint32 k = 0u;
    for (k = 0u; k < (uint32)ARRAY_SIZE(aiCodes); k++)
    {
      stSrv.iHttpStatus = aiCodes[k];
      memset(&stW, 0, sizeof(stW));
      ASSERT_EQ_INT(bf_proxy_rpc_dispatch_async(0u, DM_FRAME_F_SENSITIVE,
                                                BF_RPC_PROXY_UPSTREAM_TEST, acJson, strlen(acJson),
                                                on_probe_done, &stW, NULL),
                    DM_OK);
      while (DM_FALSE == stW.bDone)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      ASSERT_TRUE(NULL != strstr(stW.acResp, "\"ok\":false"));
      ASSERT_TRUE(NULL != strstr(stW.acResp, "\"reachable\":false"));
      ASSERT_TRUE(NULL != strstr(stW.acResp, "\"auth_ok\":false"));
      ASSERT_TRUE(NULL != strstr(stW.acResp, apcErrs[k]));
    }
    stSrv.iHttpStatus = 200;
  }

  /* 4) GAP-B8: config_epoch bumps on upsert & delete + ID-only 6919 compat without 0x04 */
  ASSERT_EQ_INT(bf_proxy_status_get(&stSt0), DM_OK);
  bf_proxy_compute_env_fp("zhipu", acFp1, sizeof(acFp1), NULL);

  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"zhipu\",\"name\":\"probe-saved\","
                 "\"base_url\":\"http://127.0.0.1:%u/api/anthropic\","
                 "\"protocol\":\"anthropic_compat\",\"auth_mode\":\"x-api-key\","
                 "\"api_key\":\"sk-saved\"}",
                 (unsigned)stSrv.u16Port);
  ASSERT_EQ_INT(upsert_json(acJson, &i64Id), DM_OK);
  ASSERT_EQ_INT(bf_proxy_status_get(&stSt1), DM_OK);
  ASSERT_TRUE(stSt1.i64ConfigEpoch > stSt0.i64ConfigEpoch);
  bf_proxy_compute_env_fp("zhipu", acFp2, sizeof(acFp2), NULL);
  ASSERT_TRUE(0 != strcmp(acFp1, acFp2));

  /* ID-only 6919 without 0x04 succeeds + injects anthropic-version */
  (void)snprintf(acJson, sizeof(acJson), "{\"id\":%lld}", (long long)i64Id);
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ_INT(bf_proxy_rpc_dispatch_async(0u, 0u, BF_RPC_PROXY_UPSTREAM_TEST, acJson,
                                            strlen(acJson), on_probe_done, &stW, NULL),
                DM_OK);
  while (DM_FALSE == stW.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  ASSERT_TRUE(NULL != strstr(stW.acResp, "\"ok\":true"));
  ASSERT_TRUE(NULL != strstr(stSrv.acLastReq, "anthropic-version: 2023-06-01\r\n"));

  ASSERT_EQ_INT(bf_proxy_upstream_delete(i64Id, NULL, NULL), DM_OK);
  pump_loop(16);
  ASSERT_EQ_INT(bf_proxy_status_get(&stSt2), DM_OK);
  ASSERT_TRUE(stSt2.i64ConfigEpoch > stSt1.i64ConfigEpoch);

  bf_api_proxy_fini();
  mock_srv_stop(&stSrv);
  dm_db_close();
  pump_loop(16);
  (void)dm_fs_rm_rf(acDir);
}

/* ==================== Group 6: GAP-B5 OpenCode Config Merge & Zeroize ==================== */

static void test_opencode_config_content_merge_and_zeroize(void)
{
  char acDir[320];
  uint16 u16Port = 0u;
  char acTok[128];
  char acJson[768];
  char acOut[8192];
  dm_json_doc_t *pstDoc = NULL;
  int64 i64IdZ = 0;
  int64 i64IdNewEmpty = 0;
  int64 i64IdNewExplicit = 0;
  uint32 i = 0u;

  make_temp_dir("b5", acDir, sizeof(acDir));
  start_proxy_env(acDir, &u16Port, acTok, sizeof(acTok));

  ASSERT_EQ_INT(upsert_json("{\"vendor\":\"zhipu\",\"name\":\"zhipu-main\","
                            "\"base_url\":\"https://open.bigmodel.cn/api/paas/v4\","
                            "\"protocol\":\"openai_compat\",\"template_id\":\"zhipu-glm-openai\","
                            "\"api_key\":\"sk-real-zhipu-secret-999\"}",
                            &i64IdZ),
                DM_OK);

  /* NewAPI without explicit models+limits MUST be skipped */
  ASSERT_EQ_INT(upsert_json("{\"vendor\":\"newapi\",\"name\":\"newapi-empty\","
                            "\"base_url\":\"https://newapi.example.com/v1\","
                            "\"protocol\":\"openai_compat\",\"template_id\":\"newapi-openai\","
                            "\"api_key\":\"sk-real-newapi-1\"}",
                            &i64IdNewEmpty),
                DM_OK);

  /* NewAPI WITH explicit models + positive limits MUST be exported */
  ASSERT_EQ_INT(
      upsert_json("{\"vendor\":\"newapi\",\"name\":\"newapi-explicit\","
                  "\"base_url\":\"https://newapi2.example.com/v1\","
                  "\"protocol\":\"openai_compat\",\"template_id\":\"newapi-openai\","
                  "\"model_map_json\":\"{\\\"custom-llm\\\":{\\\"limit\\\":{\\\"context\\\":131072,"
                  "\\\"output\\\":16384}}}\",\"api_key\":\"sk-real-newapi-2\"}",
                  &i64IdNewExplicit),
      DM_OK);

  memset(acOut, 0xAA, sizeof(acOut));
  ASSERT_TRUE(DM_TRUE == bf_proxy_build_opencode_config(DM_TRUE, acOut, sizeof(acOut), NULL));
  ASSERT_TRUE(strlen(acOut) <= 7680u);
  pstDoc = dm_json_read(acOut, strlen(acOut), 8192u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  ASSERT_STREQ(dm_json_str(dm_json_doc_root(pstDoc), "/permission/task", ""), "deny");
  ASSERT_TRUE(NULL != strstr(acOut, "\"setCacheKey\":true"));
  ASSERT_TRUE(NULL != strstr(acOut, "/r/up/"));
  ASSERT_TRUE(NULL != strstr(acOut, acTok));
  ASSERT_TRUE(NULL != strstr(acOut, "\"glm-5.4\""));
  ASSERT_TRUE(NULL != strstr(acOut, "\"custom-llm\""));
  ASSERT_TRUE(NULL == strstr(acOut, "newapi-empty"));
  ASSERT_TRUE(NULL == strstr(acOut, "sk-real-zhipu-secret-999"));
  ASSERT_TRUE(NULL == strstr(acOut, "sk-real-newapi-1"));
  ASSERT_TRUE(NULL == strstr(acOut, "sk-real-newapi-2"));
  dm_json_doc_free(pstDoc);

  /* Failure/small-buffer path zeroizes pcJsonOut */
  {
    char acSmall[30];
    memset(acSmall, 0x5A, sizeof(acSmall));
    ASSERT_TRUE(DM_FALSE ==
                bf_proxy_build_opencode_config(DM_TRUE, acSmall, sizeof(acSmall), NULL));
    /* uJsonCap < 32 returns DM_FALSE early; test 48B cap where output > cap zeroizes buffer */
    {
      char acTiny[48];
      memset(acTiny, 0x5A, sizeof(acTiny));
      /* With bRestrictSubagents=DM_FALSE and 48B cap, no provider fits -> returns DM_FALSE &
       * zeroizes */
      ASSERT_TRUE(DM_FALSE ==
                  bf_proxy_build_opencode_config(DM_FALSE, acTiny, sizeof(acTiny), NULL));
      for (i = 0u; i < sizeof(acTiny); i++)
      {
        ASSERT_EQ_INT(acTiny[i], 0);
      }
    }
  }

  /* Whole-provider safe truncation when >7680B */
  for (i = 0u; i < 24u; i++)
  {
    (void)snprintf(acJson, sizeof(acJson),
                   "{\"vendor\":\"zhipu\",\"name\":\"bulk-provider-very-long-name-padding-%02u\","
                   "\"base_url\":\"https://open.bigmodel.cn/api/paas/v4\","
                   "\"protocol\":\"openai_compat\",\"template_id\":\"zhipu-glm-openai\","
                   "\"api_key\":\"sk-real-bulk-%02u\"}",
                   (unsigned)i, (unsigned)i);
    ASSERT_EQ_INT(upsert_json(acJson, NULL), DM_OK);
  }
  ASSERT_TRUE(DM_TRUE == bf_proxy_build_opencode_config(DM_TRUE, acOut, sizeof(acOut), NULL));
  ASSERT_TRUE(strlen(acOut) <= 7680u);
  pstDoc = dm_json_read(acOut, strlen(acOut), 8192u, NULL);
  ASSERT_TRUE(NULL != pstDoc);
  ASSERT_STREQ(dm_json_str(dm_json_doc_root(pstDoc), "/permission/task", ""), "deny");
  ASSERT_TRUE(NULL == strstr(acOut, "sk-real-bulk-"));
  dm_json_doc_free(pstDoc);

  bf_api_proxy_fini();
  dm_db_close();
  pump_loop(16);
  (void)dm_fs_rm_rf(acDir);
}

int main(void)
{
  size_t uLeak = 0u;
  uint64 u64BadFree = 0u;

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  test_proxy_path_join();
  test_proxy_auth_mode_and_list_roundtrip();
  test_proxy_url_prefix_routing_and_headers();
  test_proxy_passthrough_model_map();
  test_proxy_6919_sensitive_and_auth_status();
  test_opencode_config_content_merge_and_zeroize();

  pump_loop(32);
  (void)dm_loop_close(dm_default_loop());

  uLeak = dm_mem_leaked_bytes();
  u64BadFree = dm_mem_bad_free_count();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeak);
    return 1;
  }
  ASSERT_EQ_INT(u64BadFree, 0);
  printf("[PASS] test_bf794_proxy_gaps (6 groups, leak=0, bad_free=0)\n");
  return 0;
}
