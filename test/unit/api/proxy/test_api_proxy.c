/**
 ******************************************************************************
 * @file    test_api_proxy.c
 * @brief   api/proxy 本地聚合代理池与 BF-259 双向跨协议桥接单元测试。
 *          完整覆盖 TC-CLI-028 与 TC-CLI-029：
 *            - 3 独占表幂等迁移与重启恢复；
 *            - 127.0.0.1 监听与 bfprx_ 令牌 401 鉴权；
 *            - 自环 (-211002) / 禁用 Host (-211004) / 缺 0x04 (-211005 + 擦零) / 预算 (-211003)；
 *            - 熔断器 CLOSED -> OPEN 换路、首字节后断流绝不重试 (-211001 +
 * mid_stream_abort)、health reset；
 *            - BF-259 Anthropic <-> Gemini 请求/SSE/ToolCall/Image/Usage 双向转译、M6
 * 记账与关闭态零介入直通；
 *            - dm_mem_leaked_bytes() == 0。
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
#include "../../common/bf_test_vault_helper.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef BF_HAS_MBEDTLS
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#endif

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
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

static void make_temp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8Rand, 0, sizeof(au8Rand));
  ASSERT_EQ_INT(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf_p4c_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

static void pump_loop_ms(int iMaxTicks)
{
  int i = 0;
  for (i = 0; i < iMaxTicks; i++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

/* ==================== Real Mock HTTP/SSE Server on dm_default_loop() ==================== */

typedef enum mock_mode
{
  MOCK_500 = 0,
  MOCK_OK_JSON = 1,
  MOCK_MID_STREAM_ABORT = 2,
  MOCK_GEMINI_SSE = 3,
  MOCK_ANTHROPIC_SSE = 4,
  MOCK_ECHO_RAW = 5,
  MOCK_HOLD_ONCE = 6
} mock_mode_et;

typedef struct mock_server
{
  dm_tcp_st stSrv;
  uint16 u16Port;
  mock_mode_et eMode;
  uint32 u32ReqCount;
  char acLastReq[8192];
  size_t uLastReqLen;
  bool_t bClosed;
} mock_server_st;

typedef struct mock_conn
{
  dm_tcp_st stTcp;
  mock_server_st *pstSrv;
  char acRx[8192];
  size_t uRxLen;
  bool_t bReplied;
} mock_conn_st;

typedef struct mock_write
{
  dm_write_st stReq;
  mock_conn_st *pstConn;
  char *pcData;
} mock_write_st;

static void mock_on_conn_close(dm_handle_st *pstH)
{
  mock_conn_st *pstC = (mock_conn_st *)dm_handle_get_data(pstH);
  dm_free_tag(pstC);
}

static void mock_on_write_done(dm_write_st *pstReq, int iStatus)
{
  mock_write_st *pstW = (mock_write_st *)dm_req_get_data((dm_req_st *)pstReq);
  mock_conn_st *pstC = pstW->pstConn;
  (void)iStatus;
  dm_free_tag(pstW->pcData);
  dm_free_tag(pstW);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    dm_close((dm_handle_st *)&pstC->stTcp, mock_on_conn_close);
  }
}

static void mock_send_and_close(mock_conn_st *pstC, const char *pcResp, size_t uLen)
{
  mock_write_st *pstW = (mock_write_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);
  dm_buf_st stBuf;

  ASSERT_TRUE(NULL != pstW);
  pstW->pcData = (char *)dm_malloc_tag(uLen, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstW->pcData);
  memcpy(pstW->pcData, pcResp, uLen);
  pstW->pstConn = pstC;
  dm_req_set_data((dm_req_st *)&pstW->stReq, pstW);
  stBuf = dm_buf_init(pstW->pcData, (unsigned int)uLen);
  if (0 != dm_write(&pstW->stReq, (dm_stream_st *)&pstC->stTcp, &stBuf, 1u, mock_on_write_done))
  {
    dm_free_tag(pstW->pcData);
    dm_free_tag(pstW);
    dm_close((dm_handle_st *)&pstC->stTcp, mock_on_conn_close);
  }
}

static void mock_on_alloc(dm_handle_st *pstH, size_t uSuggested, dm_buf_st *pstBuf)
{
  (void)pstH;
  (void)uSuggested;
  pstBuf->base = (char *)dm_malloc_tag(4096u, DM_MEM_TAG_SCENARIO);
  pstBuf->len = (NULL != pstBuf->base) ? 4096u : 0u;
}

static void mock_on_read(dm_stream_st *pstStream, ssize_t nRead, const dm_buf_st *pstBuf)
{
  mock_conn_st *pstC = (mock_conn_st *)dm_handle_get_data((dm_handle_st *)pstStream);
  const char *pcSep = NULL;

  if (nRead <= 0)
  {
    if (NULL != pstBuf->base)
    {
      dm_free_tag(pstBuf->base);
    }
    if ((DM_FALSE == pstC->bReplied) && (!dm_is_closing((dm_handle_st *)&pstC->stTcp)))
    {
      dm_close((dm_handle_st *)&pstC->stTcp, mock_on_conn_close);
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

  if (DM_TRUE == pstC->bReplied)
  {
    return;
  }

  pcSep = strstr(pstC->acRx, "\r\n\r\n");
  if (NULL == pcSep)
  {
    return;
  }
  {
    const char *pcCl = strstr(pstC->acRx, "Content-Length:");
    size_t uWantBody = 0u;
    size_t uHaveBody = pstC->uRxLen - (size_t)((pcSep + 4u) - pstC->acRx);
    if (NULL != pcCl)
    {
      uWantBody = (size_t)strtoull(pcCl + 15u, NULL, 10);
    }
    if (uHaveBody < uWantBody)
    {
      return;
    }
  }

  pstC->bReplied = DM_TRUE;
  (void)dm_read_stop(pstStream);
  pstC->pstSrv->u32ReqCount++;
  memcpy(pstC->pstSrv->acLastReq, pstC->acRx, pstC->uRxLen + 1u);
  pstC->pstSrv->uLastReqLen = pstC->uRxLen;

  switch (pstC->pstSrv->eMode)
  {
  case MOCK_500:
  {
    static const char acBody[] = "{\"error\":\"upstream500\"}";
    char acResp[256];
    int iN = snprintf(acResp, sizeof(acResp),
                      "HTTP/1.1 500 Internal Server Error\r\nContent-Type: application/json\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                      sizeof(acBody) - 1u, acBody);
    mock_send_and_close(pstC, acResp, (size_t)iN);
    break;
  }
  case MOCK_OK_JSON:
  {
    static const char acBody[] = "{\"ok\":true,\"from\":2}";
    char acResp[256];
    int iN = snprintf(acResp, sizeof(acResp),
                      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                      sizeof(acBody) - 1u, acBody);
    mock_send_and_close(pstC, acResp, (size_t)iN);
    break;
  }
  case MOCK_MID_STREAM_ABORT:
  {
    /* Chunked SSE: sends first chunk then immediately closes socket WITHOUT 0\r\n\r\n! */
    static const char acR[] = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                              "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                              "14\r\ndata: {\"partial\":1}\n\r\n";
    mock_send_and_close(pstC, acR, sizeof(acR) - 1u);
    break;
  }
  case MOCK_GEMINI_SSE:
  {
    static const char acBody[] =
        "data: {\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"text\":\"Hello from "
        "Gemini\"}]}}]}\n\n"
        "data: "
        "{\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{\"functionCall\":{\"name\":"
        "\"get_weather\",\"args\":{\"city\":\"Tokyo\"}}}]},\"finishReason\":\"STOP\"}],"
        "\"usageMetadata\":{\"promptTokenCount\":120,\"candidatesTokenCount\":45,"
        "\"cachedContentTokenCount\":10}}\n\n";
    char acResp[2048];
    int iN = snprintf(acResp, sizeof(acResp),
                      "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                      sizeof(acBody) - 1u, acBody);
    mock_send_and_close(pstC, acResp, (size_t)iN);
    break;
  }
  case MOCK_ANTHROPIC_SSE:
  {
    static const char acBody[] =
        "event: message_start\n"
        "data: "
        "{\"type\":\"message_start\",\"message\":{\"id\":\"msg_1\",\"usage\":{\"input_tokens\":80,"
        "\"cache_read_input_tokens\":5}}}\n\n"
        "event: content_block_start\n"
        "data: "
        "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\","
        "\"text\":\"\"}}\n\n"
        "event: content_block_delta\n"
        "data: "
        "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":"
        "\"Hello from Claude\"}}\n\n"
        "event: content_block_stop\n"
        "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
        "event: content_block_start\n"
        "data: "
        "{\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\","
        "\"id\":\"toolu_1\",\"name\":\"calc_sum\",\"input\":{}}}\n\n"
        "event: content_block_delta\n"
        "data: "
        "{\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\","
        "\"partial_json\":\"{\\\"a\\\":2,\\\"b\\\":3}\"}}\n\n"
        "event: content_block_stop\n"
        "data: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
        "event: message_delta\n"
        "data: "
        "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_"
        "tokens\":30}}\n\n"
        "event: message_stop\n"
        "data: {\"type\":\"message_stop\"}\n\n";
    char acResp[4096];
    int iN = snprintf(acResp, sizeof(acResp),
                      "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                      sizeof(acBody) - 1u, acBody);
    mock_send_and_close(pstC, acResp, (size_t)iN);
    break;
  }
  case MOCK_HOLD_ONCE:
  {
    /* Hold connection open without replying until client closes, then auto-switch to OK */
    pstC->pstSrv->eMode = MOCK_OK_JSON;
    pstC->bReplied = DM_FALSE;
    ASSERT_EQ_INT(dm_read_start(pstStream, mock_on_alloc, mock_on_read), 0);
    break;
  }
  case MOCK_ECHO_RAW:
  default:
  {
    const char *pcBody = pcSep + 4u;
    size_t uBLen = pstC->uRxLen - (size_t)(pcBody - pstC->acRx);
    char acResp[4096];
    int iN = snprintf(acResp, sizeof(acResp),
                      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\n\r\n%.*s",
                      uBLen, (int)uBLen, pcBody);
    mock_send_and_close(pstC, acResp, (size_t)iN);
    break;
  }
  }
}

static void mock_on_accept(dm_stream_st *pstSrvStream, int iStatus)
{
  mock_server_st *pstSrv = (mock_server_st *)dm_handle_get_data((dm_handle_st *)pstSrvStream);
  mock_conn_st *pstC = NULL;

  if (0 != iStatus)
  {
    return;
  }
  pstC = (mock_conn_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstC);
  pstC->pstSrv = pstSrv;
  ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &pstC->stTcp), 0);
  dm_handle_set_data((dm_handle_st *)&pstC->stTcp, pstC);
  if (0 != dm_accept(pstSrvStream, (dm_stream_st *)&pstC->stTcp))
  {
    dm_close((dm_handle_st *)&pstC->stTcp, mock_on_conn_close);
    return;
  }
  ASSERT_EQ_INT(dm_read_start((dm_stream_st *)&pstC->stTcp, mock_on_alloc, mock_on_read), 0);
}

static void mock_server_start(mock_server_st *pstSrv, mock_mode_et eMode)
{
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iLen = (int)sizeof(stBound);

  memset(pstSrv, 0, sizeof(*pstSrv));
  pstSrv->eMode = eMode;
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

static void mock_on_srv_close(dm_handle_st *pstH)
{
  mock_server_st *pstSrv = (mock_server_st *)dm_handle_get_data(pstH);
  pstSrv->bClosed = DM_TRUE;
}

static void mock_server_stop(mock_server_st *pstSrv)
{
  dm_close((dm_handle_st *)&pstSrv->stSrv, mock_on_srv_close);
  while (DM_FALSE == pstSrv->bClosed)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

/* ==================== Async Loopback HTTP Client Helper ==================== */

typedef struct test_http_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  char *pcReq;
  size_t uReqLen;
  char acResp[16384];
  size_t uRespLen;
  int iHttpStatus;
  bool_t bDone;
} test_http_cli_st;

static void cli_on_close(dm_handle_st *pstH)
{
  test_http_cli_st *pstC = (test_http_cli_st *)dm_handle_get_data(pstH);
  pstC->bDone = DM_TRUE;
}

static void cli_on_alloc(dm_handle_st *pstH, size_t uSuggested, dm_buf_st *pstBuf)
{
  (void)pstH;
  (void)uSuggested;
  pstBuf->base = (char *)dm_malloc_tag(4096u, DM_MEM_TAG_SCENARIO);
  pstBuf->len = (NULL != pstBuf->base) ? 4096u : 0u;
}

static void cli_on_read(dm_stream_st *pstStream, ssize_t nRead, const dm_buf_st *pstBuf)
{
  test_http_cli_st *pstC = (test_http_cli_st *)dm_handle_get_data((dm_handle_st *)pstStream);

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
    dm_free_tag(pstBuf->base);
    return;
  }
  if (NULL != pstBuf->base)
  {
    dm_free_tag(pstBuf->base);
  }
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
  }
}

static void cli_on_write(dm_write_st *pstReq, int iStatus)
{
  test_http_cli_st *pstC = (test_http_cli_st *)dm_req_get_data((dm_req_st *)pstReq);
  (void)iStatus;
  dm_free_tag(pstC->pcReq);
  pstC->pcReq = NULL;
  ASSERT_EQ_INT(dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read), 0);
}

static void cli_on_connect(dm_connect_st *pstReq, int iStatus)
{
  test_http_cli_st *pstC = (test_http_cli_st *)dm_req_get_data((dm_req_st *)pstReq);
  dm_buf_st stBuf;

  ASSERT_EQ_INT(iStatus, 0);
  dm_req_set_data((dm_req_st *)&pstC->stWrite, pstC);
  stBuf = dm_buf_init(pstC->pcReq, (unsigned int)pstC->uReqLen);
  ASSERT_EQ_INT(dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stBuf, 1u, cli_on_write),
                0);
}

static void http_post_sync(uint16 u16Port, const char *pcPath, const char *pcTokenOpt,
                           const char *pcExtraHdrOpt, const char *pcBody, test_http_cli_st *pstOut)
{
  struct sockaddr_in stAddr;
  size_t uBLen = (NULL != pcBody) ? strlen(pcBody) : 0u;
  char acBuf[8192];
  int iN = 0;
  const char *pcSp = NULL;

  memset(pstOut, 0, sizeof(*pstOut));
  if (NULL != pcTokenOpt)
  {
    iN = snprintf(acBuf, sizeof(acBuf),
                  "POST %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer %s\r\n"
                  "Content-Type: application/json\r\n%sContent-Length: %zu\r\n"
                  "Connection: close\r\n\r\n%s",
                  pcPath, (unsigned)u16Port, pcTokenOpt,
                  (NULL != pcExtraHdrOpt) ? pcExtraHdrOpt : "", uBLen,
                  (NULL != pcBody) ? pcBody : "");
  }
  else
  {
    iN = snprintf(acBuf, sizeof(acBuf),
                  "POST %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                  "Content-Type: application/json\r\n%sContent-Length: %zu\r\n"
                  "Connection: close\r\n\r\n%s",
                  pcPath, (unsigned)u16Port, (NULL != pcExtraHdrOpt) ? pcExtraHdrOpt : "", uBLen,
                  (NULL != pcBody) ? pcBody : "");
  }
  ASSERT_TRUE((iN > 0) && ((size_t)iN < sizeof(acBuf)));
  pstOut->pcReq = (char *)dm_malloc_tag((size_t)iN, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstOut->pcReq);
  memcpy(pstOut->pcReq, acBuf, (size_t)iN);
  pstOut->uReqLen = (size_t)iN;

  ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &pstOut->stTcp), 0);
  dm_handle_set_data((dm_handle_st *)&pstOut->stTcp, pstOut);
  dm_req_set_data((dm_req_st *)&pstOut->stConn, pstOut);
  ASSERT_EQ_INT(dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr), 0);
  ASSERT_EQ_INT(dm_tcp_connect(&pstOut->stConn, &pstOut->stTcp, (const struct sockaddr *)&stAddr,
                               cli_on_connect),
                0);

  while (DM_FALSE == pstOut->bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  pcSp = strchr(pstOut->acResp, ' ');
  if (NULL != pcSp)
  {
    pstOut->iHttpStatus = (int)strtol(pcSp + 1u, NULL, 10);
  }
}

/* ==================== Observer Hooks ==================== */

typedef struct test_obs
{
  bool_t bForceBudgetBlocked;
  uint32 u32CircuitEvents;
  bf_proxy_circuit_ev_st stLastCircuit;
  uint32 u32UsageEvents;
  bf_proxy_usage_ev_st stLastUsage;
  int iDbPending;
  int iLastDbRc;
} test_obs_st;

static void on_obs_circuit(const bf_proxy_circuit_ev_st *pstEv, void *pvUser)
{
  test_obs_st *pstO = (test_obs_st *)pvUser;
  pstO->u32CircuitEvents++;
  pstO->stLastCircuit = *pstEv;
}

static void on_obs_usage(const bf_proxy_usage_ev_st *pstEv, void *pvUser)
{
  test_obs_st *pstO = (test_obs_st *)pvUser;
  pstO->u32UsageEvents++;
  pstO->stLastUsage = *pstEv;
}

static bool_t on_obs_budget(int64 i64ProjID, void *pvUser)
{
  test_obs_st *pstO = (test_obs_st *)pvUser;
  (void)i64ProjID;
  return pstO->bForceBudgetBlocked;
}

static void on_db_done(int iRc, void *pvUser)
{
  test_obs_st *pstO = (test_obs_st *)pvUser;
  pstO->iLastDbRc = iRc;
  pstO->iDbPending--;
}

static void wait_db_done(test_obs_st *pstO)
{
  while (pstO->iDbPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

typedef struct sum_wait
{
  int iPending;
  int iRc;
  bf_usage_summary_st stSum;
} sum_wait_st;

static void on_summary_done(int iRc, const bf_usage_query_res_st *pstRes, void *pvUser)
{
  sum_wait_st *pstW = (sum_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->stSum = pstRes->stSum;
  }
  pstW->iPending--;
}

static int upsert_upstream_helper(uint8 u8Flag, const char *pcJson, int64 *pi64IdOut,
                                  test_obs_st *pstObs)
{
  char acBuf[1024];
  size_t uLen = strlen(pcJson);
  int iRc = DM_OK;

  ASSERT_TRUE(uLen < sizeof(acBuf));
  memcpy(acBuf, pcJson, uLen + 1u);
  if (NULL != pstObs)
  {
    pstObs->iDbPending++;
  }
  iRc = bf_proxy_upstream_upsert_frame(u8Flag, (uint8 *)acBuf, uLen, pi64IdOut,
                                       (NULL != pstObs) ? on_db_done : NULL, pstObs);
  if (DM_OK != iRc)
  {
    if (NULL != pstObs)
    {
      pstObs->iDbPending--;
    }
    return iRc;
  }
  if (NULL != pstObs)
  {
    wait_db_done(pstObs);
  }
  return DM_OK;
}

/* ==================== TC-CLI-028: Guardrails, Auth, Failover, Mid-Stream Abort
 * ==================== */

static void test_tc_cli_028_guardrails_and_circuit_breaker(void)
{
  char acDir[512];
  char acDb[560];
  char acTok[BF_PROXY_TOKEN_CAP];
  bf_proxy_hooks_st stHooks;
  bf_proxy_config_st stCfg;
  bf_proxy_status_st stStat;
  test_obs_st stObs;
  mock_server_st stU1;
  mock_server_st stU2;
  mock_server_st stU3;
  test_http_cli_st stCli;
  char acJson[512];
  int64 i64U1 = 0;
  int64 i64U2 = 0;
  int64 i64U3 = 0;
  uint16 u16Port = 0u;

  make_temp_dir("tc028", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/proxy28.db", acDir);

  memset(&stObs, 0, sizeof(stObs));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnCircuit = on_obs_circuit;
  stHooks.pfOnUsage = on_obs_usage;
  stHooks.pfIsBudgetBlocked = on_obs_budget;
  stHooks.bForwardUsageToM6 = DM_TRUE;
  stHooks.pvUser = &stObs;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. Enable proxy on 127.0.0.1:0 with cb_fails=2 */
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.bEnabled = DM_TRUE;
  stCfg.u16ListenPort = 0u;
  stCfg.u32DefaultCbFails = 2u;
  stCfg.u32DefaultCbCooldownMs = 60000u;
  stCfg.bFailoverOn429 = DM_TRUE;
  stCfg.bFailoverOn5xx = DM_TRUE;
  stCfg.u32MaxFailoverHops = 3u;
  stCfg.bProtocolBridgeOn = DM_FALSE;

  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_config_set(&stCfg, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);

  u16Port = bf_proxy_listen_port_get();
  ASSERT_TRUE(u16Port > 0u);
  ASSERT_EQ_INT(bf_proxy_token_get(acTok, sizeof(acTok)), DM_OK);
  ASSERT_EQ_INT(strlen(acTok), BF_PROXY_TOKEN_LEN);
  ASSERT_EQ_INT(memcmp(acTok, "bfprx_", 6u), 0);

  /* 2. Security guardrails: Self-loop (-211002), Forbidden host (-211004), Missing 0x04 (-211005)
   */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"claude\",\"name\":\"loop_u\",\"base_url\":\"http://127.0.0.1:%u\"}",
                 (unsigned)u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, NULL, NULL),
                BF_PROXY_E_LOOP_DETECTED);
  ASSERT_EQ_INT(bf_cli_exit_code(BF_PROXY_E_LOOP_DETECTED), BF_CLI_EXIT_GUARDRAIL);

  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"vendor\":\"claude\",\"name\":\"loop_lh\",\"base_url\":\"http://localhost:%u\"}",
      (unsigned)u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, NULL, NULL),
                BF_PROXY_E_LOOP_DETECTED);

  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE,
                                       "{\"vendor\":\"claude\",\"name\":\"meta\",\"base_url\":"
                                       "\"http://169.254.169.254/latest\"}",
                                       NULL, NULL),
                BF_PROXY_E_FORBIDDEN_HOST);
  ASSERT_EQ_INT(
      upsert_upstream_helper(
          DM_FRAME_F_SENSITIVE,
          "{\"vendor\":\"claude\",\"name\":\"lan\",\"base_url\":\"http://10.0.0.5:8080\"}", NULL,
          NULL),
      BF_PROXY_E_FORBIDDEN_HOST);

  /* Missing DM_FRAME_F_SENSITIVE (0x04) must zeroize input buffer AND return -211005 */
  {
    char acSensBuf[256];
    size_t uSLen = 0u;
    size_t k = 0u;
    (void)snprintf(
        acSensBuf, sizeof(acSensBuf),
        "{\"vendor\":\"claude\",\"name\":\"noflag\",\"base_url\":\"https://api.example.com\","
        "\"api_key\":\"secret_must_be_wiped\"}");
    uSLen = strlen(acSensBuf);
    ASSERT_EQ_INT(bf_proxy_upstream_upsert_frame(0u, (uint8 *)acSensBuf, uSLen, NULL, NULL, NULL),
                  BF_PROXY_E_SENSITIVE_REQUIRED);
    for (k = 0u; k < uSLen; k++)
    {
      ASSERT_EQ_INT((uint8)acSensBuf[k], 0u);
    }
  }

  /* 3. Auth rejection (401 without token or with wrong token) */
  http_post_sync(u16Port, "/v1/messages", NULL, NULL, "{}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 401);

  http_post_sync(u16Port, "/v1/messages",
                 "bfprx_0000000000000000000000000000000000000000000000000000000000000000", NULL,
                 "{}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 401);

  /* 4. Budget guardrail (-211003) */
  stObs.bForceBudgetBlocked = DM_TRUE;
  http_post_sync(u16Port, "/v1/messages", acTok, NULL, "{}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 429);
  ASSERT_TRUE(NULL != strstr(stCli.acResp, "BF_PROXY_E_BUDGET_EXCEEDED"));
  ASSERT_TRUE(NULL != strstr(stCli.acResp, "-211003"));
  stObs.bForceBudgetBlocked = DM_FALSE;

  /* 5. Real Mock HTTP upstreams: U1 (500, pri=10, cb_fails=2) + U2 (200, pri=20) */
  mock_server_start(&stU1, MOCK_500);
  mock_server_start(&stU2, MOCK_OK_JSON);

  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"claude\",\"name\":\"u1_fail\",\"base_url\":\"http://127.0.0.1:%u\","
                 "\"priority\":10,\"cb_fails\":2,\"cb_cooldown_ms\":60000,\"api_key\":\"key_u1\"}",
                 (unsigned)stU1.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64U1, &stObs), DM_OK);

  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"claude\",\"name\":\"u2_ok\",\"base_url\":\"http://127.0.0.1:%u\","
                 "\"priority\":20,\"cb_fails\":2,\"cb_cooldown_ms\":60000,\"api_key\":\"key_u2\"}",
                 (unsigned)stU2.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64U2, &stObs), DM_OK);

  /* Request 1: U1 returns 500 (fail 1/2), auto-failover to U2 -> 200 */
  http_post_sync(u16Port, "/v1/messages", acTok, NULL, "{\"ping\":1}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(stU1.u32ReqCount, 1u);
  ASSERT_EQ_INT(stU2.u32ReqCount, 1u);

  /* Request 2: U1 returns 500 (fail 2/2 -> OPEN!), auto-failover to U2 -> 200 */
  http_post_sync(u16Port, "/v1/messages", acTok, NULL, "{\"ping\":2}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(stU1.u32ReqCount, 2u);
  ASSERT_EQ_INT(stU2.u32ReqCount, 2u);
  ASSERT_TRUE(stObs.u32CircuitEvents >= 1u);
  ASSERT_EQ_INT(stObs.stLastCircuit.eNewState, BF_PROXY_CB_OPEN);

  /* Request 3: U1 is OPEN -> skipped completely! Goes straight to U2 */
  http_post_sync(u16Port, "/v1/messages", acTok, NULL, "{\"ping\":3}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(stU1.u32ReqCount, 2u); /* U1 NOT touched! */
  ASSERT_EQ_INT(stU2.u32ReqCount, 3u);

  /* 6. Mid-stream abort after first byte: MUST NOT retry/failover to U3! */
  mock_server_start(&stU3, MOCK_OK_JSON);
  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"vendor\":\"claude\",\"name\":\"u3_backup\",\"base_url\":\"http://127.0.0.1:%u\","
      "\"priority\":30,\"cb_fails\":2,\"cb_cooldown_ms\":60000}",
      (unsigned)stU3.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64U3, &stObs), DM_OK);
  stU2.eMode = MOCK_MID_STREAM_ABORT;

  http_post_sync(u16Port, "/v1/messages", acTok, NULL, "{\"stream\":true}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(stU3.u32ReqCount, 0u); /* Zero retry after first byte! */
  ASSERT_TRUE(NULL != strstr(stCli.acResp, "BF_PROXY_E_UPSTREAM_DOWN"));
  ASSERT_TRUE(NULL != strstr(stCli.acResp, "\"mid_stream_abort\":true"));
  ASSERT_EQ_INT(bf_proxy_status_get(&stStat), DM_OK);
  ASSERT_EQ_INT(stStat.iLastErrCode, BF_PROXY_E_UPSTREAM_DOWN);
  ASSERT_EQ_INT(stStat.u64TotalMidStreamAborts, 1u);

  /* 7. Health reset restores U1 from OPEN -> CLOSED */
  {
    char *pcResp = NULL;
    size_t uRLen = 0u;
    bf_proxy_upstream_st astList[8];
    uint32 u32N = 0u;

    ASSERT_EQ_INT(bf_proxy_rpc_dispatch(BF_RPC_PROXY_HEALTH_RESET, 0u, NULL, 0u, &pcResp, &uRLen),
                  DM_OK);
    ASSERT_TRUE(NULL != strstr(pcResp, "\"ok\":true"));
    dm_free_tag(pcResp);

    ASSERT_EQ_INT(bf_proxy_upstream_list(astList, 8u, &u32N), DM_OK);
    ASSERT_EQ_INT(u32N, 3u);
    ASSERT_EQ_INT(astList[0].i64ID, i64U1);
    ASSERT_EQ_INT(astList[0].eCbState, BF_PROXY_CB_CLOSED);
    ASSERT_EQ_INT(astList[0].u32ConsecFails, 0u);
  }

  mock_server_stop(&stU1);
  mock_server_stop(&stU2);
  mock_server_stop(&stU3);
  bf_api_proxy_fini();
  bf_svc_usage_fini();
  dm_db_close();
  pump_loop_ms(16);
}

/* ==================== TC-CLI-029: BF-259 Bidirectional Bridge & Pass-Through ====================
 */

static void test_tc_cli_029_bidirectional_bridge_and_passthrough(void)
{
  char acDir[512];
  char acDb[560];
  char acTok[BF_PROXY_TOKEN_CAP];
  bf_proxy_hooks_st stHooks;
  bf_proxy_config_st stCfg;
  test_obs_st stObs;
  mock_server_st stGemMock;
  mock_server_st stAnthMock;
  test_http_cli_st stCli;
  char acJson[768];
  int64 i64GemID = 0;
  int64 i64AnthID = 0;
  uint16 u16Port = 0u;

  make_temp_dir("tc029", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/proxy29.db", acDir);

  memset(&stObs, 0, sizeof(stObs));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfOnUsage = on_obs_usage;
  stHooks.bForwardUsageToM6 = DM_TRUE;
  stHooks.pvUser = &stObs;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.bEnabled = DM_TRUE;
  stCfg.u16ListenPort = 0u;
  stCfg.u32DefaultCbFails = 3u;
  stCfg.u32DefaultCbCooldownMs = 30000u;
  stCfg.bFailoverOn429 = DM_TRUE;
  stCfg.bFailoverOn5xx = DM_TRUE;
  stCfg.u32MaxFailoverHops = 2u;
  stCfg.bProtocolBridgeOn = DM_TRUE;

  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_config_set(&stCfg, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);
  u16Port = bf_proxy_listen_port_get();
  ASSERT_EQ_INT(bf_proxy_token_get(acTok, sizeof(acTok)), DM_OK);

  mock_server_start(&stGemMock, MOCK_GEMINI_SSE);
  mock_server_start(&stAnthMock, MOCK_ANTHROPIC_SSE);

  /* Upsert upstream 1: anthropic_to_gemini (vendor="agy") */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"agy\",\"name\":\"gem_bridge\",\"base_url\":\"http://127.0.0.1:%u\","
                 "\"priority\":10,\"bridge_mode\":\"anthropic_to_gemini\","
                 "\"model_map_json\":\"{\\\"claude-sonnet-4-5\\\":\\\"gemini-2.5-pro\\\"}\"}",
                 (unsigned)stGemMock.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64GemID, &stObs), DM_OK);

  /* Upsert upstream 2: gemini_to_anthropic (vendor="claude") */
  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"vendor\":\"claude\",\"name\":\"anth_bridge\",\"base_url\":\"http://127.0.0.1:%u\","
      "\"priority\":10,\"bridge_mode\":\"gemini_to_anthropic\","
      "\"model_map_json\":\"{\\\"gemini-2.5-pro\\\":\\\"claude-sonnet-4-5\\\"}\"}",
      (unsigned)stAnthMock.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64AnthID, &stObs), DM_OK);

  /* 1. Anthropic -> Gemini request (system + text + image + tool_use + tool_result + tools) */
  {
    static const char acAnthReq[] =
        "{\"model\":\"claude-sonnet-4-5\",\"stream\":true,\"max_tokens\":1024,"
        "\"system\":\"You are helpful.\","
        "\"tools\":[{\"name\":\"get_weather\",\"description\":\"Get weather\","
        "\"input_schema\":{\"type\":\"object\",\"properties\":{\"city\":{\"type\":\"string\"}}}}],"
        "\"messages\":["
        "{\"role\":\"user\",\"content\":["
        "{\"type\":\"text\",\"text\":\"Check weather\"},"
        "{\"type\":\"image\",\"source\":{\"type\":\"base64\",\"media_type\":\"image/"
        "png\",\"data\":\"iVBORw==\"}}"
        "]},"
        "{\"role\":\"assistant\",\"content\":["
        "{\"type\":\"tool_use\",\"id\":\"toolu_01\",\"name\":\"get_weather\",\"input\":{\"city\":"
        "\"Tokyo\"}}"
        "]},"
        "{\"role\":\"user\",\"content\":["
        "{\"type\":\"tool_result\",\"tool_use_id\":\"toolu_01\",\"name\":\"get_weather\","
        "\"content\":\"22C sunny\"}"
        "]}]}";

    http_post_sync(u16Port, "/v1/messages", acTok, "x-bf-proxy-vendor: agy\r\nx-bf-proj-id: 42\r\n",
                   acAnthReq, &stCli);
    ASSERT_EQ_INT(stCli.iHttpStatus, 200);

    /* Verify translated Gemini request received by Mock Gemini */
    ASSERT_TRUE(NULL != strstr(stGemMock.acLastReq,
                               "POST /v1beta/models/gemini-2.5-pro:streamGenerateContent?alt=sse"));
    ASSERT_TRUE(NULL != strstr(stGemMock.acLastReq, "\"systemInstruction\""));
    ASSERT_TRUE(NULL != strstr(stGemMock.acLastReq, "\"inlineData\""));
    ASSERT_TRUE(NULL != strstr(stGemMock.acLastReq, "\"functionCall\""));
    ASSERT_TRUE(NULL != strstr(stGemMock.acLastReq, "\"functionResponse\""));
    ASSERT_TRUE(NULL != strstr(stGemMock.acLastReq, "\"functionDeclarations\""));

    /* Verify translated Anthropic SSE returned to client */
    ASSERT_TRUE(NULL != strstr(stCli.acResp, "event: message_start"));
    ASSERT_TRUE(NULL != strstr(stCli.acResp, "Hello from Gemini"));
    ASSERT_TRUE(NULL != strstr(stCli.acResp, "\"type\":\"tool_use\""));
    ASSERT_TRUE(NULL != strstr(stCli.acResp, "\"name\":\"get_weather\""));
    ASSERT_TRUE(NULL != strstr(stCli.acResp, "event: message_delta"));
    ASSERT_TRUE(NULL != strstr(stCli.acResp, "\"output_tokens\":45"));
    ASSERT_TRUE(NULL != strstr(stCli.acResp, "event: message_stop"));

    /* Verify EV_PROXY_USAGE hook & M6 ledger received tokens */
    ASSERT_EQ_INT(stObs.u32UsageEvents, 1u);
    ASSERT_EQ_INT(stObs.stLastUsage.i64ProjID, 42);
    ASSERT_EQ_INT(stObs.stLastUsage.i64InputTokens, 120);
    ASSERT_EQ_INT(stObs.stLastUsage.i64OutputTokens, 45);
    ASSERT_EQ_INT(stObs.stLastUsage.i64CacheReadTokens, 10);

    {
      sum_wait_st stW;
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ_INT(usage_query_turns(42, NULL, 0, 0, 1u, on_summary_done, &stW), DM_OK);
      while (stW.iPending > 0)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      ASSERT_EQ_INT(stW.iRc, DM_OK);
      ASSERT_EQ_INT(stW.stSum.i64InputTokens, 120);
      ASSERT_EQ_INT(stW.stSum.i64OutputTokens, 45);
    }
  }

  /* 2. Gemini -> Anthropic request (reverse bridge) */
  {
    static const char acGemReq[] =
        "{\"systemInstruction\":{\"parts\":[{\"text\":\"Be concise.\"}]},"
        "\"tools\":[{\"functionDeclarations\":[{\"name\":\"calc_sum\",\"description\":\"Add\","
        "\"parameters\":{\"type\":\"object\"}}]}],"
        "\"contents\":["
        "{\"role\":\"user\",\"parts\":[{\"text\":\"Add 2 and 3\"},"
        "{\"inlineData\":{\"mimeType\":\"image/jpeg\",\"data\":\"/9j/4AA=\"}}]},"
        "{\"role\":\"model\",\"parts\":[{\"functionCall\":{\"name\":\"calc_sum\",\"args\":{\"a\":2,"
        "\"b\":3}}}]},"
        "{\"role\":\"user\",\"parts\":[{\"functionResponse\":{\"name\":\"calc_sum\",\"response\":{"
        "\"tool_use_id\":\"toolu_1\",\"content\":\"5\"}}}]}"
        "],\"generationConfig\":{\"maxOutputTokens\":512}}";

    http_post_sync(u16Port, "/v1beta/models/gemini-2.5-pro:streamGenerateContent?alt=sse", acTok,
                   "x-bf-proxy-vendor: claude\r\nx-bf-proj-id: 43\r\n", acGemReq, &stCli);
    ASSERT_EQ_INT(stCli.iHttpStatus, 200);

    /* Verify translated Anthropic request received by Mock Anthropic */
    ASSERT_TRUE(NULL != strstr(stAnthMock.acLastReq, "POST /v1/messages HTTP/1.1"));
    ASSERT_TRUE(NULL != strstr(stAnthMock.acLastReq, "\"model\":\"claude-sonnet-4-5\""));
    ASSERT_TRUE(NULL != strstr(stAnthMock.acLastReq, "\"system\":\"Be concise.\""));
    ASSERT_TRUE(NULL != strstr(stAnthMock.acLastReq, "\"type\":\"image\""));
    ASSERT_TRUE(NULL != strstr(stAnthMock.acLastReq, "\"type\":\"tool_use\""));
    ASSERT_TRUE(NULL != strstr(stAnthMock.acLastReq, "\"type\":\"tool_result\""));
    ASSERT_TRUE(NULL != strstr(stAnthMock.acLastReq, "\"input_schema\""));

    /* Verify translated Gemini SSE returned to client */
    ASSERT_TRUE(NULL != strstr(stCli.acResp, "Hello from Claude"));
    ASSERT_TRUE(NULL != strstr(stCli.acResp, "\"functionCall\":{\"name\":\"calc_sum\""));
    ASSERT_TRUE(NULL != strstr(stCli.acResp, "\"promptTokenCount\":80"));
    ASSERT_TRUE(NULL != strstr(stCli.acResp, "\"candidatesTokenCount\":30"));

    ASSERT_EQ_INT(stObs.u32UsageEvents, 2u);
    ASSERT_EQ_INT(stObs.stLastUsage.i64InputTokens, 80);
    ASSERT_EQ_INT(stObs.stLastUsage.i64OutputTokens, 30);
  }

  /* 3. protocol_bridge_on = false -> zero-intervention transparent pass-through */
  stCfg.bProtocolBridgeOn = DM_FALSE;
  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_config_set(&stCfg, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);
  stGemMock.eMode = MOCK_ECHO_RAW;

  {
    static const char acRawBody[] = "{\"raw_verbatim\":true,\"nested\":[1,2,3]}";
    http_post_sync(u16Port, "/v1/raw-pass?keep=1", acTok, "x-bf-proxy-vendor: agy\r\n", acRawBody,
                   &stCli);
    ASSERT_EQ_INT(stCli.iHttpStatus, 200);
    ASSERT_TRUE(NULL != strstr(stGemMock.acLastReq, "POST /v1/raw-pass?keep=1 HTTP/1.1"));
    ASSERT_TRUE(NULL != strstr(stGemMock.acLastReq, acRawBody));
    ASSERT_TRUE(NULL != strstr(stCli.acResp, acRawBody));
  }

  mock_server_stop(&stGemMock);
  mock_server_stop(&stAnthMock);
  bf_api_proxy_fini();
  bf_svc_usage_fini();
  dm_db_close();
  pump_loop_ms(16);

  /* 4. Reopen DB to verify persistent migration + reload of proxy_config & proxy_upstream */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);
  {
    bf_proxy_upstream_st astReload[8];
    uint32 u32Count = 0u;
    bf_proxy_status_st stStat;
    ASSERT_EQ_INT(bf_proxy_status_get(&stStat), DM_OK);
    ASSERT_EQ_INT(stStat.bEnabled, DM_TRUE);
    ASSERT_EQ_INT(stStat.bProtocolBridgeOn, DM_FALSE);
    ASSERT_EQ_INT(bf_proxy_upstream_list(astReload, 8u, &u32Count), DM_OK);
    ASSERT_EQ_INT(u32Count, 2u);
  }
  bf_api_proxy_fini();
  dm_db_close();
  pump_loop_ms(16);
}

/* ==================== Red-Team R1 Regressions (P0-1/P0-4/P1-2/P1-3/P2-1) ==================== */

static void http_raw_sync(uint16 u16Port, const char *pcRaw, size_t uRawLen,
                          test_http_cli_st *pstOut)
{
  struct sockaddr_in stAddr;
  const char *pcSp = NULL;

  memset(pstOut, 0, sizeof(*pstOut));
  if (uRawLen > 0u)
  {
    pstOut->pcReq = (char *)dm_malloc_tag(uRawLen, DM_MEM_TAG_SCENARIO);
    ASSERT_TRUE(NULL != pstOut->pcReq);
    memcpy(pstOut->pcReq, pcRaw, uRawLen);
    pstOut->uReqLen = uRawLen;
  }
  ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &pstOut->stTcp), 0);
  dm_handle_set_data((dm_handle_st *)&pstOut->stTcp, pstOut);
  dm_req_set_data((dm_req_st *)&pstOut->stConn, pstOut);
  ASSERT_EQ_INT(dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr), 0);
  ASSERT_EQ_INT(dm_tcp_connect(&pstOut->stConn, &pstOut->stTcp, (const struct sockaddr *)&stAddr,
                               cli_on_connect),
                0);
  while (DM_FALSE == pstOut->bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  pcSp = strchr(pstOut->acResp, ' ');
  if (NULL != pcSp)
  {
    pstOut->iHttpStatus = (int)strtol(pcSp + 1u, NULL, 10);
  }
}

typedef struct silent_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  char acResp[4096];
  size_t uRespLen;
  int iHttpStatus;
  bool_t bDone;
} silent_cli_st;

static void silent_on_close(dm_handle_st *pstH)
{
  silent_cli_st *pstC = (silent_cli_st *)dm_handle_get_data(pstH);
  pstC->bDone = DM_TRUE;
}

static void silent_on_read(dm_stream_st *pstStream, ssize_t nRead, const dm_buf_st *pstBuf)
{
  silent_cli_st *pstC = (silent_cli_st *)dm_handle_get_data((dm_handle_st *)pstStream);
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
    dm_free_tag(pstBuf->base);
    return;
  }
  if (NULL != pstBuf->base)
  {
    dm_free_tag(pstBuf->base);
  }
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    dm_close((dm_handle_st *)&pstC->stTcp, silent_on_close);
  }
}

static void silent_on_connect(dm_connect_st *pstReq, int iStatus)
{
  silent_cli_st *pstC = (silent_cli_st *)dm_req_get_data((dm_req_st *)pstReq);
  ASSERT_EQ_INT(iStatus, 0);
  /* Send NOTHING (unauthenticated idle socket) and wait for 408 timeout */
  ASSERT_EQ_INT(dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, silent_on_read), 0);
}

typedef struct abort_probe_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  dm_timer_st stCloseTimer;
  char *pcReq;
  size_t uReqLen;
  int iOpen;
} abort_probe_cli_st;

static void ab_on_close(dm_handle_st *pstH)
{
  abort_probe_cli_st *pstC = (abort_probe_cli_st *)dm_handle_get_data(pstH);
  pstC->iOpen--;
}

static void ab_on_timer(dm_timer_st *pstT)
{
  abort_probe_cli_st *pstC = (abort_probe_cli_st *)dm_handle_get_data((dm_handle_st *)pstT);
  dm_close((dm_handle_st *)&pstC->stCloseTimer, ab_on_close);
  dm_close((dm_handle_st *)&pstC->stTcp, ab_on_close);
}

static void ab_on_write(dm_write_st *pstW, int iStatus)
{
  abort_probe_cli_st *pstC = (abort_probe_cli_st *)dm_req_get_data((dm_req_st *)pstW);
  (void)iStatus;
  dm_free_tag(pstC->pcReq);
  pstC->pcReq = NULL;
  ASSERT_EQ_INT(dm_timer_start(&pstC->stCloseTimer, ab_on_timer, 40u, 0u), 0);
}

static void ab_on_connect(dm_connect_st *pstReq, int iStatus)
{
  abort_probe_cli_st *pstC = (abort_probe_cli_st *)dm_req_get_data((dm_req_st *)pstReq);
  dm_buf_st stBuf;
  ASSERT_EQ_INT(iStatus, 0);
  dm_req_set_data((dm_req_st *)&pstC->stWrite, pstC);
  stBuf = dm_buf_init(pstC->pcReq, (unsigned int)pstC->uReqLen);
  ASSERT_EQ_INT(dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stBuf, 1u, ab_on_write), 0);
}

typedef struct push_cap
{
  uint32 u32Count;
  char acLast[1024];
} push_cap_st;

static int on_push_cap(dm_conn_id_t u64ConnID, uint16 u16TopicID, const void *pvJson, uint32 u32Len,
                       void *pvUser)
{
  push_cap_st *pstCap = (push_cap_st *)pvUser;
  (void)u64ConnID;
  (void)u16TopicID;
  if ((NULL != pvJson) && (u32Len < sizeof(pstCap->acLast)))
  {
    memcpy(pstCap->acLast, pvJson, u32Len);
    pstCap->acLast[u32Len] = '\0';
    pstCap->u32Count++;
  }
  return DM_OK;
}

static void test_red_team_r1_regressions(void)
{
  char acDir[512];
  char acDb[560];
  char acTok[BF_PROXY_TOKEN_CAP];
  bf_proxy_config_st stCfg;
  test_obs_st stObs;
  mock_server_st stMock;
  test_http_cli_st stCli;
  char acJson[768];
  uint16 u16Port = 0u;
  bf_svc_sec_hooks_st stSecHooks;
  bf_svc_push_hooks_st stPushHooks;
  push_cap_st stPushCap;

  /* ---- P1-2 & P0-4 direct unit assertions on bridge translator ---- */
  {
    char acPath[256];
    char acModel[128];
    char *pcOut = NULL;
    size_t uOutLen = 0u;
    dm_json_doc_t *pstParsed = NULL;

    /* P1-2: unknown block ("thinking") after "text" MUST NOT produce trailing comma */
    static const char acThinkingReq[] =
        "{\"model\":\"claude-sonnet-4-5\",\"stream\":true,\"messages\":[{"
        "\"role\":\"user\",\"content\":["
        "{\"type\":\"text\",\"text\":\"hello\"},"
        "{\"type\":\"thinking\",\"thinking\":\"secret thought\"}"
        "]}]}";
    ASSERT_EQ_INT(bf_proxy_bridge_req_translate(BF_PROXY_BRIDGE_ANTHROPIC_TO_GEMINI, "/v1/messages",
                                                acThinkingReq, sizeof(acThinkingReq) - 1u, NULL,
                                                acPath, sizeof(acPath), &pcOut, &uOutLen, acModel,
                                                sizeof(acModel)),
                  DM_OK);
    pstParsed = dm_json_read(pcOut, uOutLen, 65536u, NULL);
    ASSERT_TRUE(NULL != pstParsed);
    ASSERT_EQ_INT(
        strcmp(dm_json_str(dm_json_doc_root(pstParsed), "/contents/0/parts/0/text", ""), "hello"),
        0);
    dm_json_doc_free(pstParsed);
    dm_free_tag(pcOut);

    /* P0-4: CRLF / space / traversal in /model MUST be rejected with DM_INVALID */
    static const char acInjectReq[] =
        "{\"model\":\"gemini\\r\\nX-Evil: 1\",\"stream\":true,\"messages\":[]}";
    ASSERT_EQ_INT(bf_proxy_bridge_req_translate(BF_PROXY_BRIDGE_ANTHROPIC_TO_GEMINI, "/v1/messages",
                                                acInjectReq, sizeof(acInjectReq) - 1u, NULL, acPath,
                                                sizeof(acPath), &pcOut, &uOutLen, acModel,
                                                sizeof(acModel)),
                  DM_INVALID);
    ASSERT_TRUE(NULL == pcOut);

    static const char acDotDotReq[] = "{\"model\":\"../admin\",\"stream\":true,\"messages\":[]}";
    ASSERT_EQ_INT(bf_proxy_bridge_req_translate(BF_PROXY_BRIDGE_ANTHROPIC_TO_GEMINI, "/v1/messages",
                                                acDotDotReq, sizeof(acDotDotReq) - 1u, NULL, acPath,
                                                sizeof(acPath), &pcOut, &uOutLen, acModel,
                                                sizeof(acModel)),
                  DM_INVALID);
  }

  /* ---- Live proxy setup with M4 Vault & M2 Push ---- */
  make_temp_dir("r1reg", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/r1.db", acDir);

  memset(&stObs, 0, sizeof(stObs));
  memset(&stPushCap, 0, sizeof(stPushCap));
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = on_push_cap;
  stPushHooks.pvUser = &stPushCap;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(&stPushHooks), DM_OK);
  ASSERT_EQ_INT(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ_INT(bf_test_vault_unlock(acDir), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  mock_server_start(&stMock, MOCK_OK_JSON);

  /* P1-3 (port 0 blind-spot): register upstream pointing to a free port while disabled,
   * then try to start proxy on that exact port -> MUST fail with BF_PROXY_E_LOOP_DETECTED */
  {
    mock_server_st stProbePort;
    uint16 u16VictimPort = 0u;
    int64 i64LoopID = 0;

    mock_server_start(&stProbePort, MOCK_OK_JSON);
    u16VictimPort = stProbePort.u16Port;
    mock_server_stop(&stProbePort);

    (void)snprintf(
        acJson, sizeof(acJson),
        "{\"vendor\":\"claude\",\"name\":\"pre_loop\",\"base_url\":\"http://127.0.0.1:%u\"}",
        (unsigned)u16VictimPort);
    ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64LoopID, &stObs), DM_OK);

    memset(&stCfg, 0, sizeof(stCfg));
    stCfg.bEnabled = DM_TRUE;
    stCfg.u16ListenPort = u16VictimPort;
    stCfg.u32DefaultCbFails = 1u;
    stCfg.u32DefaultCbCooldownMs = 1000u;
    stCfg.bFailoverOn429 = DM_TRUE;
    stCfg.bFailoverOn5xx = DM_TRUE;
    stCfg.u32MaxFailoverHops = 2u;
    stCfg.bProtocolBridgeOn = DM_TRUE;
    ASSERT_EQ_INT(bf_proxy_config_set(&stCfg, NULL, NULL), BF_PROXY_E_LOOP_DETECTED);

    stObs.iDbPending = 1;
    ASSERT_EQ_INT(bf_proxy_upstream_delete(i64LoopID, on_db_done, &stObs), DM_OK);
    wait_db_done(&stObs);
  }

  /* Now start proxy on ephemeral port 0 */
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.bEnabled = DM_TRUE;
  stCfg.u16ListenPort = 0u;
  stCfg.u32DefaultCbFails = 1u;
  stCfg.u32DefaultCbCooldownMs = 1000u;
  stCfg.bFailoverOn429 = DM_TRUE;
  stCfg.bFailoverOn5xx = DM_TRUE;
  stCfg.u32MaxFailoverHops = 2u;
  stCfg.bProtocolBridgeOn = DM_TRUE;
  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_config_set(&stCfg, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);
  u16Port = bf_proxy_listen_port_get();
  ASSERT_EQ_INT(bf_proxy_token_get(acTok, sizeof(acTok)), DM_OK);

  /* Upsert upstream with quotes/backslash in name (P2-1) + api_key saved to M4 Vault (P1-3) */
  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"vendor\":\"claude\",\"name\":\"u\\\"q\\\\s\",\"base_url\":\"http://127.0.0.1:%u\","
      "\"priority\":10,\"cb_fails\":1,\"cb_cooldown_ms\":1000,"
      "\"bridge_mode\":\"anthropic_to_gemini\",\"api_key\":\"vault_key_r1_ok\"}",
      (unsigned)stMock.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, NULL, &stObs), DM_OK);

  /* P0-1: Silent unauthenticated TCP connection times out -> 408 Request Timeout & 0 upstream hits
   */
  {
    silent_cli_st stSilent;
    struct sockaddr_in stAddr;
    const char *pcSp = NULL;

    {
      bf_proxy_hooks_st stTmoHooks;
      memset(&stTmoHooks, 0, sizeof(stTmoHooks));
      stTmoHooks.bForwardUsageToM6 = DM_TRUE;
      stTmoHooks.u32ReqTimeoutMs = 80u;
      ASSERT_EQ_INT(bf_api_proxy_init(&stTmoHooks), DM_OK);
    }
    memset(&stSilent, 0, sizeof(stSilent));
    ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &stSilent.stTcp), 0);
    dm_handle_set_data((dm_handle_st *)&stSilent.stTcp, &stSilent);
    dm_req_set_data((dm_req_st *)&stSilent.stConn, &stSilent);
    ASSERT_EQ_INT(dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr), 0);
    ASSERT_EQ_INT(dm_tcp_connect(&stSilent.stConn, &stSilent.stTcp,
                                 (const struct sockaddr *)&stAddr, silent_on_connect),
                  0);
    while (DM_FALSE == stSilent.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    pcSp = strchr(stSilent.acResp, ' ');
    ASSERT_TRUE(NULL != pcSp);
    stSilent.iHttpStatus = (int)strtol(pcSp + 1u, NULL, 10);
    ASSERT_EQ_INT(stSilent.iHttpStatus, 408);
    ASSERT_EQ_INT(stMock.u32ReqCount, 0u); /* NEVER reached upstream! */
    {
      bf_proxy_hooks_st stTmoHooks;
      memset(&stTmoHooks, 0, sizeof(stTmoHooks));
      stTmoHooks.bForwardUsageToM6 = DM_TRUE;
      ASSERT_EQ_INT(bf_api_proxy_init(&stTmoHooks), DM_OK);
    }
  }

  /* P0-4 end-to-end: /model with \r\n returns HTTP 400 and upstream receives 0 requests */
  {
    static const char acBadModel[] =
        "{\"model\":\"bad\\r\\nInject: 1\",\"stream\":true,\"messages\":[]}";
    http_post_sync(u16Port, "/v1/messages", acTok, NULL, acBadModel, &stCli);
    ASSERT_EQ_INT(stCli.iHttpStatus, 400);
    ASSERT_EQ_INT(stMock.u32ReqCount, 0u);
  }

  /* P1-3: Client Transfer-Encoding: chunked (valid decode, hex overflow -> 400, unsupported TE ->
   * 501) */
  stCfg.bProtocolBridgeOn = DM_FALSE;
  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_config_set(&stCfg, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);
  stMock.eMode = MOCK_ECHO_RAW;
  {
    char acRaw[1024];
    int iN =
        snprintf(acRaw, sizeof(acRaw),
                 "POST /v1/chunk HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer %s\r\n"
                 "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                 "b\r\n{\"chunk\":1}\r\n0\r\n\r\n",
                 (unsigned)u16Port, acTok);
    http_raw_sync(u16Port, acRaw, (size_t)iN, &stCli);
    ASSERT_EQ_INT(stCli.iHttpStatus, 200);
    ASSERT_TRUE(NULL != strstr(stMock.acLastReq, "{\"chunk\":1}"));

    /* Hex overflow in chunk size -> 400 */
    iN = snprintf(acRaw, sizeof(acRaw),
                  "POST /v1/chunk HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer %s\r\n"
                  "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                  "fffffffffffffffff\r\nabc\r\n0\r\n\r\n",
                  (unsigned)u16Port, acTok);
    http_raw_sync(u16Port, acRaw, (size_t)iN, &stCli);
    ASSERT_EQ_INT(stCli.iHttpStatus, 400);

    /* Unsupported Transfer-Encoding -> 501 */
    iN = snprintf(acRaw, sizeof(acRaw),
                  "POST /v1/chunk HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer %s\r\n"
                  "Transfer-Encoding: gzip\r\nConnection: close\r\n\r\n",
                  (unsigned)u16Port, acTok);
    http_raw_sync(u16Port, acRaw, (size_t)iN, &stCli);
    ASSERT_EQ_INT(stCli.iHttpStatus, 501);
  }

  /* P1-3 (HALF_OPEN abort recovery) + P2-1 (escaped EV_PROXY_CIRCUIT JSON) */
  stMock.eMode = MOCK_500;
  http_post_sync(u16Port, "/v1/trip", acTok, NULL, "{}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 502);
  {
    uint32 u32Replayed = 0u;
    dm_json_doc_t *pstEvDoc = NULL;
    ASSERT_EQ_INT(push_replay_since(1u, 0u, &u32Replayed), DM_OK);
    ASSERT_TRUE((u32Replayed >= 1u) && (stPushCap.u32Count >= 1u));
    pstEvDoc = dm_json_read(stPushCap.acLast, strlen(stPushCap.acLast), 4096u, NULL);
    ASSERT_TRUE(NULL != pstEvDoc);
    ASSERT_EQ_INT(strcmp(dm_json_str(dm_json_doc_root(pstEvDoc), "/name", ""), "u\"q\\s"), 0);
    dm_json_doc_free(pstEvDoc);
  }

  /* Wait for cb_cooldown_ms (1000ms) to expire so upstream enters HALF_OPEN */
  dm_sleep(1050u);
  stMock.eMode = MOCK_HOLD_ONCE;
  {
    abort_probe_cli_st stAb;
    struct sockaddr_in stAddr;
    char acReq[512];
    int iN =
        snprintf(acReq, sizeof(acReq),
                 "POST /v1/probe HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer %s\r\n"
                 "Content-Length: 2\r\nConnection: close\r\n\r\n{}",
                 (unsigned)u16Port, acTok);
    memset(&stAb, 0, sizeof(stAb));
    stAb.pcReq = (char *)dm_malloc_tag((size_t)iN, DM_MEM_TAG_SCENARIO);
    ASSERT_TRUE(NULL != stAb.pcReq);
    memcpy(stAb.pcReq, acReq, (size_t)iN);
    stAb.uReqLen = (size_t)iN;
    ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &stAb.stTcp), 0);
    ASSERT_EQ_INT(dm_timer_init(dm_default_loop(), &stAb.stCloseTimer), 0);
    stAb.iOpen = 2;
    dm_handle_set_data((dm_handle_st *)&stAb.stTcp, &stAb);
    dm_handle_set_data((dm_handle_st *)&stAb.stCloseTimer, &stAb);
    dm_req_set_data((dm_req_st *)&stAb.stConn, &stAb);
    ASSERT_EQ_INT(dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr), 0);
    ASSERT_EQ_INT(
        dm_tcp_connect(&stAb.stConn, &stAb.stTcp, (const struct sockaddr *)&stAddr, ab_on_connect),
        0);
    while (stAb.iOpen > 0)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    pump_loop_ms(16);
  }

  /* Upstream MUST NOT be permanently wedged in HALF_OPEN! Next request recovers it to CLOSED */
  http_post_sync(u16Port, "/v1/recover", acTok, NULL, "{}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);

  /* P1-3 (M4 Vault secret persists across proxy restart) */
  bf_api_proxy_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  dm_db_close();
  pump_loop_ms(16);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);
  {
    uint16 u16Port2 = bf_proxy_listen_port_get();
    char acTok2[BF_PROXY_TOKEN_CAP];
    ASSERT_TRUE(u16Port2 > 0u);
    ASSERT_EQ_INT(bf_proxy_token_get(acTok2, sizeof(acTok2)), DM_OK);
    stMock.eMode = MOCK_ECHO_RAW;
    http_post_sync(u16Port2, "/v1/vault-check", acTok2, NULL, "{\"v\":1}", &stCli);
    ASSERT_EQ_INT(stCli.iHttpStatus, 200);
    ASSERT_TRUE(NULL != strstr(stMock.acLastReq, "Authorization: Bearer vault_key_r1_ok"));
  }

  mock_server_stop(&stMock);
  bf_api_proxy_fini();
  bf_svc_sec_fini();
  bf_test_vault_fini();
  dm_db_close();
  pump_loop_ms(16);
}

static void test_p3_wave1_outbound_proxy_persist(void)
{
  char acDir[512];
  char acDb[560];
  bf_proxy_outbound_cfg_st stSet;
  bf_proxy_outbound_cfg_st stGet;
  char acBuilt[512];

  make_temp_dir("p3_out_prx", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stSet, 0, sizeof(stSet));
  (void)snprintf(stSet.acUrl, sizeof(stSet.acUrl), "http://127.0.0.1:7890");
  (void)snprintf(stSet.acUser, sizeof(stSet.acUser), "alice");
  (void)snprintf(stSet.acNoProxy, sizeof(stSet.acNoProxy), "localhost,127.0.0.1");
  ASSERT_EQ_INT(bf_proxy_outbound_set(&stSet, NULL, NULL), DM_OK);
  pump_loop_ms(60);

  bf_api_proxy_fini();
  dm_db_close();
  pump_loop_ms(16);

  /* Restart and verify persistence in proxy_config */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stGet, 0, sizeof(stGet));
  ASSERT_EQ_INT(bf_proxy_outbound_get(&stGet), DM_OK);
  ASSERT_TRUE(DM_TRUE == stGet.bConfigured);
  ASSERT_TRUE(0 == strcmp(stGet.acUrl, "http://127.0.0.1:7890"));
  ASSERT_TRUE(0 == strcmp(stGet.acUser, "alice"));
  ASSERT_TRUE(0 == strcmp(stGet.acNoProxy, "localhost,127.0.0.1"));
  ASSERT_EQ_INT(bf_proxy_outbound_build_url(acBuilt, sizeof(acBuilt)), DM_OK);
  ASSERT_TRUE(0 == strcmp(acBuilt, "http://alice@127.0.0.1:7890"));

  bf_api_proxy_fini();
  dm_db_close();
  pump_loop_ms(16);
  (void)dm_fs_rm_rf(acDir);
}

typedef struct probe_rpc_wait
{
  bool_t bDone;
  int iRc;
  char acResp[1024];
} probe_rpc_wait_st;

static void on_probe_rpc_done(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen,
                              dm_io void *pvUser)
{
  probe_rpc_wait_st *pstW = (probe_rpc_wait_st *)pvUser;
  size_t uCopy = (uLen < (sizeof(pstW->acResp) - 1u)) ? uLen : (sizeof(pstW->acResp) - 1u);
  pstW->iRc = iRc;
  memcpy(pstW->acResp, pcResp, uCopy);
  pstW->acResp[uCopy] = '\0';
  pstW->bDone = DM_TRUE;
}

/* ==================== BF-526 Tests: Async DNS + mbedTLS + SSE + Probe + 1A Migration
 * ==================== */

#ifdef BF_HAS_MBEDTLS

typedef struct tls_mock_srv tls_mock_srv_st;

typedef struct tls_mock_conn
{
  dm_tcp_st stTcp;
  tls_mock_srv_st *pstSrv;
  mbedtls_ssl_context stSsl;
  bool_t bSslInit;
  bool_t bHsDone;
  bool_t bClosing;
  uint8 au8EncRx[16384];
  size_t uEncOff;
  size_t uEncLen;
  char acReq[4096];
  size_t uReqLen;
  bool_t bResponded;
} tls_mock_conn_st;

struct tls_mock_srv
{
  dm_tcp_st stListen;
  uint16 u16Port;
  mbedtls_entropy_context stEnt;
  mbedtls_ctr_drbg_context stDrbg;
  mbedtls_x509_crt stCert;
  mbedtls_pk_context stKey;
  mbedtls_ssl_config stConf;
  char acLastSni[128];
  int iRespMode; /* 0=200 json, 1=401 json, 2=20 SSE frames */
  uint32 u32ConnCount;
};

typedef struct tls_mock_wr
{
  dm_write_st stReq;
  uint8 au8Data[];
} tls_mock_wr_st;

static int tls_mock__sni_cb(void *pvParam, mbedtls_ssl_context *pstSsl,
                            const unsigned char *pu8Name, size_t uLen)
{
  tls_mock_srv_st *pstSrv = (tls_mock_srv_st *)pvParam;
  size_t uCopy =
      (uLen < (sizeof(pstSrv->acLastSni) - 1u)) ? uLen : (sizeof(pstSrv->acLastSni) - 1u);
  (void)pstSsl;
  memcpy(pstSrv->acLastSni, pu8Name, uCopy);
  pstSrv->acLastSni[uCopy] = '\0';
  return 0;
}

static void tls_mock__on_wr(dm_io dm_write_st *pstReq, dm_in int iStatus)
{
  tls_mock_wr_st *pstW = (tls_mock_wr_st *)dm_req_get_data((dm_req_st *)pstReq);
  (void)iStatus;
  if (NULL != pstW)
  {
    dm_free_tag(pstW);
  }
}

static int tls_mock__bio_send(void *pvCtx, const unsigned char *pu8Buf, size_t uLen)
{
  tls_mock_conn_st *pstC = (tls_mock_conn_st *)pvCtx;
  tls_mock_wr_st *pstW = NULL;
  dm_buf_st stB;

  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing))
  {
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  }
  pstW = (tls_mock_wr_st *)dm_malloc_tag(sizeof(*pstW) + uLen, DM_MEM_TAG_SCENARIO);
  if (NULL == pstW)
  {
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  }
  memcpy(pstW->au8Data, pu8Buf, uLen);
  dm_req_set_data((dm_req_st *)&pstW->stReq, pstW);
  stB = dm_buf_init((char *)pstW->au8Data, (unsigned int)uLen);
  if (0 != dm_write(&pstW->stReq, (dm_stream_st *)&pstC->stTcp, &stB, 1u, tls_mock__on_wr))
  {
    dm_free_tag(pstW);
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  }
  return (int)uLen;
}

static int tls_mock__bio_recv(void *pvCtx, unsigned char *pu8Buf, size_t uLen)
{
  tls_mock_conn_st *pstC = (tls_mock_conn_st *)pvCtx;
  size_t uAvail = pstC->uEncLen - pstC->uEncOff;
  size_t uTake = 0u;
  if (0u == uAvail)
  {
    return MBEDTLS_ERR_SSL_WANT_READ;
  }
  uTake = (uLen < uAvail) ? uLen : uAvail;
  memcpy(pu8Buf, pstC->au8EncRx + pstC->uEncOff, uTake);
  pstC->uEncOff += uTake;
  if (pstC->uEncOff == pstC->uEncLen)
  {
    pstC->uEncOff = 0u;
    pstC->uEncLen = 0u;
  }
  return (int)uTake;
}

static void tls_mock__on_conn_close(dm_io dm_handle_st *pstH)
{
  tls_mock_conn_st *pstC = (tls_mock_conn_st *)dm_handle_get_data(pstH);
  if (NULL == pstC)
  {
    return;
  }
  if (DM_TRUE == pstC->bSslInit)
  {
    mbedtls_ssl_free(&pstC->stSsl);
  }
  dm_free_tag(pstC);
}

static void tls_mock__close_conn(tls_mock_conn_st *pstC)
{
  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing))
  {
    return;
  }
  pstC->bClosing = DM_TRUE;
  (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
  dm_close((dm_handle_st *)&pstC->stTcp, tls_mock__on_conn_close);
}

static void tls_mock__send_plain(tls_mock_conn_st *pstC, const char *pcData, size_t uLen)
{
  size_t uOff = 0u;
  while ((uOff < uLen) && (DM_FALSE == pstC->bClosing))
  {
    int iWr = mbedtls_ssl_write(&pstC->stSsl, (const unsigned char *)(pcData + uOff), uLen - uOff);
    if (iWr > 0)
    {
      uOff += (size_t)iWr;
    }
    else
    {
      break;
    }
  }
}

static void tls_mock__on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  size_t uSz = (uSug > 8192u) ? 8192u : 4096u;
  (void)pstH;
  pstB->base = (char *)dm_malloc_tag(uSz, DM_MEM_TAG_SCENARIO);
  pstB->len = (NULL != pstB->base) ? uSz : 0u;
}

static void tls_mock__on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                              dm_in const dm_buf_st *pstB)
{
  tls_mock_conn_st *pstC = (tls_mock_conn_st *)dm_handle_get_data((dm_handle_st *)pstS);
  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing))
  {
    if (NULL != pstB->base)
      dm_free_tag(pstB->base);
    return;
  }
  if (nRead <= 0)
  {
    if (NULL != pstB->base)
      dm_free_tag(pstB->base);
    if (nRead < 0)
      tls_mock__close_conn(pstC);
    return;
  }
  {
    size_t uAvail = pstC->uEncLen - pstC->uEncOff;
    if ((pstC->uEncOff > 0u) && (uAvail > 0u))
    {
      memmove(pstC->au8EncRx, pstC->au8EncRx + pstC->uEncOff, uAvail);
    }
    pstC->uEncOff = 0u;
    pstC->uEncLen = uAvail;
    if ((pstC->uEncLen + (size_t)nRead) <= sizeof(pstC->au8EncRx))
    {
      memcpy(pstC->au8EncRx + pstC->uEncLen, pstB->base, (size_t)nRead);
      pstC->uEncLen += (size_t)nRead;
    }
  }
  dm_free_tag(pstB->base);

  if (DM_FALSE == pstC->bHsDone)
  {
    int iRc = mbedtls_ssl_handshake(&pstC->stSsl);
    if (0 == iRc)
    {
      pstC->bHsDone = DM_TRUE;
    }
    else if ((MBEDTLS_ERR_SSL_WANT_READ != iRc) && (MBEDTLS_ERR_SSL_WANT_WRITE != iRc))
    {
      tls_mock__close_conn(pstC);
      return;
    }
  }
  if (DM_TRUE == pstC->bHsDone)
  {
    unsigned char au8Plain[2048];
    int iRd = mbedtls_ssl_read(&pstC->stSsl, au8Plain, sizeof(au8Plain));
    if (iRd > 0)
    {
      size_t uCopy = ((pstC->uReqLen + (size_t)iRd) < sizeof(pstC->acReq))
                         ? (size_t)iRd
                         : (sizeof(pstC->acReq) - 1u - pstC->uReqLen);
      memcpy(pstC->acReq + pstC->uReqLen, au8Plain, uCopy);
      pstC->uReqLen += uCopy;
      pstC->acReq[pstC->uReqLen] = '\0';
      if ((DM_FALSE == pstC->bResponded) && (NULL != strstr(pstC->acReq, "\r\n\r\n")))
      {
        pstC->bResponded = DM_TRUE;
        if (0 == pstC->pstSrv->iRespMode)
        {
          static const char acR[] =
              "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
              "Content-Length: 19\r\nConnection: close\r\n\r\n{\"tls_ok\":true,  }";
          tls_mock__send_plain(pstC, acR, sizeof(acR) - 1u);
        }
        else if (1 == pstC->pstSrv->iRespMode)
        {
          static const char acR[] =
              "HTTP/1.1 401 Unauthorized\r\nContent-Type: application/json\r\n"
              "Content-Length: 21\r\nConnection: close\r\n\r\n{\"error\":\"bad_token\"}";
          tls_mock__send_plain(pstC, acR, sizeof(acR) - 1u);
        }
        else
        {
          static const char acH[] = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                                    "Connection: close\r\n\r\n";
          int iF = 0;
          tls_mock__send_plain(pstC, acH, sizeof(acH) - 1u);
          for (iF = 0; iF < 20; iF++)
          {
            char acEv[64];
            int iN = snprintf(acEv, sizeof(acEv), "data: {\"seq\":%d}\n\n", iF);
            tls_mock__send_plain(pstC, acEv, (size_t)iN);
          }
        }
        (void)mbedtls_ssl_close_notify(&pstC->stSsl);
        tls_mock__close_conn(pstC);
      }
    }
    else if ((iRd < 0) && (MBEDTLS_ERR_SSL_WANT_READ != iRd) && (MBEDTLS_ERR_SSL_WANT_WRITE != iRd))
    {
      tls_mock__close_conn(pstC);
    }
  }
}

static void tls_mock__on_accept(dm_io dm_stream_st *pstS, dm_in int iStatus)
{
  tls_mock_srv_st *pstSrv = (tls_mock_srv_st *)dm_handle_get_data((dm_handle_st *)pstS);
  tls_mock_conn_st *pstC = NULL;

  if (0 != iStatus)
  {
    return;
  }
  pstC = (tls_mock_conn_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE(NULL != pstC);
  pstC->pstSrv = pstSrv;
  pstSrv->u32ConnCount++;
  ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &pstC->stTcp), 0);
  dm_handle_set_data((dm_handle_st *)&pstC->stTcp, pstC);
  ASSERT_EQ_INT(dm_accept(pstS, (dm_stream_st *)&pstC->stTcp), 0);
  mbedtls_ssl_init(&pstC->stSsl);
  pstC->bSslInit = DM_TRUE;
  ASSERT_EQ_INT(mbedtls_ssl_setup(&pstC->stSsl, &pstSrv->stConf), 0);
  mbedtls_ssl_set_bio(&pstC->stSsl, pstC, tls_mock__bio_send, tls_mock__bio_recv, NULL);
  ASSERT_EQ_INT(dm_read_start((dm_stream_st *)&pstC->stTcp, tls_mock__on_alloc, tls_mock__on_read),
                0);
}

static void gen_test_ec_key(mbedtls_pk_context *pstKey, mbedtls_ctr_drbg_context *pstDrbg)
{
  mbedtls_pk_init(pstKey);
  ASSERT_EQ_INT(mbedtls_pk_setup(pstKey, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)), 0);
  ASSERT_EQ_INT(mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(*pstKey),
                                    mbedtls_ctr_drbg_random, pstDrbg),
                0);
}

static void gen_test_cert_pem(mbedtls_pk_context *pstSubjKey, mbedtls_pk_context *pstIssuerKey,
                              const char *pcSubject, const char *pcIssuer, bool_t bIsCa,
                              const char *pcSanDns, bool_t bAddIp127,
                              mbedtls_ctr_drbg_context *pstDrbg, unsigned char *pu8PemOut,
                              size_t uPemCap)
{
  mbedtls_x509write_cert stW;
  unsigned char au8Serial[4] = {0x01, 0x02, 0x03, (unsigned char)(bIsCa ? 0x01 : 0x02)};
  mbedtls_x509_san_list stSanDns;
  mbedtls_x509_san_list stSanIp;
  unsigned char au8Ip4[4] = {127u, 0u, 0u, 1u};

  mbedtls_x509write_crt_init(&stW);
  mbedtls_x509write_crt_set_version(&stW, MBEDTLS_X509_CRT_VERSION_3);
  mbedtls_x509write_crt_set_md_alg(&stW, MBEDTLS_MD_SHA256);
  mbedtls_x509write_crt_set_subject_key(&stW, pstSubjKey);
  mbedtls_x509write_crt_set_issuer_key(&stW, pstIssuerKey);
  ASSERT_EQ_INT(mbedtls_x509write_crt_set_subject_name(&stW, pcSubject), 0);
  ASSERT_EQ_INT(mbedtls_x509write_crt_set_issuer_name(&stW, pcIssuer), 0);
  ASSERT_EQ_INT(mbedtls_x509write_crt_set_serial_raw(&stW, au8Serial, sizeof(au8Serial)), 0);
  ASSERT_EQ_INT(mbedtls_x509write_crt_set_validity(&stW, "20200101000000", "20351231235959"), 0);
  ASSERT_EQ_INT(mbedtls_x509write_crt_set_basic_constraints(&stW, bIsCa ? 1 : 0, -1), 0);
  if (NULL != pcSanDns)
  {
    memset(&stSanDns, 0, sizeof(stSanDns));
    stSanDns.node.type = MBEDTLS_X509_SAN_DNS_NAME;
    stSanDns.node.san.unstructured_name.p = (unsigned char *)pcSanDns;
    stSanDns.node.san.unstructured_name.len = strlen(pcSanDns);
    if (DM_TRUE == bAddIp127)
    {
      memset(&stSanIp, 0, sizeof(stSanIp));
      stSanIp.node.type = MBEDTLS_X509_SAN_IP_ADDRESS;
      stSanIp.node.san.unstructured_name.p = au8Ip4;
      stSanIp.node.san.unstructured_name.len = 4u;
      stSanDns.next = &stSanIp;
    }
    ASSERT_EQ_INT(mbedtls_x509write_crt_set_subject_alternative_name(&stW, &stSanDns), 0);
  }
  ASSERT_EQ_INT(
      mbedtls_x509write_crt_pem(&stW, pu8PemOut, uPemCap, mbedtls_ctr_drbg_random, pstDrbg), 0);
  mbedtls_x509write_crt_free(&stW);
}

static void tls_mock_srv_start(tls_mock_srv_st *pstSrv, const unsigned char *pu8CertPem,
                               mbedtls_pk_context *pstKey)
{
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iLen = (int)sizeof(stBound);
  unsigned char au8KeyPem[2048];

  memset(pstSrv, 0, sizeof(*pstSrv));
  ASSERT_EQ_INT(psa_crypto_init(), PSA_SUCCESS);
  mbedtls_entropy_init(&pstSrv->stEnt);
  mbedtls_ctr_drbg_init(&pstSrv->stDrbg);
  ASSERT_EQ_INT(mbedtls_ctr_drbg_seed(&pstSrv->stDrbg, mbedtls_entropy_func, &pstSrv->stEnt,
                                      (const unsigned char *)"tls_mock", 8u),
                0);
  mbedtls_x509_crt_init(&pstSrv->stCert);
  mbedtls_pk_init(&pstSrv->stKey);
  mbedtls_ssl_config_init(&pstSrv->stConf);
  ASSERT_EQ_INT(
      mbedtls_x509_crt_parse(&pstSrv->stCert, pu8CertPem, strlen((const char *)pu8CertPem) + 1u),
      0);
  ASSERT_EQ_INT(mbedtls_pk_write_key_pem(pstKey, au8KeyPem, sizeof(au8KeyPem)), 0);
  ASSERT_EQ_INT(mbedtls_pk_parse_key(&pstSrv->stKey, au8KeyPem,
                                     strlen((const char *)au8KeyPem) + 1u, NULL, 0u,
                                     mbedtls_ctr_drbg_random, &pstSrv->stDrbg),
                0);
  ASSERT_EQ_INT(mbedtls_ssl_config_defaults(&pstSrv->stConf, MBEDTLS_SSL_IS_SERVER,
                                            MBEDTLS_SSL_TRANSPORT_STREAM,
                                            MBEDTLS_SSL_PRESET_DEFAULT),
                0);
  mbedtls_ssl_conf_rng(&pstSrv->stConf, mbedtls_ctr_drbg_random, &pstSrv->stDrbg);
  mbedtls_ssl_conf_sni(&pstSrv->stConf, tls_mock__sni_cb, pstSrv);
  ASSERT_EQ_INT(mbedtls_ssl_conf_own_cert(&pstSrv->stConf, &pstSrv->stCert, &pstSrv->stKey), 0);

  ASSERT_EQ_INT(dm_tcp_init(dm_default_loop(), &pstSrv->stListen), 0);
  dm_handle_set_data((dm_handle_st *)&pstSrv->stListen, pstSrv);
  ASSERT_EQ_INT(dm_ip4_addr("127.0.0.1", 0, &stAddr), 0);
  ASSERT_EQ_INT(dm_tcp_bind(&pstSrv->stListen, (const struct sockaddr *)&stAddr, 0u), 0);
  ASSERT_EQ_INT(dm_tcp_getsockname(&pstSrv->stListen, (struct sockaddr *)&stBound, &iLen), 0);
  pstSrv->u16Port =
      (uint16)dm_frame_rd16((const uint8 *)&((struct sockaddr_in *)&stBound)->sin_port);
  ASSERT_EQ_INT(dm_listen((dm_stream_st *)&pstSrv->stListen, 8, tls_mock__on_accept), 0);
}

static void tls_mock_srv_stop(tls_mock_srv_st *pstSrv)
{
  dm_close((dm_handle_st *)&pstSrv->stListen, NULL);
  pump_loop_ms(32);
  mbedtls_ssl_config_free(&pstSrv->stConf);
  mbedtls_pk_free(&pstSrv->stKey);
  mbedtls_x509_crt_free(&pstSrv->stCert);
  mbedtls_ctr_drbg_free(&pstSrv->stDrbg);
  mbedtls_entropy_free(&pstSrv->stEnt);
}

static void test_bf526_dns_tls_sse_probe_and_migration(void)
{
  char acDir[512];
  char acDb[560];
  char acCaFile[600];
  char acTok[BF_PROXY_TOKEN_CAP];
  char acJson[512];
  bf_proxy_config_st stCfg;
  test_obs_st stObs;
  mock_server_st stPlainSrv;
  tls_mock_srv_st stTlsGood;
  tls_mock_srv_st stTlsWrong;
  test_http_cli_st stCli;
  uint16 u16Port = 0u;
  int64 i64UpID = 0;
  mbedtls_entropy_context stEnt;
  mbedtls_ctr_drbg_context stDrbg;
  mbedtls_pk_context stCaKey;
  mbedtls_pk_context stGoodKey;
  mbedtls_pk_context stWrongKey;
  unsigned char au8CaPem[4096];
  unsigned char au8GoodPem[4096];
  unsigned char au8WrongPem[4096];

  make_temp_dir("bf526", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf526.db", acDir);
  (void)snprintf(acCaFile, sizeof(acCaFile), "%s/test_ca.pem", acDir);

  /* Generate ephemeral CA + valid localhost/127.0.0.1 cert + wrong-host cert */
  ASSERT_EQ_INT(psa_crypto_init(), PSA_SUCCESS);
  mbedtls_entropy_init(&stEnt);
  mbedtls_ctr_drbg_init(&stDrbg);
  ASSERT_EQ_INT(mbedtls_ctr_drbg_seed(&stDrbg, mbedtls_entropy_func, &stEnt,
                                      (const unsigned char *)"bf526_gen", 9u),
                0);
  gen_test_ec_key(&stCaKey, &stDrbg);
  gen_test_ec_key(&stGoodKey, &stDrbg);
  gen_test_ec_key(&stWrongKey, &stDrbg);
  gen_test_cert_pem(&stCaKey, &stCaKey, "CN=BotFlow Test CA", "CN=BotFlow Test CA", DM_TRUE, NULL,
                    DM_FALSE, &stDrbg, au8CaPem, sizeof(au8CaPem));
  gen_test_cert_pem(&stGoodKey, &stCaKey, "CN=localhost", "CN=BotFlow Test CA", DM_FALSE,
                    "localhost", DM_TRUE, &stDrbg, au8GoodPem, sizeof(au8GoodPem));
  gen_test_cert_pem(&stWrongKey, &stCaKey, "CN=wrong.example.test", "CN=BotFlow Test CA", DM_FALSE,
                    "wrong.example.test", DM_FALSE, &stDrbg, au8WrongPem, sizeof(au8WrongPem));
  ASSERT_EQ_INT(
      dm_fs_write_atomic(acCaFile, (const char *)au8CaPem, strlen((const char *)au8CaPem), 0600),
      DM_OK);
  ASSERT_EQ_INT(dm_os_setenv("BOTFLOW_PROXY_CA_FILE", acCaFile), 0);

  tls_mock_srv_start(&stTlsGood, au8GoodPem, &stGoodKey);
  tls_mock_srv_start(&stTlsWrong, au8WrongPem, &stWrongKey);
  mock_server_start(&stPlainSrv, MOCK_OK_JSON);

  memset(&stObs, 0, sizeof(stObs));
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.bEnabled = DM_TRUE;
  stCfg.u16ListenPort = 0u;
  stCfg.u32DefaultCbFails = 5u;
  stCfg.u32DefaultCbCooldownMs = 1000u;
  stCfg.bFailoverOn429 = DM_TRUE;
  stCfg.bFailoverOn5xx = DM_TRUE;
  stCfg.u32MaxFailoverHops = 0u;
  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_config_set(&stCfg, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);
  u16Port = bf_proxy_listen_port_get();
  ASSERT_EQ_INT(bf_proxy_token_get(acTok, sizeof(acTok)), DM_OK);

  /* TC-L1-16: async DNS http://localhost:<port> + cache hit + nonexistent.invalid -> 502 */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"claude\",\"name\":\"dns_ok\",\"base_url\":\"http://localhost:%u\"}",
                 (unsigned)stPlainSrv.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64UpID, &stObs), DM_OK);
  http_post_sync(u16Port, "/v1/dns1", acTok, "claude", "{}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  http_post_sync(u16Port, "/v1/dns2", acTok, "claude", "{}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_upstream_delete(i64UpID, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);

  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE,
                                       "{\"vendor\":\"claude\",\"name\":\"dns_bad\","
                                       "\"base_url\":\"http://nonexistent.invalid\"}",
                                       &i64UpID, &stObs),
                DM_OK);
  http_post_sync(u16Port, "/v1/bad", acTok, "claude", "{}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 502);
  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_upstream_delete(i64UpID, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);

  /* TC-L1-17 (1): Valid TLS + SNI "localhost" -> 200 */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"claude\",\"name\":\"tls_ok\",\"base_url\":\"https://localhost:%u\","
                 "\"api_key\":\"sk-tls-secret\"}",
                 (unsigned)stTlsGood.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64UpID, &stObs), DM_OK);
  http_post_sync(u16Port, "/v1/tls", acTok, "claude", "{}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(strcmp(stTlsGood.acLastSni, "localhost"), 0);

  /* TC-L1-18: Real HTTPS SSE 20 frames streaming */
  stTlsGood.iRespMode = 2;
  http_post_sync(u16Port, "/v1/sse", acTok, "claude", "{}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_TRUE(NULL != strstr(stCli.acResp, "\"seq\":0"));
  ASSERT_TRUE(NULL != strstr(stCli.acResp, "\"seq\":19"));
  stTlsGood.iRespMode = 0;
  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_upstream_delete(i64UpID, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);

  /* TC-L1-17 (2): Wrong hostname cert strictly rejected -> 502 */
  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"vendor\":\"claude\",\"name\":\"tls_wrong\",\"base_url\":\"https://localhost:%u\"}",
      (unsigned)stTlsWrong.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64UpID, &stObs), DM_OK);
  http_post_sync(u16Port, "/v1/wrong", acTok, "claude", "{}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 502);
  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_upstream_delete(i64UpID, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);

  /* TC-L1-17 (3): Public domain with allow_self_signed=true MUST be hard rejected */
  ASSERT_EQ_INT(
      upsert_upstream_helper(
          DM_FRAME_F_SENSITIVE,
          "{\"vendor\":\"claude\",\"name\":\"pub_ss\",\"base_url\":\"https://api.example.com\","
          "\"allow_self_signed\":true}",
          NULL, NULL),
      BF_PROXY_E_FORBIDDEN_HOST);

  /* TC-L1-17 (4): LAN/loopback with allow_self_signed=true succeeds even on mismatched/self-signed
   * cert */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"claude\",\"name\":\"lan_ss\",\"base_url\":\"https://127.0.0.1:%u\","
                 "\"allow_self_signed\":true}",
                 (unsigned)stTlsWrong.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64UpID, &stObs), DM_OK);
  http_post_sync(u16Port, "/v1/lanss", acTok, "claude", "{}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_upstream_delete(i64UpID, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);

  /* TC-L1-19: proxy.upstream.test (6919) via bf_proxy_rpc_dispatch_async */
  {
    probe_rpc_wait_st stW;

    /* Reachable HTTPS 200 */
    memset(&stW, 0, sizeof(stW));
    (void)snprintf(acJson, sizeof(acJson),
                   "{\"base_url\":\"https://localhost:%u\",\"vendor\":\"claude\"}",
                   (unsigned)stTlsGood.u16Port);
    ASSERT_EQ_INT(bf_proxy_rpc_dispatch_async(0u, 0u, BF_RPC_PROXY_UPSTREAM_TEST, acJson,
                                              strlen(acJson), on_probe_rpc_done, &stW, NULL),
                  DM_OK);
    while (DM_FALSE == stW.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_EQ_INT(stW.iRc, DM_OK);
    ASSERT_TRUE(NULL != strstr(stW.acResp, "\"reachable\":true"));
    ASSERT_TRUE(NULL != strstr(stW.acResp, "\"http_status\":200"));
    ASSERT_TRUE(NULL != strstr(stW.acResp, "\"tls_version\":\"TLSv1."));

    /* GAP-B7: Reachable HTTPS 401 -> ok=false, reachable=false, auth_ok=false, error=auth_failed */
    stTlsGood.iRespMode = 1;
    memset(&stW, 0, sizeof(stW));
    ASSERT_EQ_INT(bf_proxy_rpc_dispatch_async(0u, 0u, BF_RPC_PROXY_UPSTREAM_TEST, acJson,
                                              strlen(acJson), on_probe_rpc_done, &stW, NULL),
                  DM_OK);
    while (DM_FALSE == stW.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_TRUE(NULL != strstr(stW.acResp, "\"ok\":false"));
    ASSERT_TRUE(NULL != strstr(stW.acResp, "\"reachable\":false"));
    ASSERT_TRUE(NULL != strstr(stW.acResp, "\"auth_ok\":false"));
    ASSERT_TRUE(NULL != strstr(stW.acResp, "\"http_status\":401"));
    ASSERT_TRUE(NULL != strstr(stW.acResp, "\"error\":\"auth_failed\""));
    stTlsGood.iRespMode = 0;

    /* Unreachable bad domain -> reachable=false (never faked!) */
    memset(&stW, 0, sizeof(stW));
    (void)snprintf(acJson, sizeof(acJson), "{\"base_url\":\"https://nonexistent.invalid\"}");
    ASSERT_EQ_INT(bf_proxy_rpc_dispatch_async(0u, 0u, BF_RPC_PROXY_UPSTREAM_TEST, acJson,
                                              strlen(acJson), on_probe_rpc_done, &stW, NULL),
                  DM_OK);
    while (DM_FALSE == stW.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    ASSERT_TRUE(NULL != strstr(stW.acResp, "\"reachable\":false"));
    ASSERT_TRUE(NULL != strstr(stW.acResp, "\"http_status\":0"));

    /* 6913 delegation via bf_proxy_rpc_dispatch_async */
    memset(&stW, 0, sizeof(stW));
    ASSERT_EQ_INT(bf_proxy_rpc_dispatch_async(0u, 0u, BF_RPC_PROXY_STATUS, "{}", 2u,
                                              on_probe_rpc_done, &stW, NULL),
                  DM_OK);
    ASSERT_TRUE(DM_TRUE == stW.bDone);
    ASSERT_TRUE(NULL != strstr(stW.acResp, "\"enabled\":true"));
  }

  bf_api_proxy_fini();
  dm_db_close();
  tls_mock_srv_stop(&stTlsGood);
  tls_mock_srv_stop(&stTlsWrong);
  mock_server_stop(&stPlainSrv);
  mbedtls_pk_free(&stCaKey);
  mbedtls_pk_free(&stGoodKey);
  mbedtls_pk_free(&stWrongKey);
  mbedtls_ctr_drbg_free(&stDrbg);
  mbedtls_entropy_free(&stEnt);
  (void)dm_os_unsetenv("BOTFLOW_PROXY_CA_FILE");

  /* TC-L1-20: Legacy acct_provider 1A one-time silent migration + restart idempotency */
  {
    char acMigDb[600];
    bf_proxy_upstream_st astUps[16];
    uint32 u32Cnt = 0u;
    uint32 u32I = 0u;
    bool_t bFoundR1 = DM_FALSE;

    (void)snprintf(acMigDb, sizeof(acMigDb), "%s/bf526_mig.db", acDir);
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(dm_db_open(acMigDb), DM_OK);
    ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
    ASSERT_EQ_INT(
        dm_db_exec(dm_db_init_handle(),
                   "INSERT INTO acct_provider(vendor,name,auth_kind,base_url,default_model,"
                   "secret_ref,extra_json,is_active,updated_ms) VALUES"
                   "('codex','OldRelay','api_key','https://relay.example.com/"
                   "v1','','vault_old1','{}',1,100),"
                   "('claude','EmptyShell','oauth','','','vault_empty','{}',1,100),"
                   "('codex','DupRelay','api_key','https://dup.example.com/"
                   "v1','','vault_dup','{}',1,100);"),
        DM_OK);
    /* Pre-create proxy tables and insert existing dup URL before first load */
    ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
    dm_set_init_phase(DM_FALSE);
    bf_api_proxy_fini();
    dm_db_close();

    /* Reset migration flag and pre-seed existing dup upstream to verify skip-dup + skip-empty */
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(dm_db_open(acMigDb), DM_OK);
    ASSERT_EQ_INT(
        dm_db_exec(dm_db_init_handle(),
                   "DELETE FROM proxy_upstream;"
                   "INSERT INTO proxy_upstream(vendor,name,base_url,auth_mode,secret_ref,"
                   "priority,weight,cb_fails,cb_cooldown_ms,model_map_json,bridge_mode,enabled,"
                   "allow_self_signed,updated_ms) VALUES('codex','ExistingDup',"
                   "'https://dup.example.com/v1','bearer','vault_existing',100,100,3,30000,'{}',"
                   "'none',1,0,100);"
                   "UPDATE proxy_config SET legacy_provider_migrated=0 WHERE id=1;"),
        DM_OK);
    ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
    dm_set_init_phase(DM_FALSE);

    ASSERT_EQ_INT(bf_proxy_upstream_list(astUps, 16u, &u32Cnt), DM_OK);
    ASSERT_EQ_INT(u32Cnt,
                  2u); /* ExistingDup + migrated OldRelay (EmptyShell & DupRelay skipped!) */
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (0 == strcmp(astUps[u32I].acBaseUrl, "https://relay.example.com/v1"))
      {
        bFoundR1 = DM_TRUE;
        ASSERT_TRUE(DM_FALSE == astUps[u32I].bEnabled); /* migrated as disabled */
        ASSERT_TRUE(0 == strcmp(astUps[u32I].acSecretRef, "vault_old1"));
        ASSERT_TRUE(NULL != strstr(astUps[u32I].acName, "OldRelay"));
      }
    }
    ASSERT_TRUE(DM_TRUE == bFoundR1);

    /* Restart second time -> idempotent, still exactly 2 entries */
    bf_api_proxy_fini();
    bf_svc_usage_fini();
    dm_db_close();

    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(dm_db_open(acMigDb), DM_OK);
    ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
    dm_set_init_phase(DM_FALSE);
    ASSERT_EQ_INT(bf_proxy_upstream_list(astUps, 16u, &u32Cnt), DM_OK);
    ASSERT_EQ_INT(u32Cnt, 2u);

    bf_api_proxy_fini();
    dm_db_close();
  }

  pump_loop_ms(32);
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-BF526 dns + mbedtls_sni_ca_ss + https_sse + probe_6919 + legacy_migration\n");
}
#endif /* BF_HAS_MBEDTLS */

/* ==================== QA-W2-06: opencode explicit match priority + generic fallback
 * ==================== */

static void test_qa_w2_06_opencode_relay_explicit_and_fallback(void)
{
  char acDir[512];
  char acDb[560];
  char acBase[256];
  char acTok[BF_PROXY_TOKEN_CAP];
  char acJson[1024];
  bf_proxy_config_st stCfg;
  test_obs_st stObs;
  mock_server_st stSrvOpenai;
  mock_server_st stSrvAnth;
  mock_server_st stSrvOpenCode;
  mock_server_st stSrvGemini;
  test_http_cli_st stCli;
  uint16 u16Port = 0u;
  int64 i64Gem = 0;
  int64 i64Oai = 0;
  int64 i64Anth = 0;
  int64 i64Oc = 0;

  memset(&stObs, 0, sizeof(stObs));
  make_temp_dir("qa_w2_06", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/proxy_opencode.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.bEnabled = DM_TRUE;
  stCfg.u16ListenPort = 0u;
  stCfg.u32DefaultCbFails = 2u;
  stCfg.u32DefaultCbCooldownMs = 60000u;
  stObs.iDbPending++;
  ASSERT_EQ_INT(bf_proxy_config_set(&stCfg, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);
  ASSERT_EQ_INT(stObs.iLastDbRc, DM_OK);

  u16Port = bf_proxy_listen_port_get();
  ASSERT_TRUE(u16Port > 0u);

  mock_server_start(&stSrvGemini, MOCK_OK_JSON);
  mock_server_start(&stSrvOpenai, MOCK_OK_JSON);
  mock_server_start(&stSrvAnth, MOCK_OK_JSON);
  mock_server_start(&stSrvOpenCode, MOCK_OK_JSON);

  /* 1. 仅配置无关厂商 gemini -> opencode 不应误命中 */
  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"vendor\":\"gemini\",\"name\":\"gem_only\",\"base_url\":\"http://127.0.0.1:%u\","
      "\"priority\":10,\"enabled\":true,\"api_key\":\"k_gem\"}",
      (unsigned)stSrvGemini.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64Gem, &stObs), DM_OK);
  ASSERT_EQ_INT(
      bf_proxy_resolve_api_relay("opencode", acBase, sizeof(acBase), acTok, sizeof(acTok), NULL),
      DM_FALSE);

  /* 2. 配置通用 openai 上游 -> opencode 回退命中并成功路由 */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"openai\",\"name\":\"oai_gen\",\"base_url\":\"http://127.0.0.1:%u\","
                 "\"priority\":10,\"enabled\":true,\"api_key\":\"k_oai\"}",
                 (unsigned)stSrvOpenai.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64Oai, &stObs), DM_OK);
  ASSERT_EQ_INT(
      bf_proxy_resolve_api_relay("opencode", acBase, sizeof(acBase), acTok, sizeof(acTok), NULL),
      DM_TRUE);
  ASSERT_TRUE(NULL != strstr(acBase, "http://127.0.0.1:"));
  ASSERT_TRUE(0 == strncmp(acTok, "bfprx_", 6u));
  http_post_sync(u16Port, "/v1/chat/completions", acTok, "X-BF-Proxy-Vendor: opencode\r\n",
                 "{\"ping\":1}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(stSrvOpenai.u32ReqCount, 1u);

  /* 3. 同时配置显式 opencode（priority=50 数值更低）-> 显式 opencode 优先命中，压过 openai */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"opencode\",\"name\":\"oc_explicit\","
                 "\"base_url\":\"http://127.0.0.1:%u\",\"priority\":50,\"enabled\":true,"
                 "\"api_key\":\"k_oc\"}",
                 (unsigned)stSrvOpenCode.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64Oc, &stObs), DM_OK);
  ASSERT_EQ_INT(
      bf_proxy_resolve_api_relay("opencode", acBase, sizeof(acBase), acTok, sizeof(acTok), NULL),
      DM_TRUE);
  http_post_sync(u16Port, "/v1/chat/completions", acTok, "X-BF-Proxy-Vendor: opencode\r\n",
                 "{\"ping\":2}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(stSrvOpenCode.u32ReqCount, 1u);
  ASSERT_EQ_INT(stSrvOpenai.u32ReqCount, 1u);

  /* 4. 禁用显式 opencode 与 openai、启用 anthropic -> opencode 自动回退命中 anthropic */
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"opencode\",\"name\":\"oc_explicit\","
                 "\"base_url\":\"http://127.0.0.1:%u\",\"priority\":50,\"enabled\":false,"
                 "\"api_key\":\"k_oc\"}",
                 (unsigned)stSrvOpenCode.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64Oc, &stObs), DM_OK);
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"openai\",\"name\":\"oai_gen\",\"base_url\":\"http://127.0.0.1:%u\","
                 "\"priority\":10,\"enabled\":false,\"api_key\":\"k_oai\"}",
                 (unsigned)stSrvOpenai.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64Oai, &stObs), DM_OK);
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"anthropic\",\"name\":\"anth_gen\","
                 "\"base_url\":\"http://127.0.0.1:%u\",\"priority\":20,\"enabled\":true,"
                 "\"api_key\":\"k_anth\"}",
                 (unsigned)stSrvAnth.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64Anth, &stObs), DM_OK);
  ASSERT_EQ_INT(
      bf_proxy_resolve_api_relay("opencode", acBase, sizeof(acBase), acTok, sizeof(acTok), NULL),
      DM_TRUE);
  http_post_sync(u16Port, "/v1/messages", acTok, "X-BF-Proxy-Vendor: opencode\r\n", "{\"ping\":3}",
                 &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(stSrvAnth.u32ReqCount, 1u);
  ASSERT_EQ_INT(stSrvOpenCode.u32ReqCount, 1u);

  mock_server_stop(&stSrvGemini);
  mock_server_stop(&stSrvOpenai);
  mock_server_stop(&stSrvAnth);
  mock_server_stop(&stSrvOpenCode);
  bf_api_proxy_fini();
  dm_db_close();
  pump_loop_ms(32);
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] QA-W2-06 opencode explicit priority + openai/anthropic fallback\n");
}

/* ==================== AUDIT-W2-P0-01 / P0-02: TLS UAF & Sync Dial Regression ====================
 */

static void test_audit_w2_p0_tls_uaf_and_sync_dial_regressions(void)
{
  char acDir[512];
  char acDb[560];
  char acTok[BF_PROXY_TOKEN_CAP];
  char acJson[512];
  bf_proxy_config_st stCfg;
  test_obs_st stObs;
  probe_rpc_wait_st stW;
  mock_server_st stSrvOk;
  test_http_cli_st stCli;
  uint16 u16Port = 0u;
  int64 i64BadId = 0;
  int64 i64OkId = 0;
  uint64 u64T0 = 0u;
  uint64 u64ElapsedMs = 0u;

  memset(&stObs, 0, sizeof(stObs));
  make_temp_dir("audit_w2_p0", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/proxy_audit_p0.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.bEnabled = DM_TRUE;
  stCfg.u16ListenPort = 0u;
  stCfg.u32DefaultCbFails = 5u;
  stCfg.u32DefaultCbCooldownMs = 30000u;
  stCfg.u32MaxFailoverHops = 2u;
  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_config_set(&stCfg, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);
  u16Port = bf_proxy_listen_port_get();
  ASSERT_TRUE(u16Port > 0u);
  ASSERT_EQ_INT(bf_proxy_token_get(acTok, sizeof(acTok)), DM_OK);

  /* 1. AUDIT-W2-P0-01: invalid DNS host https://bad..host -> fast fail, 0 bad-free */
  memset(&stW, 0, sizeof(stW));
  u64T0 = dm_hrtime();
  (void)snprintf(acJson, sizeof(acJson), "{\"base_url\":\"https://bad..host\"}");
  ASSERT_EQ_INT(bf_proxy_rpc_dispatch_async(0u, 0u, BF_RPC_PROXY_UPSTREAM_TEST, acJson,
                                            strlen(acJson), on_probe_rpc_done, &stW, NULL),
                DM_OK);
  while (DM_FALSE == stW.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  u64ElapsedMs = (dm_hrtime() - u64T0) / 1000000ULL;
  pump_loop_ms(32);
  ASSERT_EQ_INT(stW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stW.acResp, "\"reachable\":false"));
  ASSERT_TRUE(NULL != strstr(stW.acResp, "\"http_status\":0"));
  ASSERT_TRUE(u64ElapsedMs < 1000ULL);
  ASSERT_EQ_INT(dm_mem_bad_free_count(), 0);

  /* 2. AUDIT-W2-P0-02: sync dm_tcp_connect fail http://255.255.255.255:80 -> fast fail (<1s) */
  memset(&stW, 0, sizeof(stW));
  u64T0 = dm_hrtime();
  (void)snprintf(acJson, sizeof(acJson), "{\"base_url\":\"http://255.255.255.255:80\"}");
  ASSERT_EQ_INT(bf_proxy_rpc_dispatch_async(0u, 0u, BF_RPC_PROXY_UPSTREAM_TEST, acJson,
                                            strlen(acJson), on_probe_rpc_done, &stW, NULL),
                DM_OK);
  while (DM_FALSE == stW.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  u64ElapsedMs = (dm_hrtime() - u64T0) / 1000000ULL;
  pump_loop_ms(32);
  ASSERT_EQ_INT(stW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stW.acResp, "\"reachable\":false"));
  ASSERT_TRUE(NULL != strstr(stW.acResp, "\"http_status\":0"));
  ASSERT_TRUE(u64ElapsedMs < 1000ULL);
  ASSERT_EQ_INT(dm_mem_bad_free_count(), 0);

  /* 3. AUDIT-W2-P0-01/02 (HTTP proxy path): fast 502 alone + fast failover to healthy upstream */
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE,
                                       "{\"vendor\":\"claude\",\"name\":\"dns_fail_host\","
                                       "\"base_url\":\"https://bad..host\","
                                       "\"priority\":10,\"enabled\":true}",
                                       &i64BadId, &stObs),
                DM_OK);
  u64T0 = dm_hrtime();
  http_post_sync(u16Port, "/v1/syncfail", acTok, "claude", "{}", &stCli);
  u64ElapsedMs = (dm_hrtime() - u64T0) / 1000000ULL;
  pump_loop_ms(32);
  ASSERT_EQ_INT(stCli.iHttpStatus, 502);
  ASSERT_TRUE(u64ElapsedMs < 1000ULL);
  ASSERT_EQ_INT(dm_mem_bad_free_count(), 0);

  mock_server_start(&stSrvOk, MOCK_OK_JSON);
  (void)snprintf(
      acJson, sizeof(acJson),
      "{\"vendor\":\"claude\",\"name\":\"backup_ok\",\"base_url\":\"http://127.0.0.1:%u\","
      "\"priority\":20,\"enabled\":true}",
      (unsigned)stSrvOk.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64OkId, &stObs), DM_OK);
  u64T0 = dm_hrtime();
  http_post_sync(u16Port, "/v1/failover", acTok, "claude", "{}", &stCli);
  u64ElapsedMs = (dm_hrtime() - u64T0) / 1000000ULL;
  pump_loop_ms(32);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(stSrvOk.u32ReqCount, 1u);
  ASSERT_TRUE(u64ElapsedMs < 1000ULL);
  ASSERT_EQ_INT(dm_mem_bad_free_count(), 0);

  mock_server_stop(&stSrvOk);
  bf_api_proxy_fini();
  dm_db_close();
  pump_loop_ms(32);
  (void)dm_fs_rm_rf(acDir);
  printf(
      "[PASS] AUDIT-W2-P0-01/02 bad..host & 255.255.255.255 fast-fail + failover (bad_free=0)\n");
}

/* ==================== BF-920 GAP-BE-01: Real M6 Budget Gate (pfIsBudgetBlocked=NULL)
 * ==================== */

static void bf920_set_budget_sync(const char *pcScopeType, int64 i64ScopeID, double dWarnUsd,
                                  double dBlockUsd, bool_t bEnabled, test_obs_st *pstObs)
{
  bf_usage_budget_cfg_st stBud;

  memset(&stBud, 0, sizeof(stBud));
  stBud.pcScopeType = pcScopeType;
  stBud.i64ScopeID = i64ScopeID;
  stBud.pcPeriod = "daily";
  stBud.dWarnUsd = dWarnUsd;
  stBud.dBlockUsd = dBlockUsd;
  stBud.bEnabled = bEnabled;

  pstObs->iDbPending++;
  ASSERT_EQ_INT(usage_budget_set(&stBud, on_db_done, pstObs), DM_OK);
  wait_db_done(pstObs);
  ASSERT_EQ_INT(pstObs->iLastDbRc, DM_OK);
}

static void bf920_record_spend_sync(int64 i64ProjID, int64 i64TurnID, double dCostUsd,
                                    test_obs_st *pstObs)
{
  bf_usage_turn_in_st stTurn;
  int64 i64NowMs = (int64)(dm_hrtime() / 1000000ULL);
  dm_timeval64_st stTv;

  memset(&stTv, 0, sizeof(stTv));
  if (0 == dm_gettimeofday(&stTv))
  {
    i64NowMs = ((int64)stTv.tv_sec * 1000LL) + (int64)(stTv.tv_usec / 1000);
  }
  memset(&stTurn, 0, sizeof(stTurn));
  stTurn.i64TurnID = i64TurnID;
  stTurn.i64ProjID = i64ProjID;
  stTurn.i64ConvID = 9200 + i64ProjID;
  stTurn.i64BotID = 920 + i64ProjID;
  stTurn.pcDeviceID = "dev_bf920_proxy";
  stTurn.pcVendor = "claude";
  stTurn.pcModel = "claude-sonnet-4-5";
  stTurn.i64RawInputTokens = 100;
  stTurn.i64RawOutputTokens = 50;
  stTurn.dUpstreamCostUsd = dCostUsd;
  stTurn.i64StartMs = i64NowMs;
  stTurn.i64FirstChunkMs = i64NowMs;
  stTurn.i64EndMs = i64NowMs;
  stTurn.pcDataSource = "proxy";

  pstObs->iDbPending++;
  ASSERT_EQ_INT(usage_record_turn_async(&stTurn, on_db_done, pstObs), DM_OK);
  wait_db_done(pstObs);
  ASSERT_EQ_INT(pstObs->iLastDbRc, DM_OK);
}

static void test_bf920_proxy_real_m6_budget_gate(void)
{
  char acDir[512];
  char acDb[560];
  char acTok[BF_PROXY_TOKEN_CAP];
  char acJson[512];
  bf_proxy_hooks_st stHooks;
  bf_proxy_config_st stCfg;
  bf_proxy_status_st stStat;
  test_obs_st stObs;
  mock_server_st stUp;
  test_http_cli_st stCli;
  int64 i64UpID = 0;
  uint16 u16Port = 0u;

  make_temp_dir("bf920_bud", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/proxy_bf920_bud.db", acDir);

  memset(&stObs, 0, sizeof(stObs));
  memset(&stHooks, 0, sizeof(stHooks));
  /* Production wiring (src/main_hooks.c:325): pfIsBudgetBlocked MUST be NULL! */
  stHooks.pfIsBudgetBlocked = NULL;
  stHooks.bForwardUsageToM6 = DM_TRUE;
  stHooks.pvUser = &stObs;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_usage_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_api_proxy_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.bEnabled = DM_TRUE;
  stCfg.u16ListenPort = 0u;
  stCfg.u32DefaultCbFails = 3u;
  stCfg.u32DefaultCbCooldownMs = 30000u;
  stCfg.bFailoverOn429 = DM_FALSE;
  stCfg.bFailoverOn5xx = DM_FALSE;
  stCfg.u32MaxFailoverHops = 1u;
  stCfg.bProtocolBridgeOn = DM_FALSE;

  stObs.iDbPending = 1;
  ASSERT_EQ_INT(bf_proxy_config_set(&stCfg, on_db_done, &stObs), DM_OK);
  wait_db_done(&stObs);
  u16Port = bf_proxy_listen_port_get();
  ASSERT_TRUE(u16Port > 0u);
  ASSERT_EQ_INT(bf_proxy_token_get(acTok, sizeof(acTok)), DM_OK);

  mock_server_start(&stUp, MOCK_OK_JSON);
  (void)snprintf(acJson, sizeof(acJson),
                 "{\"vendor\":\"claude\",\"name\":\"u_bf920\",\"base_url\":\"http://127.0.0.1:%u\","
                 "\"priority\":10,\"enabled\":true,\"api_key\":\"k_bf920\"}",
                 (unsigned)stUp.u16Port);
  ASSERT_EQ_INT(upsert_upstream_helper(DM_FRAME_F_SENSITIVE, acJson, &i64UpID, &stObs), DM_OK);

  /* BF-P3T1-BUD-001: global daily block_usd=0.05 with $0.06 spent -> HTTP 429 & 0 upstream dial */
  bf920_set_budget_sync("global", 0, 0.02, 0.05, DM_TRUE, &stObs);
  bf920_record_spend_sync(0, 92001, 0.06, &stObs);
  http_post_sync(u16Port, "/v1/messages", acTok, NULL, "{\"ping\":\"bud001\"}", &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 429);
  ASSERT_TRUE(NULL != strstr(stCli.acResp, "BF_PROXY_E_BUDGET_EXCEEDED"));
  ASSERT_TRUE(NULL != strstr(stCli.acResp, "-211003"));
  ASSERT_EQ_INT(stUp.u32ReqCount, 0u);
  ASSERT_EQ_INT(bf_proxy_status_get(&stStat), DM_OK);
  ASSERT_EQ_INT(stStat.u64TotalBudgetRejects, 1u);
  ASSERT_EQ_INT(stStat.iLastErrCode, BF_PROXY_E_BUDGET_EXCEEDED);

  /* BF-P3T1-BUD-002: project=101 blocked while project=102 allowed (global disabled) */
  bf920_set_budget_sync("global", 0, 0.0, 0.0, DM_FALSE, &stObs);
  bf920_set_budget_sync("project", 101, 0.02, 0.05, DM_TRUE, &stObs);
  bf920_record_spend_sync(101, 92002, 0.06, &stObs);

  http_post_sync(u16Port, "/v1/messages", acTok, "X-BF-Proj-Id: 101\r\n", "{\"ping\":\"bud002a\"}",
                 &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 429);
  ASSERT_TRUE(NULL != strstr(stCli.acResp, "BF_PROXY_E_BUDGET_EXCEEDED"));
  ASSERT_EQ_INT(stUp.u32ReqCount, 0u);

  http_post_sync(u16Port, "/v1/messages", acTok, "X-BF-Proj-Id: 102\r\n", "{\"ping\":\"bud002b\"}",
                 &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(stUp.u32ReqCount, 1u);

  /* BF-P3T1-BUD-003: global block_usd boundary (spent $0.12 == block $0.12) overrides proj 102 */
  bf920_set_budget_sync("project", 102, 0.0, 100.0, DM_TRUE, &stObs);
  bf920_set_budget_sync("global", 0, 0.0, 0.12, DM_TRUE, &stObs);
  http_post_sync(u16Port, "/v1/messages", acTok, "X-BF-Proj-Id: 102\r\n", "{\"ping\":\"bud003\"}",
                 &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 429);
  ASSERT_TRUE(NULL != strstr(stCli.acResp, "-211003"));
  ASSERT_EQ_INT(stUp.u32ReqCount, 1u);

  /* BF-P3T1-BUD-004: warn_usd only (below block_usd) & block_usd==0.0 unlimited MUST NOT block */
  bf920_set_budget_sync("global", 0, 0.05, 1.00, DM_TRUE, &stObs);
  http_post_sync(u16Port, "/v1/messages", acTok, "X-BF-Proj-Id: 102\r\n", "{\"ping\":\"bud004a\"}",
                 &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(stUp.u32ReqCount, 2u);

  bf920_set_budget_sync("project", 101, 0.01, 0.0, DM_TRUE, &stObs);
  http_post_sync(u16Port, "/v1/messages", acTok, "X-BF-Proj-Id: 101\r\n", "{\"ping\":\"bud004b\"}",
                 &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(stUp.u32ReqCount, 3u);

  /* BF-P3T1-BUD-005: re-block project=101 -> 429, then raise block_usd -> immediate 200 recovery */
  bf920_set_budget_sync("project", 101, 0.02, 0.05, DM_TRUE, &stObs);
  http_post_sync(u16Port, "/v1/messages", acTok, "X-BF-Proj-Id: 101\r\n", "{\"ping\":\"bud005a\"}",
                 &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 429);
  ASSERT_EQ_INT(stUp.u32ReqCount, 3u);

  bf920_set_budget_sync("project", 101, 0.02, 1.00, DM_TRUE, &stObs);
  http_post_sync(u16Port, "/v1/messages", acTok, "X-BF-Proj-Id: 101\r\n", "{\"ping\":\"bud005b\"}",
                 &stCli);
  ASSERT_EQ_INT(stCli.iHttpStatus, 200);
  ASSERT_EQ_INT(stUp.u32ReqCount, 4u);

  ASSERT_EQ_INT(bf_proxy_status_get(&stStat), DM_OK);
  ASSERT_EQ_INT(stStat.u64TotalBudgetRejects, 4u);

  mock_server_stop(&stUp);
  bf_api_proxy_fini();
  bf_svc_usage_fini();
  dm_db_close();
  pump_loop_ms(32);
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] BF-920 GAP-BE-01 real M6 proxy budget gate (BUD-001..005, rejects=4)\n");
}

int main(void)
{
  size_t uLeak = 0u;
  uint64 u64BadFree = 0u;

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  test_tc_cli_028_guardrails_and_circuit_breaker();
  test_tc_cli_029_bidirectional_bridge_and_passthrough();
  test_red_team_r1_regressions();
  test_p3_wave1_outbound_proxy_persist();
#ifdef BF_HAS_MBEDTLS
  test_bf526_dns_tls_sse_probe_and_migration();
#endif
  test_qa_w2_06_opencode_relay_explicit_and_fallback();
  test_audit_w2_p0_tls_uaf_and_sync_dial_regressions();
  test_bf920_proxy_real_m6_budget_gate();

  pump_loop_ms(32);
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
  printf("[PASS] test_api_proxy (TC-CLI-028, TC-CLI-029, leak=0, bad_free=0)\n");
  return 0;
}
