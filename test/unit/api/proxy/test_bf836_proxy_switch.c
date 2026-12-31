/**
 ******************************************************************************
 * @file    test_bf836_proxy_switch.c
 * @brief   BF-836 T3-B3a: Proxy account-switch teardown, monotonic u32ProxyEpoch fencing
 *          all 5 async dm_db_submit callbacks, u32TlsEpoch DNS fini drain, acToken &
 *          acSecretPlain zeroization, route/log DB isolation, and 0B leak across 3 switch cycles.
 *          Strictly redirects HOME / USERPROFILE / BOTFLOW_DATA_DIR into per-test temp dirs.
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "api/proxy/bf_api_proxy.h"
#include "api/proxy/bf_api_proxy_priv.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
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

static void pump_loop(uint32 u32Rounds)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Rounds; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
}

static void t_env_set(const char *pcName, const char *pcVal)
{
#ifdef _WIN32
  (void)_putenv_s(pcName, (NULL != pcVal) ? pcVal : "");
#endif
  if ((NULL != pcVal) && ('\0' != pcVal[0]))
  {
    (void)dm_os_setenv(pcName, pcVal);
  }
  else
  {
    (void)dm_os_unsetenv(pcName);
  }
}

static void norm_slashes(char *pcPath)
{
  size_t uI = 0u;
  for (uI = 0u; '\0' != pcPath[uI]; uI++)
  {
    if ('\\' == pcPath[uI])
    {
      pcPath[uI] = '/';
    }
  }
}

static bool_t is_all_zero(const void *pvBuf, size_t uLen)
{
  const uint8 *pu8 = (const uint8 *)pvBuf;
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    if (0u != pu8[uI])
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

typedef struct done_wait
{
  uint32 u32Calls;
  int iLastRc;
} done_wait_st;

static void on_proxy_done(dm_in int iRc, dm_io void *pvUser)
{
  done_wait_st *pstW = (done_wait_st *)pvUser;
  pstW->u32Calls++;
  pstW->iLastRc = iRc;
}

static int wait_done(done_wait_st *pstW, uint32 u32Target)
{
  uint32 u32I = 0u;
  for (u32I = 0u; (u32I < 500u) && (pstW->u32Calls < u32Target); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  return (pstW->u32Calls >= u32Target) ? DM_OK : DM_TIMEOUT;
}

typedef struct count_ctx
{
  const char *pcSql;
  bool_t bDone;
  int iRc;
  int64 i64Val;
} count_ctx_st;

static int count_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  count_ctx_st *pstC = (count_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstC->pcSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstC->i64Val = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void count_db_done(dm_in int iRc, dm_io void *pvUser)
{
  count_ctx_st *pstC = (count_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->bDone = DM_TRUE;
}

static int query_count_sync(const char *pcSql, int64 *pi64Out)
{
  count_ctx_st stC;
  uint32 u32I = 0u;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  if (DM_OK != dm_db_submit(count_db_job, count_db_done, &stC))
  {
    return DM_IO;
  }
  for (u32I = 0u; (u32I < 500u) && (DM_FALSE == stC.bDone); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  *pi64Out = stC.i64Val;
  return (DM_TRUE == stC.bDone) ? stC.iRc : DM_TIMEOUT;
}

typedef struct http_probe_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWr;
  char acReq[512];
  char acResp[2048];
  size_t uRespLen;
  bool_t bDone;
} http_probe_cli_st;

static void hcli_alloc(dm_io dm_handle_st *pstH, dm_in size_t uS, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uS;
  pstB->base = (char *)dm_malloc_tag(1024u, DM_MEM_TAG_SCENARIO);
  pstB->len = (NULL != pstB->base) ? 1024u : 0u;
}

static void hcli_close(dm_io dm_handle_st *pstH)
{
  ((http_probe_cli_st *)pstH->data)->bDone = DM_TRUE;
}

static void hcli_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB)
{
  http_probe_cli_st *pstC = (http_probe_cli_st *)pstS->data;
  if (nRead > 0)
  {
    size_t uAdd = (size_t)nRead;
    if (pstC->uRespLen + uAdd >= sizeof(pstC->acResp))
    {
      uAdd = sizeof(pstC->acResp) - 1u - pstC->uRespLen;
    }
    memcpy(pstC->acResp + pstC->uRespLen, pstB->base, uAdd);
    pstC->uRespLen += uAdd;
    pstC->acResp[pstC->uRespLen] = '\0';
  }
  else
  {
    (void)dm_read_stop(pstS);
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
    {
      dm_close((dm_handle_st *)&pstC->stTcp, hcli_close);
    }
  }
  dm_free_tag(pstB->base);
}

static void hcli_wr(dm_io dm_write_st *pstW, dm_in int iSt)
{
  (void)pstW;
  (void)iSt;
}

static void hcli_conn(dm_io dm_connect_st *pstReq, dm_in int iSt)
{
  http_probe_cli_st *pstC = (http_probe_cli_st *)pstReq->data;
  if (0 != iSt)
  {
    dm_close((dm_handle_st *)&pstC->stTcp, hcli_close);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, hcli_alloc, hcli_read);
  {
    dm_buf_st stB;
    stB.base = pstC->acReq;
    stB.len = strlen(pstC->acReq);
    (void)dm_write(&pstC->stWr, (dm_stream_st *)&pstC->stTcp, &stB, 1u, hcli_wr);
  }
}

static int http_get_status(uint16 u16Port, const char *pcBearer)
{
  http_probe_cli_st stC;
  struct sockaddr_in stAddr;
  uint32 u32I = 0u;
  int iCode = 0;

  memset(&stC, 0, sizeof(stC));
  (void)snprintf(stC.acReq, sizeof(stC.acReq),
                 "GET /v1/messages HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "Authorization: Bearer %s\r\nConnection: close\r\n\r\n",
                 (unsigned)u16Port, pcBearer);
  (void)dm_tcp_init(dm_default_loop(), &stC.stTcp);
  stC.stTcp.data = &stC;
  stC.stConn.data = &stC;
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, hcli_conn);
  for (u32I = 0u; (u32I < 400u) && (DM_FALSE == stC.bDone); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)sscanf(stC.acResp, "HTTP/%*s %d", &iCode);
  return iCode;
}

static int boot_proxy_account(const char *pcDataDir)
{
  char acDbPath[512];
  bf_svc_sec_hooks_st stSecHooks;

  ASSERT_EQ(dm_fs_mkdir_p(pcDataDir, 0700), DM_OK);
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow.db", pcDataDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = pcDataDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  ASSERT_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  ASSERT_EQ(bf_api_proxy_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);
  return 0;
}

static void teardown_proxy_account(void)
{
  bf_api_proxy_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  pump_loop(40u);
  dm_db_close();
  pump_loop(20u);
}

static void on_tls_ready_noop(dm_io bf_proxy_tls_conn_st *pstC, dm_in int iRc,
                              dm_in const char *pcIp, dm_in const char *pcVer,
                              dm_in const char *pcErr, dm_io void *pvUser)
{
  (void)pstC;
  (void)iRc;
  (void)pcIp;
  (void)pcVer;
  (void)pcErr;
  (void)pvUser;
}

static void on_tls_data_noop(dm_io bf_proxy_tls_conn_st *pstC, dm_in const char *pcData,
                             dm_in size_t uLen, dm_io void *pvUser)
{
  (void)pstC;
  (void)pcData;
  (void)uLen;
  (void)pvUser;
}

static void on_tls_close_noop(dm_io bf_proxy_tls_conn_st *pstC, dm_in int iRc, dm_io void *pvUser)
{
  (void)pstC;
  (void)iRc;
  (void)pvUser;
}

static int run_tests(const char *pcBaseDir)
{
  char acAcctA[512], acAcctB[512], acHome[512];
  char acTokA[BF_PROXY_TOKEN_CAP], acTokB[BF_PROXY_TOKEN_CAP];
  bf_proxy_config_st stCfg;
  bf_proxy_outbound_cfg_st stOut;
  bf_proxy_upstream_st astUps[8];
  uint32 u32UpCnt = 0u;
  uint32 u32EpPrev = 0u;
  int64 i64IdA = 0, i64IdB = 0, i64LogCnt = 0;
  uint16 u16PortB = 0u;
  done_wait_st stW;
  int iCycle = 0;

  (void)snprintf(acAcctA, sizeof(acAcctA), "%s/acct_a", pcBaseDir);
  (void)snprintf(acAcctB, sizeof(acAcctB), "%s/acct_b", pcBaseDir);
  (void)snprintf(acHome, sizeof(acHome), "%s/fake_home", pcBaseDir);
  ASSERT_EQ(dm_fs_mkdir_p(acAcctA, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acAcctB, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acHome, 0700), DM_OK);

  /* Redirect HOME / USERPROFILE / BOTFLOW_DATA_DIR into isolated temp root */
  t_env_set("HOME", acHome);
  t_env_set("USERPROFILE", acHome);
  t_env_set("BOTFLOW_DATA_DIR", acAcctA);

  /* ==================== Case 1: Secret Zeroization, Token Rotation & DB Isolation
   * ==================== */
  ASSERT_EQ(boot_proxy_account(acAcctA), 0);
  u32EpPrev = bf__proxy_epoch_get();
  ASSERT_TRUE(u32EpPrev >= 1u);

  memset(acTokA, 0, sizeof(acTokA));
  ASSERT_EQ(bf_proxy_token_get(acTokA, sizeof(acTokA)), DM_OK);
  ASSERT_EQ(strlen(acTokA), BF_PROXY_TOKEN_LEN);

  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.bEnabled = DM_TRUE;
  stCfg.u16ListenPort = 0u;
  stCfg.u32DefaultCbFails = 3u;
  stCfg.u32DefaultCbCooldownMs = 30000u;
  stCfg.bFailoverOn429 = DM_TRUE;
  stCfg.bFailoverOn5xx = DM_TRUE;
  stCfg.u32MaxFailoverHops = 3u;
  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_proxy_config_set(&stCfg, on_proxy_done, &stW), DM_OK);
  ASSERT_EQ(wait_done(&stW, 1u), DM_OK);
  ASSERT_EQ(stW.iLastRc, DM_OK);

  {
    char acPayload[512];
    (void)snprintf(
        acPayload, sizeof(acPayload),
        "{\"vendor\":\"claude\",\"name\":\"UpA\",\"base_url\":\"https://api.example.com\","
        "\"auth_mode\":\"bearer\",\"api_key\":\"sk-acct-a-secret-9999\",\"enabled\":true}");
    memset(&stW, 0, sizeof(stW));
    ASSERT_EQ(bf_proxy_upstream_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acPayload,
                                             strlen(acPayload), &i64IdA, on_proxy_done, &stW),
              DM_OK);
    ASSERT_EQ(wait_done(&stW, 1u), DM_OK);
    ASSERT_EQ(stW.iLastRc, DM_OK);
    ASSERT_TRUE(i64IdA > 0);
  }
  ASSERT_EQ(strcmp(bf__proxy_state()->astUpstreams[0].acSecretPlain, "sk-acct-a-secret-9999"), 0);

  /* Queue proxy_req_log into Account A DB */
  bf__proxy_store_log_req_async("claude", i64IdA, 200, 11, 44, 0);
  pump_loop(20u);

  /* Teardown Account A and verify immediate token & secret zeroization */
  bf_api_proxy_fini();
  ASSERT_TRUE(bf__proxy_epoch_get() > u32EpPrev);
  ASSERT_EQ(is_all_zero(bf__proxy_state()->acToken, sizeof(bf__proxy_state()->acToken)), DM_TRUE);
  {
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < BF_PROXY_UPSTREAM_MAX; u32I++)
    {
      ASSERT_EQ(is_all_zero(bf__proxy_state()->astUpstreams[u32I].acSecretPlain,
                            sizeof(bf__proxy_state()->astUpstreams[u32I].acSecretPlain)),
                DM_TRUE);
    }
  }
  bf_svc_sec_fini();
  bf_svc_push_fini();
  pump_loop(30u);
  dm_db_close();
  pump_loop(20u);

  /* Re-open Account A DB briefly to confirm proxy_req_log landed in DB_A */
  ASSERT_EQ(boot_proxy_account(acAcctA), 0);
  ASSERT_EQ(query_count_sync("SELECT COUNT(*) FROM proxy_req_log", &i64LogCnt), DM_OK);
  ASSERT_EQ(i64LogCnt, 1);
  teardown_proxy_account();

  /* Boot Account B -> distinct token, old token rejected 401, 0 Account A routes/logs */
  t_env_set("BOTFLOW_DATA_DIR", acAcctB);
  ASSERT_EQ(boot_proxy_account(acAcctB), 0);
  memset(acTokB, 0, sizeof(acTokB));
  ASSERT_EQ(bf_proxy_token_get(acTokB, sizeof(acTokB)), DM_OK);
  ASSERT_TRUE(0 != strcmp(acTokA, acTokB));

  memset(&stW, 0, sizeof(stW));
  ASSERT_EQ(bf_proxy_config_set(&stCfg, on_proxy_done, &stW), DM_OK);
  ASSERT_EQ(wait_done(&stW, 1u), DM_OK);
  u16PortB = bf_proxy_listen_port_get();
  ASSERT_TRUE(u16PortB > 0u);

  /* Account A's token MUST fail with 401 on Account B's loopback listener */
  ASSERT_EQ(http_get_status(u16PortB, acTokA), 401);

  /* Account B has 0 Account A upstreams and 0 Account A req_log rows */
  ASSERT_EQ(bf_proxy_upstream_list(astUps, 8u, &u32UpCnt), DM_OK);
  ASSERT_EQ(u32UpCnt, 0u);
  ASSERT_EQ(query_count_sync("SELECT COUNT(*) FROM proxy_req_log", &i64LogCnt), DM_OK);
  ASSERT_EQ(i64LogCnt, 0);

  {
    char acPayload[512];
    (void)snprintf(
        acPayload, sizeof(acPayload),
        "{\"vendor\":\"claude\",\"name\":\"UpB\",\"base_url\":\"https://api.example.org\","
        "\"auth_mode\":\"bearer\",\"api_key\":\"sk-acct-b-secret-7777\",\"enabled\":true}");
    memset(&stW, 0, sizeof(stW));
    ASSERT_EQ(bf_proxy_upstream_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acPayload,
                                             strlen(acPayload), &i64IdB, on_proxy_done, &stW),
              DM_OK);
    ASSERT_EQ(wait_done(&stW, 1u), DM_OK);
    ASSERT_EQ(stW.iLastRc, DM_OK);
  }
  ASSERT_EQ(bf_proxy_upstream_list(astUps, 8u, &u32UpCnt), DM_OK);
  ASSERT_EQ(u32UpCnt, 1u);
  ASSERT_EQ(strcmp(astUps[0].acName, "UpB"), 0);

  /* ==================== Case 2: Monotonic u32ProxyEpoch Fences All 5 Async DB Callbacks
   * ==================== */
  {
    done_wait_st stStale;
    bf_proxy_upstream_st stUpTmp;
    uint32 u32EpBeforeFini = bf__proxy_epoch_get();

    memset(&stStale, 0, sizeof(stStale));
    memset(&stOut, 0, sizeof(stOut));
    bf_str_copy(stOut.acUrl, sizeof(stOut.acUrl), "http://127.0.0.1:18080");
    stOut.i64UpdatedMs = bf_now_utc_ms();

    memset(&stUpTmp, 0, sizeof(stUpTmp));
    stUpTmp.i64ID = 99;
    bf_str_copy(stUpTmp.acVendor, sizeof(stUpTmp.acVendor), "claude");
    bf_str_copy(stUpTmp.acName, sizeof(stUpTmp.acName), "RaceUp");
    bf_str_copy(stUpTmp.acBaseUrl, sizeof(stUpTmp.acBaseUrl), "https://api.example.net");
    stUpTmp.eAuthMode = BF_PROXY_AUTH_BEARER;
    stUpTmp.bEnabled = DM_TRUE;
    stUpTmp.i64UpdatedMs = bf_now_utc_ms();

    /* Enqueue all 5 async dm_db_submit paths and immediately invoke bf_api_proxy_fini() */
    ASSERT_EQ(bf__proxy_store_save_outbound_async(&stOut, on_proxy_done, &stStale), DM_OK);
    ASSERT_EQ(bf__proxy_store_save_config_async(&stCfg, on_proxy_done, &stStale), DM_OK);
    ASSERT_EQ(bf__proxy_store_upsert_upstream_async(&stUpTmp, on_proxy_done, &stStale), DM_OK);
    ASSERT_EQ(bf__proxy_store_delete_upstream_async(99, on_proxy_done, &stStale), DM_OK);
    bf__proxy_store_log_req_async("claude", 99, 200, 5, 10, 0);

    /* Also dial an in-flight async DNS lookup to exercise u32TlsEpoch + DNS fini drain */
    {
      bf_proxy_url_parts_st stUrl;
      memset(&stUrl, 0, sizeof(stUrl));
      stUrl.bIsHttps = DM_FALSE;
      bf_str_copy(stUrl.acHost, sizeof(stUrl.acHost), "nonexistent-bf836-switch-test.invalid");
      stUrl.u16Port = 80u;
      (void)bf_proxy_tls_dial(&stUrl, DM_FALSE, on_tls_ready_noop, on_tls_data_noop,
                              on_tls_close_noop, NULL);
    }

    bf_api_proxy_fini();
    ASSERT_TRUE(bf__proxy_epoch_get() > u32EpBeforeFini);

    /* Drain DB jobs via teardown -> epoch fence suppresses all stale callbacks & frees all jobs */
    bf_svc_sec_fini();
    bf_svc_push_fini();
    pump_loop(40u);
    dm_db_close();
    pump_loop(20u);

    ASSERT_EQ(stStale.u32Calls, 0u);
  }

  /* ==================== Case 3: 3 Consecutive A->B->A Switch Cycles (0B Leak) ====================
   */
  for (iCycle = 0; iCycle < 3; iCycle++)
  {
    const char *pcDir = (0 == (iCycle % 2)) ? acAcctA : acAcctB;
    uint32 u32EpStart = bf__proxy_epoch_get();
    ASSERT_EQ(boot_proxy_account(pcDir), 0);
    ASSERT_TRUE(bf__proxy_epoch_get() > u32EpStart);
    u32EpStart = bf__proxy_epoch_get();
    teardown_proxy_account();
    ASSERT_TRUE(bf__proxy_epoch_get() > u32EpStart);
  }

  printf("ALL BF-836 PROXY SWITCH TESTS PASSED (3 cycles, 5-job epoch fence, DNS drain)\n");
  return 0;
}

int main(void)
{
  char acTmp[256];
  char acBaseDir[512];
  size_t uTmpLen = sizeof(acTmp);
  uint8 au8Rand[4];
  int iRc = 0;
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  dm_mem_tag_init();
  memset(acTmp, 0, sizeof(acTmp));
  if (0 != dm_os_tmpdir(acTmp, &uTmpLen))
  {
    return 1;
  }
  norm_slashes(acTmp);
  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  (void)snprintf(acBaseDir, sizeof(acBaseDir), "%s/bf836_prx_sw_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  if (DM_OK != dm_fs_mkdir_p(acBaseDir, 0700))
  {
    return 1;
  }

  iRc = run_tests(acBaseDir);
  pump_loop(32u);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acBaseDir);
  uLeak = dm_mem_leaked_bytes();
  if ((0 == iRc) && ((0u != uLeak) || (0u != dm_mem_bad_free_count())))
  {
    fprintf(stderr, "[FAIL] leaked=%zu bytes bad_frees=%llu\n", uLeak,
            (unsigned long long)dm_mem_bad_free_count());
    dm_mem_dump();
    return 1;
  }
  if (0 == iRc)
  {
    printf("test_bf836_proxy_switch ALL PASSED (leaked=0B)\n");
  }
  return iRc;
}
