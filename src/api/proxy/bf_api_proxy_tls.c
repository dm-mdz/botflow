/**
 ******************************************************************************
 * @file    bf_api_proxy_tls.c
 * @brief   BF-526 API 中转池异步 DNS（dm_getaddrinfo + 16 槽 60s TTL 缓存）、
 *          mbedTLS 3.6.8 非阻塞内存 BIO（SNI + 4 级 CA bundle + RFC1918 自签校验）、
 *          proxy.upstream.test (6919) 真实上游测活与 bf_proxy_rpc_dispatch_async。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.proxy.tls"

#include "bf_api_proxy_priv.h"
#include "bf_mem_tags.h"
#include "svc/sec/bf_svc_sec.h"

#include <dm/fs_util.h>

#ifdef BF_HAS_MBEDTLS
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#endif

#include <stdio.h>
#include <string.h>

#define BF_PROXY_DNS_CACHE_MAX 16u
#define BF_PROXY_DNS_TTL_MS 60000LL
#define BF_PROXY_TLS_ENC_RX_MAX (2u * 1024u * 1024u)
#define BF_PROXY_TLS_PLAIN_CHUNK 16384u
#define BF_PROXY_PROBE_TIMEOUT_MS 8000u
#define BF_PROXY_CA_FILE_MAX (2u * 1024u * 1024u)

typedef struct proxy_dns_cache_ent
{
  bool_t bUsed;
  char acHost[BF_PROXY_HOST_MAX];
  int64 i64ExpireMonoMs;
  struct sockaddr_storage stAddr;
  int iFamily;
  char acIpStr[64];
} proxy_dns_cache_ent_st;

typedef struct proxy_tls_write_req
{
  dm_write_st stReq;
  struct bf_proxy_tls_conn *pstConn;
  bool_t bSensitive;
  size_t uLen;
  uint8 au8Data[];
} proxy_tls_write_req_st;

typedef struct proxy_dns_req
{
  dm_getaddrinfo_st stReq;
  uint32 u32Epoch;
  struct bf_proxy_tls_conn *pstConn;
  char acHost[BF_PROXY_HOST_MAX];
  uint16 u16Port;
} proxy_dns_req_st;

struct bf_proxy_tls_conn
{
  struct bf_proxy_tls_conn *pstNext;
  struct bf_proxy_tls_conn *pstPrev;

  bf_proxy_url_parts_st stUrl;
  bool_t bAllowSelfSigned;
  bool_t bClosing;
  bool_t bReadyFired;
  bool_t bCloseFired;
  uint32 u32InCallback;

  dm_tcp_st stTcp;
  dm_connect_st stConnReq;
  bool_t bTcpInit;
  bool_t bTcpClosing;
  int iPendingWrites;
  proxy_dns_req_st *pstDnsReq;

  struct sockaddr_storage stResolvedAddr;
  char acResolvedIp[64];
  char acTlsVer[32];

#ifdef BF_HAS_MBEDTLS
  mbedtls_ssl_config stConf;
  mbedtls_ssl_context stSsl;
  bool_t bSslInit;
  bool_t bHsDone;
  uint8 *pu8EncRx;
  size_t uEncOff;
  size_t uEncLen;
  size_t uEncCap;
  bf_jbuf_st stPlainTx;
  bool_t bPlainTxSensitive;
#endif

  bf_proxy_tls_ready_cb pfOnReady;
  bf_proxy_tls_data_cb pfOnData;
  bf_proxy_tls_close_cb pfOnClose;
  void *pvUser;
};

#ifdef BF_HAS_MBEDTLS
typedef struct proxy_tls_global
{
  bool_t bInited;
  bool_t bHasCa;
  char acLoadedCaPath[512];
  mbedtls_entropy_context stEntropy;
  mbedtls_ctr_drbg_context stDrbg;
  mbedtls_x509_crt stCaChain;
} proxy_tls_global_st;

static proxy_tls_global_st g_stTlsGlobal;
#endif

static proxy_dns_cache_ent_st g_astDnsCache[BF_PROXY_DNS_CACHE_MAX];
static bf_proxy_tls_conn_st *g_pstActiveTlsConns = NULL;
static uint32 g_u32ActiveTlsConns = 0u;
static uint32 g_u32PendingDnsReqs = 0u;
static uint32 g_u32TlsEpoch = 0u;

/* ==================== LAN / Private Host Classifier (P7-Q2A) ==================== */

static bool_t tls__has_suffix_ci(dm_in const char *pcStr, dm_in const char *pcSuffix)
{
  size_t uSLen = strlen(pcStr);
  size_t uSufLen = strlen(pcSuffix);

  if (uSLen < uSufLen)
  {
    return DM_FALSE;
  }
  return (0 == bf__proxy_strcasecmp(pcStr + (uSLen - uSufLen), pcSuffix)) ? DM_TRUE : DM_FALSE;
}

static bool_t tls__ipv4_is_lan_private(dm_in const uint8 au8Ip[4])
{
  uint8 a = au8Ip[0];
  uint8 b = au8Ip[1];

  if (127u == a)
  {
    return DM_TRUE;
  }
  if (10u == a)
  {
    return DM_TRUE;
  }
  if ((172u == a) && (b >= 16u) && (b <= 31u))
  {
    return DM_TRUE;
  }
  if ((192u == a) && (168u == b))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t tls__ipv6_is_lan_private(dm_in const uint8 au8Ip[16])
{
  int i = 0;
  bool_t bLoop = DM_TRUE;
  bool_t bMapped = DM_TRUE;

  for (i = 0; i < 15; i++)
  {
    if (0u != au8Ip[i])
    {
      bLoop = DM_FALSE;
    }
  }
  if ((DM_TRUE == bLoop) && (1u == au8Ip[15]))
  {
    return DM_TRUE;
  }
  for (i = 0; i < 10; i++)
  {
    if (0u != au8Ip[i])
    {
      bMapped = DM_FALSE;
    }
  }
  if ((DM_TRUE == bMapped) && (0xFFu == au8Ip[10]) && (0xFFu == au8Ip[11]))
  {
    return tls__ipv4_is_lan_private(&au8Ip[12]);
  }
  return DM_FALSE;
}

static bool_t tls__host_str_is_lan_private(dm_in const char *pcHost)
{
  struct in_addr stIn4;
  struct in6_addr stIn6;

  if ((NULL == pcHost) || ('\0' == pcHost[0]))
  {
    return DM_FALSE;
  }
  memset(&stIn4, 0, sizeof(stIn4));
  if (0 == dm_inet_pton(AF_INET, pcHost, &stIn4))
  {
    return tls__ipv4_is_lan_private((const uint8 *)&stIn4);
  }
  memset(&stIn6, 0, sizeof(stIn6));
  if (0 == dm_inet_pton(AF_INET6, pcHost, &stIn6))
  {
    return tls__ipv6_is_lan_private((const uint8 *)&stIn6);
  }
  if ((0 == bf__proxy_strcasecmp(pcHost, "localhost")) ||
      (DM_TRUE == tls__has_suffix_ci(pcHost, ".localhost")) ||
      (DM_TRUE == tls__has_suffix_ci(pcHost, ".local")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf_proxy_host_is_lan_private(dm_in const char *pcHost,
                                    dm_in const struct sockaddr *pstAddrOpt)
{
  bool_t bHostOk = tls__host_str_is_lan_private(pcHost);

  if (NULL == pstAddrOpt)
  {
    return bHostOk;
  }
  if (DM_FALSE == bHostOk)
  {
    return DM_FALSE;
  }
  if (AF_INET == pstAddrOpt->sa_family)
  {
    const struct sockaddr_in *pstIn4 = (const struct sockaddr_in *)pstAddrOpt;
    return tls__ipv4_is_lan_private((const uint8 *)&pstIn4->sin_addr);
  }
  if (AF_INET6 == pstAddrOpt->sa_family)
  {
    const struct sockaddr_in6 *pstIn6 = (const struct sockaddr_in6 *)pstAddrOpt;
    return tls__ipv6_is_lan_private((const uint8 *)&pstIn6->sin6_addr);
  }
  return DM_FALSE;
}

/* ==================== Global mbedTLS CA Store (4-Tier Lookup) ==================== */

#ifdef BF_HAS_MBEDTLS

static bool_t tls__load_ca_file(dm_in const char *pcPath)
{
  char *pcPem = NULL;
  size_t uLen = 0u;
  int iRc = 0;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  if (DM_OK != dm_fs_read_file(pcPath, BF_PROXY_CA_FILE_MAX, &pcPem, &uLen))
  {
    return DM_FALSE;
  }
  if ((NULL == pcPem) || (0u == uLen))
  {
    if (NULL != pcPem)
    {
      dm_free(pcPem);
    }
    return DM_FALSE;
  }
  mbedtls_x509_crt_free(&g_stTlsGlobal.stCaChain);
  mbedtls_x509_crt_init(&g_stTlsGlobal.stCaChain);
  iRc = mbedtls_x509_crt_parse(&g_stTlsGlobal.stCaChain, (const unsigned char *)pcPem, uLen + 1u);
  dm_free(pcPem);
  if ((iRc < 0) || (NULL == g_stTlsGlobal.stCaChain.raw.p))
  {
    mbedtls_x509_crt_free(&g_stTlsGlobal.stCaChain);
    mbedtls_x509_crt_init(&g_stTlsGlobal.stCaChain);
    return DM_FALSE;
  }
  bf_str_copy(g_stTlsGlobal.acLoadedCaPath, sizeof(g_stTlsGlobal.acLoadedCaPath), pcPath);
  g_stTlsGlobal.bHasCa = DM_TRUE;
  return DM_TRUE;
}

static bool_t tls__try_bundled_ca(void)
{
  static const char *const s_apcRel[] = {"certs/cacert.pem", "../certs/cacert.pem",
                                         "../Resources/certs/cacert.pem",
                                         "packaging/common/cacert.pem"};
  char acExe[512];
  size_t uExeLen = sizeof(acExe);
  size_t uI = 0u;

  memset(acExe, 0, sizeof(acExe));
  if (0 == dm_exepath(acExe, &uExeLen))
  {
    char *pcSlash = strrchr(acExe, '/');
    char *pcBack = strrchr(acExe, '\\');
    char *pcSep =
        ((NULL != pcBack) && ((NULL == pcSlash) || (pcBack > pcSlash))) ? pcBack : pcSlash;
    if (NULL != pcSep)
    {
      *pcSep = '\0';
      for (uI = 0u; uI < 3u; uI++)
      {
        char acCand[640];
        (void)snprintf(acCand, sizeof(acCand), "%s/%s", acExe, s_apcRel[uI]);
        if (DM_TRUE == tls__load_ca_file(acCand))
        {
          return DM_TRUE;
        }
      }
    }
  }
  for (uI = 0u; uI < (sizeof(s_apcRel) / sizeof(s_apcRel[0])); uI++)
  {
    if (DM_TRUE == tls__load_ca_file(s_apcRel[uI]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void tls__refresh_ca_bundle(void)
{
  static const char *const s_apcOsPaths[] = {
      "/etc/ssl/cert.pem", "/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
      "/etc/ssl/ca-bundle.pem"};
  char acEnv[512];
  size_t uEnvLen = 0u;
  size_t uI = 0u;

  /* 1. BOTFLOW_PROXY_CA_FILE (highest priority; reload if changed) */
  uEnvLen = sizeof(acEnv);
  memset(acEnv, 0, sizeof(acEnv));
  if ((0 == dm_os_getenv("BOTFLOW_PROXY_CA_FILE", acEnv, &uEnvLen)) && ('\0' != acEnv[0]))
  {
    if ((DM_TRUE == g_stTlsGlobal.bHasCa) && (0 == strcmp(g_stTlsGlobal.acLoadedCaPath, acEnv)))
    {
      return;
    }
    if (DM_TRUE == tls__load_ca_file(acEnv))
    {
      return;
    }
    g_stTlsGlobal.bHasCa = DM_FALSE;
    g_stTlsGlobal.acLoadedCaPath[0] = '\0';
    return;
  }

  /* 2. SSL_CERT_FILE */
  uEnvLen = sizeof(acEnv);
  memset(acEnv, 0, sizeof(acEnv));
  if ((0 == dm_os_getenv("SSL_CERT_FILE", acEnv, &uEnvLen)) && ('\0' != acEnv[0]))
  {
    if ((DM_TRUE == g_stTlsGlobal.bHasCa) && (0 == strcmp(g_stTlsGlobal.acLoadedCaPath, acEnv)))
    {
      return;
    }
    if (DM_TRUE == tls__load_ca_file(acEnv))
    {
      return;
    }
  }

  if (DM_TRUE == g_stTlsGlobal.bHasCa)
  {
    return;
  }
  /* 3. Bundled certs/cacert.pem */
  if (DM_TRUE == tls__try_bundled_ca())
  {
    return;
  }
  /* 4. OS fallback paths */
  for (uI = 0u; uI < (sizeof(s_apcOsPaths) / sizeof(s_apcOsPaths[0])); uI++)
  {
    if (DM_TRUE == tls__load_ca_file(s_apcOsPaths[uI]))
    {
      return;
    }
  }
}

static int tls__global_ensure_init(void)
{
  static const unsigned char s_au8Pers[] = "bf_proxy_tls";

  if (DM_FALSE == g_stTlsGlobal.bInited)
  {
    if (PSA_SUCCESS != psa_crypto_init())
    {
      return DM_IO;
    }
    mbedtls_entropy_init(&g_stTlsGlobal.stEntropy);
    mbedtls_ctr_drbg_init(&g_stTlsGlobal.stDrbg);
    mbedtls_x509_crt_init(&g_stTlsGlobal.stCaChain);
    if (0 != mbedtls_ctr_drbg_seed(&g_stTlsGlobal.stDrbg, mbedtls_entropy_func,
                                   &g_stTlsGlobal.stEntropy, s_au8Pers, sizeof(s_au8Pers) - 1u))
    {
      mbedtls_ctr_drbg_free(&g_stTlsGlobal.stDrbg);
      mbedtls_entropy_free(&g_stTlsGlobal.stEntropy);
      return DM_IO;
    }
    g_stTlsGlobal.bInited = DM_TRUE;
  }
  tls__refresh_ca_bundle();
  return DM_OK;
}

#endif /* BF_HAS_MBEDTLS */

/* ==================== Connection List & Lifecycle ==================== */

static void tls__conn_unlink(dm_io bf_proxy_tls_conn_st *pstC)
{
  if (NULL != pstC->pstPrev)
  {
    pstC->pstPrev->pstNext = pstC->pstNext;
  }
  else if (g_pstActiveTlsConns == pstC)
  {
    g_pstActiveTlsConns = pstC->pstNext;
  }
  if (NULL != pstC->pstNext)
  {
    pstC->pstNext->pstPrev = pstC->pstPrev;
  }
  pstC->pstPrev = NULL;
  pstC->pstNext = NULL;
  if (g_u32ActiveTlsConns > 0u)
  {
    g_u32ActiveTlsConns--;
  }
}

static void tls__conn_try_free(dm_io bf_proxy_tls_conn_st *pstC)
{
  if ((DM_FALSE == pstC->bClosing) || (DM_TRUE == pstC->bTcpInit) || (pstC->iPendingWrites > 0) ||
      (pstC->u32InCallback > 0u))
  {
    return;
  }
  tls__conn_unlink(pstC);
#ifdef BF_HAS_MBEDTLS
  if (DM_TRUE == pstC->bSslInit)
  {
    mbedtls_ssl_free(&pstC->stSsl);
    mbedtls_ssl_config_free(&pstC->stConf);
    pstC->bSslInit = DM_FALSE;
  }
  if (NULL != pstC->pu8EncRx)
  {
    dm_free_tag(pstC->pu8EncRx);
    pstC->pu8EncRx = NULL;
  }
  if ((NULL != pstC->stPlainTx.pcBuf) && (pstC->stPlainTx.uCap > 0u))
  {
    dm_crypto_zero(pstC->stPlainTx.pcBuf, pstC->stPlainTx.uCap);
  }
  bf_jbuf_fini(&pstC->stPlainTx);
#endif
  dm_free_tag(pstC);
}

static void tls__on_tcp_close(dm_io dm_handle_st *pstH)
{
  bf_proxy_tls_conn_st *pstC = (bf_proxy_tls_conn_st *)dm_handle_get_data(pstH);

  if (NULL == pstC)
  {
    return;
  }
  pstC->bTcpInit = DM_FALSE;
  pstC->bTcpClosing = DM_FALSE;
  tls__conn_try_free(pstC);
}

static void tls__conn_fail_or_close(dm_io bf_proxy_tls_conn_st *pstC, dm_in int iRc,
                                    dm_in const char *pcErrMsg)
{
  bf_proxy_tls_ready_cb pfReady = pstC->pfOnReady;
  bf_proxy_tls_close_cb pfClose = pstC->pfOnClose;
  void *pvUser = pstC->pvUser;
  bool_t bWasReady = pstC->bReadyFired;
  bool_t bWasCloseFired = pstC->bCloseFired;
  char acIp[64];

  bf_str_copy(acIp, sizeof(acIp), pstC->acResolvedIp);
  pstC->bClosing = DM_TRUE;
  pstC->bReadyFired = DM_TRUE;
  pstC->bCloseFired = DM_TRUE;
  pstC->pfOnReady = NULL;
  pstC->pfOnData = NULL;
  pstC->pfOnClose = NULL;
  if (NULL != pstC->pstDnsReq)
  {
    pstC->pstDnsReq->pstConn = NULL;
    pstC->pstDnsReq = NULL;
  }
  if ((DM_TRUE == pstC->bTcpInit) && (DM_FALSE == pstC->bTcpClosing))
  {
    pstC->bTcpClosing = DM_TRUE;
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    dm_close((dm_handle_st *)&pstC->stTcp, tls__on_tcp_close);
  }
  pstC->u32InCallback++;
  if ((DM_FALSE == bWasReady) && (NULL != pfReady))
  {
    pfReady(pstC, iRc, acIp, "", (NULL != pcErrMsg) ? pcErrMsg : "connection failed", pvUser);
  }
  else if ((DM_TRUE == bWasReady) && (DM_FALSE == bWasCloseFired) && (NULL != pfClose))
  {
    pfClose(pstC, iRc, pvUser);
  }
  pstC->u32InCallback--;
  tls__conn_try_free(pstC);
}

void bf_proxy_tls_close(dm_io bf_proxy_tls_conn_st *pstConn)
{
  if (NULL == pstConn)
  {
    return;
  }
  pstConn->pfOnReady = NULL;
  pstConn->pfOnData = NULL;
  pstConn->pfOnClose = NULL;
  pstConn->bClosing = DM_TRUE;
  if (NULL != pstConn->pstDnsReq)
  {
    (void)dm_cancel((dm_req_st *)&pstConn->pstDnsReq->stReq);
    pstConn->pstDnsReq->pstConn = NULL;
    pstConn->pstDnsReq = NULL;
  }
  if ((DM_TRUE == pstConn->bTcpInit) && (DM_FALSE == pstConn->bTcpClosing))
  {
    pstConn->bTcpClosing = DM_TRUE;
    (void)dm_read_stop((dm_stream_st *)&pstConn->stTcp);
    dm_close((dm_handle_st *)&pstConn->stTcp, tls__on_tcp_close);
  }
  tls__conn_try_free(pstConn);
}

/* ==================== Raw TCP Write & mbedTLS Memory BIO ==================== */

static void tls__flush_plain_tx(dm_io bf_proxy_tls_conn_st *pstC);

static void tls__on_tcp_write_done(dm_io dm_write_st *pstReq, dm_in int iStatus)
{
  proxy_tls_write_req_st *pstW = (proxy_tls_write_req_st *)dm_req_get_data((dm_req_st *)pstReq);
  bf_proxy_tls_conn_st *pstC = NULL;

  if (NULL == pstW)
  {
    return;
  }
  pstC = pstW->pstConn;
  if (DM_TRUE == pstW->bSensitive)
  {
    dm_crypto_zero(pstW->au8Data, pstW->uLen);
  }
  dm_free_tag(pstW);
  if (NULL == pstC)
  {
    return;
  }
  pstC->iPendingWrites--;
  if ((0 != iStatus) && (DM_FALSE == pstC->bClosing))
  {
    tls__conn_fail_or_close(pstC, DM_IO, "tcp write error");
    return;
  }
  if (DM_FALSE == pstC->bClosing)
  {
    tls__flush_plain_tx(pstC);
    return;
  }
  tls__conn_try_free(pstC);
}

static int tls__tcp_write_raw(dm_io bf_proxy_tls_conn_st *pstC, dm_in const void *pvData,
                              dm_in size_t uLen, dm_in bool_t bSensitive)
{
  proxy_tls_write_req_st *pstW = NULL;
  dm_buf_st stBuf;

  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing) || (DM_FALSE == pstC->bTcpInit))
  {
    return DM_IO;
  }
  if (0u == uLen)
  {
    return DM_OK;
  }
  pstW = (proxy_tls_write_req_st *)dm_malloc_tag(sizeof(*pstW) + uLen, DM_MEM_TAG_SCENARIO);
  if (NULL == pstW)
  {
    return DM_ALLOC;
  }
  memset(pstW, 0, sizeof(*pstW));
  pstW->pstConn = pstC;
  pstW->bSensitive = bSensitive;
  pstW->uLen = uLen;
  memcpy(pstW->au8Data, pvData, uLen);
  dm_req_set_data((dm_req_st *)&pstW->stReq, pstW);
  stBuf = dm_buf_init((char *)pstW->au8Data, (unsigned int)uLen);
  pstC->iPendingWrites++;
  if (0 != dm_write(&pstW->stReq, (dm_stream_st *)&pstC->stTcp, &stBuf, 1u, tls__on_tcp_write_done))
  {
    pstC->iPendingWrites--;
    if (DM_TRUE == bSensitive)
    {
      dm_crypto_zero(pstW->au8Data, pstW->uLen);
    }
    dm_free_tag(pstW);
    return DM_IO;
  }
  return DM_OK;
}

#ifdef BF_HAS_MBEDTLS

static int tls__bio_send(dm_io void *pvCtx, dm_in const unsigned char *pu8Buf, dm_in size_t uLen)
{
  bf_proxy_tls_conn_st *pstC = (bf_proxy_tls_conn_st *)pvCtx;

  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing))
  {
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  }
  if (0u == uLen)
  {
    return 0;
  }
  if (DM_OK != tls__tcp_write_raw(pstC, pu8Buf, uLen, DM_FALSE))
  {
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  }
  return (int)uLen;
}

static int tls__bio_recv(dm_io void *pvCtx, dm_out unsigned char *pu8Buf, dm_in size_t uLen)
{
  bf_proxy_tls_conn_st *pstC = (bf_proxy_tls_conn_st *)pvCtx;
  size_t uAvail = 0u;
  size_t uTake = 0u;

  if (NULL == pstC)
  {
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  }
  uAvail = pstC->uEncLen - pstC->uEncOff;
  if (0u == uAvail)
  {
    return MBEDTLS_ERR_SSL_WANT_READ;
  }
  uTake = (uLen < uAvail) ? uLen : uAvail;
  memcpy(pu8Buf, pstC->pu8EncRx + pstC->uEncOff, uTake);
  pstC->uEncOff += uTake;
  if (pstC->uEncOff == pstC->uEncLen)
  {
    pstC->uEncOff = 0u;
    pstC->uEncLen = 0u;
  }
  return (int)uTake;
}

static int tls__enc_rx_append(dm_io bf_proxy_tls_conn_st *pstC, dm_in const uint8 *pu8Data,
                              dm_in size_t uLen)
{
  size_t uAvail = pstC->uEncLen - pstC->uEncOff;
  size_t uNeed = 0u;

  if ((pstC->uEncOff > 0u) && (uAvail > 0u))
  {
    memmove(pstC->pu8EncRx, pstC->pu8EncRx + pstC->uEncOff, uAvail);
  }
  pstC->uEncOff = 0u;
  pstC->uEncLen = uAvail;
  if (uLen > (BF_PROXY_TLS_ENC_RX_MAX - pstC->uEncLen))
  {
    return DM_OVERFLOW;
  }
  uNeed = pstC->uEncLen + uLen;
  if (uNeed > pstC->uEncCap)
  {
    size_t uNewCap = (0u == pstC->uEncCap) ? 16384u : (pstC->uEncCap * 2u);
    uint8 *pu8New = NULL;
    while (uNewCap < uNeed)
    {
      uNewCap *= 2u;
    }
    if (uNewCap > BF_PROXY_TLS_ENC_RX_MAX)
    {
      uNewCap = BF_PROXY_TLS_ENC_RX_MAX;
    }
    pu8New = (NULL == pstC->pu8EncRx) ? (uint8 *)dm_malloc_tag(uNewCap, DM_MEM_TAG_LINK_RX)
                                      : (uint8 *)dm_realloc_tag(pstC->pu8EncRx, uNewCap);
    if (NULL == pu8New)
    {
      return DM_ALLOC;
    }
    pstC->pu8EncRx = pu8New;
    pstC->uEncCap = uNewCap;
  }
  memcpy(pstC->pu8EncRx + pstC->uEncLen, pu8Data, uLen);
  pstC->uEncLen = uNeed;
  return DM_OK;
}

static void tls__flush_plain_tx(dm_io bf_proxy_tls_conn_st *pstC)
{
  if ((DM_FALSE == pstC->stUrl.bIsHttps) || (DM_FALSE == pstC->bHsDone) ||
      (0u == pstC->stPlainTx.uLen))
  {
    return;
  }
  while ((pstC->stPlainTx.uLen > 0u) && (DM_FALSE == pstC->bClosing))
  {
    int iWr = mbedtls_ssl_write(&pstC->stSsl, (const unsigned char *)pstC->stPlainTx.pcBuf,
                                pstC->stPlainTx.uLen);
    if (iWr > 0)
    {
      size_t uSent = (size_t)iWr;
      if (uSent < pstC->stPlainTx.uLen)
      {
        memmove(pstC->stPlainTx.pcBuf, pstC->stPlainTx.pcBuf + uSent, pstC->stPlainTx.uLen - uSent);
      }
      pstC->stPlainTx.uLen -= uSent;
      if ((0u == pstC->stPlainTx.uLen) && (DM_TRUE == pstC->bPlainTxSensitive))
      {
        dm_crypto_zero(pstC->stPlainTx.pcBuf, pstC->stPlainTx.uCap);
        pstC->bPlainTxSensitive = DM_FALSE;
      }
    }
    else if ((MBEDTLS_ERR_SSL_WANT_WRITE == iWr) || (MBEDTLS_ERR_SSL_WANT_READ == iWr))
    {
      return;
    }
    else
    {
      tls__conn_fail_or_close(pstC, DM_IO, "tls write failed");
      return;
    }
  }
}

static void tls__drain_plain_rx(dm_io bf_proxy_tls_conn_st *pstC)
{
  unsigned char au8Plain[BF_PROXY_TLS_PLAIN_CHUNK];

  pstC->u32InCallback++;
  while (DM_FALSE == pstC->bClosing)
  {
    int iRd = mbedtls_ssl_read(&pstC->stSsl, au8Plain, sizeof(au8Plain));
    if (iRd > 0)
    {
      if (NULL != pstC->pfOnData)
      {
        pstC->pfOnData(pstC, (const char *)au8Plain, (size_t)iRd, pstC->pvUser);
      }
      continue;
    }
    if ((MBEDTLS_ERR_SSL_WANT_READ == iRd) || (MBEDTLS_ERR_SSL_WANT_WRITE == iRd))
    {
      break;
    }
    if ((0 == iRd) || (MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY == iRd))
    {
      tls__conn_fail_or_close(pstC, DM_EOF, "tls eof");
      break;
    }
    tls__conn_fail_or_close(pstC, DM_IO, "tls read failed");
    break;
  }
  pstC->u32InCallback--;
  if (DM_TRUE == pstC->bClosing)
  {
    tls__conn_try_free(pstC);
  }
}

static void tls__drive_handshake(dm_io bf_proxy_tls_conn_st *pstC)
{
  int iRc = mbedtls_ssl_handshake(&pstC->stSsl);

  if (0 == iRc)
  {
    const char *pcVer = mbedtls_ssl_get_version(&pstC->stSsl);
    pstC->bHsDone = DM_TRUE;
    bf_str_copy(pstC->acTlsVer, sizeof(pstC->acTlsVer), (NULL != pcVer) ? pcVer : "TLS");
    if ((DM_FALSE == pstC->bReadyFired) && (NULL != pstC->pfOnReady))
    {
      bf_proxy_tls_ready_cb pfReady = pstC->pfOnReady;
      void *pvUser = pstC->pvUser;
      pstC->bReadyFired = DM_TRUE;
      pstC->u32InCallback++;
      pfReady(pstC, DM_OK, pstC->acResolvedIp, pstC->acTlsVer, "", pvUser);
      pstC->u32InCallback--;
      if (DM_TRUE == pstC->bClosing)
      {
        tls__conn_try_free(pstC);
        return;
      }
    }
    if (DM_FALSE == pstC->bClosing)
    {
      tls__flush_plain_tx(pstC);
    }
    if (DM_FALSE == pstC->bClosing)
    {
      tls__drain_plain_rx(pstC);
    }
    return;
  }
  if ((MBEDTLS_ERR_SSL_WANT_READ == iRc) || (MBEDTLS_ERR_SSL_WANT_WRITE == iRc))
  {
    return;
  }
  {
    char acErr[192];
    memset(acErr, 0, sizeof(acErr));
    mbedtls_strerror(iRc, acErr, sizeof(acErr));
    tls__conn_fail_or_close(pstC, DM_IO, ('\0' != acErr[0]) ? acErr : "tls handshake failed");
  }
}

static int tls__start_ssl_client(dm_io bf_proxy_tls_conn_st *pstC)
{
  bool_t bPermitOptional = DM_FALSE;
  int iRc = 0;

  if (DM_OK != tls__global_ensure_init())
  {
    tls__conn_fail_or_close(pstC, DM_IO, "tls global init failed");
    return DM_IO;
  }
  if ((DM_TRUE == pstC->bAllowSelfSigned) &&
      (DM_TRUE == bf_proxy_host_is_lan_private(pstC->stUrl.acHost,
                                               (const struct sockaddr *)&pstC->stResolvedAddr)))
  {
    bPermitOptional = DM_TRUE;
  }
  if ((DM_FALSE == bPermitOptional) && (DM_FALSE == g_stTlsGlobal.bHasCa))
  {
    tls__conn_fail_or_close(pstC, DM_IO, "no CA bundle loaded");
    return DM_IO;
  }

  mbedtls_ssl_config_init(&pstC->stConf);
  mbedtls_ssl_init(&pstC->stSsl);
  pstC->bSslInit = DM_TRUE;

  iRc = mbedtls_ssl_config_defaults(&pstC->stConf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
  if (0 != iRc)
  {
    tls__conn_fail_or_close(pstC, DM_IO, "tls config defaults failed");
    return DM_IO;
  }
  mbedtls_ssl_conf_min_tls_version(&pstC->stConf, MBEDTLS_SSL_VERSION_TLS1_2);
  mbedtls_ssl_conf_max_tls_version(&pstC->stConf, MBEDTLS_SSL_VERSION_TLS1_3);
  mbedtls_ssl_conf_rng(&pstC->stConf, mbedtls_ctr_drbg_random, &g_stTlsGlobal.stDrbg);
  if (DM_TRUE == g_stTlsGlobal.bHasCa)
  {
    mbedtls_ssl_conf_ca_chain(&pstC->stConf, &g_stTlsGlobal.stCaChain, NULL);
  }
  mbedtls_ssl_conf_authmode(&pstC->stConf, (DM_TRUE == bPermitOptional)
                                               ? MBEDTLS_SSL_VERIFY_OPTIONAL
                                               : MBEDTLS_SSL_VERIFY_REQUIRED);
  if ((0 != mbedtls_ssl_setup(&pstC->stSsl, &pstC->stConf)) ||
      (0 != mbedtls_ssl_set_hostname(&pstC->stSsl, pstC->stUrl.acHost)))
  {
    tls__conn_fail_or_close(pstC, DM_IO, "tls setup/sni failed");
    return DM_IO;
  }
  mbedtls_ssl_set_bio(&pstC->stSsl, pstC, tls__bio_send, tls__bio_recv, NULL);
  tls__drive_handshake(pstC);
  return DM_OK;
}

#else

static void tls__flush_plain_tx(dm_io bf_proxy_tls_conn_st *pstC)
{
  (void)pstC;
}

#endif /* BF_HAS_MBEDTLS */

/* ==================== TCP Read / Connect & Async DNS ==================== */

static void tls__on_tcp_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstBuf)
{
  size_t uSz = (uSug > 16384u) ? 16384u : ((uSug < 4096u) ? 4096u : uSug);
  (void)pstH;
  pstBuf->base = (char *)dm_malloc_tag(uSz, DM_MEM_TAG_SCENARIO);
  pstBuf->len = (NULL != pstBuf->base) ? (uint32)uSz : 0u;
}

static void tls__on_tcp_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                             dm_in const dm_buf_st *pstBuf)
{
  bf_proxy_tls_conn_st *pstC = (bf_proxy_tls_conn_st *)dm_handle_get_data((dm_handle_st *)pstS);

  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing))
  {
    if (NULL != pstBuf->base)
    {
      dm_free_tag(pstBuf->base);
    }
    return;
  }
  if (nRead < 0)
  {
    if (NULL != pstBuf->base)
    {
      dm_free_tag(pstBuf->base);
    }
    tls__conn_fail_or_close(pstC, (DM_EOF == nRead) ? DM_EOF : DM_IO, "upstream eof/reset");
    return;
  }
  if (0 == nRead)
  {
    if (NULL != pstBuf->base)
    {
      dm_free_tag(pstBuf->base);
    }
    return;
  }

#ifdef BF_HAS_MBEDTLS
  if (DM_TRUE == pstC->stUrl.bIsHttps)
  {
    int iRc = tls__enc_rx_append(pstC, (const uint8 *)pstBuf->base, (size_t)nRead);
    dm_free_tag(pstBuf->base);
    if (DM_OK != iRc)
    {
      tls__conn_fail_or_close(pstC, iRc, "tls rx overflow");
      return;
    }
    if (DM_FALSE == pstC->bHsDone)
    {
      tls__drive_handshake(pstC);
    }
    else
    {
      tls__drain_plain_rx(pstC);
    }
    return;
  }
#endif

  if (NULL != pstC->pfOnData)
  {
    pstC->u32InCallback++;
    pstC->pfOnData(pstC, pstBuf->base, (size_t)nRead, pstC->pvUser);
    pstC->u32InCallback--;
  }
  dm_free_tag(pstBuf->base);
  if (DM_TRUE == pstC->bClosing)
  {
    tls__conn_try_free(pstC);
  }
}

static void tls__on_tcp_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  bf_proxy_tls_conn_st *pstC = (bf_proxy_tls_conn_st *)dm_req_get_data((dm_req_st *)pstReq);

  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing))
  {
    return;
  }
  if (0 != iStatus)
  {
    tls__conn_fail_or_close(pstC, DM_IO, "tcp connect failed");
    return;
  }
  if (0 != dm_read_start((dm_stream_st *)&pstC->stTcp, tls__on_tcp_alloc, tls__on_tcp_read))
  {
    tls__conn_fail_or_close(pstC, DM_IO, "tcp read_start failed");
    return;
  }
  if (DM_TRUE == pstC->stUrl.bIsHttps)
  {
#ifdef BF_HAS_MBEDTLS
    (void)tls__start_ssl_client(pstC);
#else
    tls__conn_fail_or_close(pstC, DM_UNSUPPORTED, "mbedtls disabled");
#endif
    return;
  }
  if ((DM_FALSE == pstC->bReadyFired) && (NULL != pstC->pfOnReady))
  {
    bf_proxy_tls_ready_cb pfReady = pstC->pfOnReady;
    void *pvUser = pstC->pvUser;
    pstC->bReadyFired = DM_TRUE;
    pstC->u32InCallback++;
    pfReady(pstC, DM_OK, pstC->acResolvedIp, "", "", pvUser);
    pstC->u32InCallback--;
    if (DM_TRUE == pstC->bClosing)
    {
      tls__conn_try_free(pstC);
    }
  }
}

static bool_t tls__connect_addr(dm_io bf_proxy_tls_conn_st *pstC,
                                dm_in const struct sockaddr *pstSa, dm_in const char *pcIpStr,
                                dm_in bool_t bSyncDial)
{
  if (AF_INET == pstSa->sa_family)
  {
    memcpy(&pstC->stResolvedAddr, pstSa, sizeof(struct sockaddr_in));
  }
  else if (AF_INET6 == pstSa->sa_family)
  {
    memcpy(&pstC->stResolvedAddr, pstSa, sizeof(struct sockaddr_in6));
  }
  bf_str_copy(pstC->acResolvedIp, sizeof(pstC->acResolvedIp), pcIpStr);

  if (0 != dm_tcp_init(dm_default_loop(), &pstC->stTcp))
  {
    if (DM_TRUE == bSyncDial)
    {
      bf_proxy_tls_close(pstC);
    }
    else
    {
      tls__conn_fail_or_close(pstC, DM_IO, "tcp init failed");
    }
    return DM_FALSE;
  }
  pstC->bTcpInit = DM_TRUE;
  pstC->bTcpClosing = DM_FALSE;
  dm_handle_set_data((dm_handle_st *)&pstC->stTcp, pstC);
  dm_req_set_data((dm_req_st *)&pstC->stConnReq, pstC);
  if (0 != dm_tcp_connect(&pstC->stConnReq, &pstC->stTcp, pstSa, tls__on_tcp_connect))
  {
    if (DM_TRUE == bSyncDial)
    {
      bf_proxy_tls_close(pstC);
    }
    else
    {
      tls__conn_fail_or_close(pstC, DM_IO, "tcp connect start failed");
    }
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void tls__dns_cache_put(dm_in const char *pcHost, dm_in const struct sockaddr *pstSa,
                               dm_in const char *pcIpStr)
{
  int64 i64Now = bf_now_mono_ms();
  uint32 u32I = 0u;
  uint32 u32Slot = 0u;
  int64 i64Oldest = 0;

  for (u32I = 0u; u32I < BF_PROXY_DNS_CACHE_MAX; u32I++)
  {
    if ((DM_TRUE == g_astDnsCache[u32I].bUsed) &&
        (0 == bf__proxy_strcasecmp(g_astDnsCache[u32I].acHost, pcHost)))
    {
      u32Slot = u32I;
      break;
    }
    if (DM_FALSE == g_astDnsCache[u32I].bUsed)
    {
      u32Slot = u32I;
      break;
    }
    if ((0u == u32I) || (g_astDnsCache[u32I].i64ExpireMonoMs < i64Oldest))
    {
      i64Oldest = g_astDnsCache[u32I].i64ExpireMonoMs;
      u32Slot = u32I;
    }
  }
  memset(&g_astDnsCache[u32Slot], 0, sizeof(g_astDnsCache[u32Slot]));
  g_astDnsCache[u32Slot].bUsed = DM_TRUE;
  bf_str_copy(g_astDnsCache[u32Slot].acHost, sizeof(g_astDnsCache[u32Slot].acHost), pcHost);
  g_astDnsCache[u32Slot].i64ExpireMonoMs = i64Now + BF_PROXY_DNS_TTL_MS;
  g_astDnsCache[u32Slot].iFamily = pstSa->sa_family;
  if (AF_INET == pstSa->sa_family)
  {
    memcpy(&g_astDnsCache[u32Slot].stAddr, pstSa, sizeof(struct sockaddr_in));
  }
  else if (AF_INET6 == pstSa->sa_family)
  {
    memcpy(&g_astDnsCache[u32Slot].stAddr, pstSa, sizeof(struct sockaddr_in6));
  }
  bf_str_copy(g_astDnsCache[u32Slot].acIpStr, sizeof(g_astDnsCache[u32Slot].acIpStr), pcIpStr);
}

static bool_t tls__dns_cache_get(dm_in const char *pcHost, dm_in uint16 u16Port,
                                 dm_out struct sockaddr_storage *pstOut, dm_out char *pcIpOut,
                                 dm_in size_t uIpCap)
{
  int64 i64Now = bf_now_mono_ms();
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_PROXY_DNS_CACHE_MAX; u32I++)
  {
    proxy_dns_cache_ent_st *pstE = &g_astDnsCache[u32I];
    if ((DM_FALSE == pstE->bUsed) || (0 != bf__proxy_strcasecmp(pstE->acHost, pcHost)))
    {
      continue;
    }
    if (i64Now >= pstE->i64ExpireMonoMs)
    {
      pstE->bUsed = DM_FALSE;
      return DM_FALSE;
    }
    *pstOut = pstE->stAddr;
    if (AF_INET == pstE->iFamily)
    {
      struct sockaddr_in *pstIn4 = (struct sockaddr_in *)pstOut;
      dm_frame_wr16((uint8 *)&pstIn4->sin_port, u16Port);
    }
    else if (AF_INET6 == pstE->iFamily)
    {
      struct sockaddr_in6 *pstIn6 = (struct sockaddr_in6 *)pstOut;
      dm_frame_wr16((uint8 *)&pstIn6->sin6_port, u16Port);
    }
    bf_str_copy(pcIpOut, uIpCap, pstE->acIpStr);
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void tls__on_gai_done(dm_io dm_getaddrinfo_st *pstReq, dm_in int iStatus,
                             dm_in struct addrinfo *pstRes)
{
  proxy_dns_req_st *pstDns = (proxy_dns_req_st *)dm_req_get_data((dm_req_st *)pstReq);
  bf_proxy_tls_conn_st *pstC = (NULL != pstDns) ? pstDns->pstConn : NULL;
  const struct addrinfo *pstPick = NULL;
  const struct addrinfo *pstCur = pstRes;
  char acIp[64];

  if (g_u32PendingDnsReqs > 0u)
  {
    g_u32PendingDnsReqs--;
  }
  if ((NULL == pstDns) || (pstDns->u32Epoch != g_u32TlsEpoch))
  {
    if (NULL != pstRes)
    {
      dm_freeaddrinfo(pstRes);
    }
    if (NULL != pstDns)
    {
      dm_free_tag(pstDns);
    }
    return;
  }
  if (NULL != pstC)
  {
    pstC->pstDnsReq = NULL;
  }
  if ((NULL == pstC) || (DM_TRUE == pstC->bClosing))
  {
    if (NULL != pstRes)
    {
      dm_freeaddrinfo(pstRes);
    }
    dm_free_tag(pstDns);
    return;
  }
  if ((0 != iStatus) || (NULL == pstRes))
  {
    if (NULL != pstRes)
    {
      dm_freeaddrinfo(pstRes);
    }
    dm_free_tag(pstDns);
    tls__conn_fail_or_close(pstC, DM_IO, "dns resolve failed");
    return;
  }

  while (NULL != pstCur)
  {
    if (AF_INET == pstCur->ai_family)
    {
      pstPick = pstCur;
      break;
    }
    if ((NULL == pstPick) && (AF_INET6 == pstCur->ai_family))
    {
      pstPick = pstCur;
    }
    pstCur = pstCur->ai_next;
  }
  if (NULL == pstPick)
  {
    dm_freeaddrinfo(pstRes);
    dm_free_tag(pstDns);
    tls__conn_fail_or_close(pstC, DM_IO, "no supported dns address");
    return;
  }

  memset(acIp, 0, sizeof(acIp));
  if (AF_INET == pstPick->ai_family)
  {
    const struct sockaddr_in *pstIn4 = (const struct sockaddr_in *)pstPick->ai_addr;
    (void)dm_inet_ntop(AF_INET, &pstIn4->sin_addr, acIp, sizeof(acIp));
  }
  else if (AF_INET6 == pstPick->ai_family)
  {
    const struct sockaddr_in6 *pstIn6 = (const struct sockaddr_in6 *)pstPick->ai_addr;
    (void)dm_inet_ntop(AF_INET6, &pstIn6->sin6_addr, acIp, sizeof(acIp));
  }
  tls__dns_cache_put(pstDns->acHost, pstPick->ai_addr, acIp);
  (void)tls__connect_addr(pstC, pstPick->ai_addr, acIp, DM_FALSE);
  dm_freeaddrinfo(pstRes);
  dm_free_tag(pstDns);
}

bf_proxy_tls_conn_st *bf_proxy_tls_dial(dm_in const bf_proxy_url_parts_st *pstUrl,
                                        dm_in bool_t bAllowSelfSigned,
                                        dm_in bf_proxy_tls_ready_cb pfOnReady,
                                        dm_in bf_proxy_tls_data_cb pfOnData,
                                        dm_in bf_proxy_tls_close_cb pfOnClose, dm_io void *pvUser)
{
  bf_proxy_tls_conn_st *pstC = NULL;
  struct sockaddr_storage stSa;
  struct sockaddr_in *pstIn4 = (struct sockaddr_in *)&stSa;
  struct sockaddr_in6 *pstIn6 = (struct sockaddr_in6 *)&stSa;
  char acIp[64];

  if ((NULL == pstUrl) || ('\0' == pstUrl->acHost[0]))
  {
    return NULL;
  }
  pstC = (bf_proxy_tls_conn_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    return NULL;
  }
  pstC->stUrl = *pstUrl;
  pstC->bAllowSelfSigned = bAllowSelfSigned;
  pstC->pfOnReady = pfOnReady;
  pstC->pfOnData = pfOnData;
  pstC->pfOnClose = pfOnClose;
  pstC->pvUser = pvUser;
#ifdef BF_HAS_MBEDTLS
  (void)bf_jbuf_init(&pstC->stPlainTx, 0u, DM_MEM_TAG_SCENARIO);
#endif
  pstC->pstNext = g_pstActiveTlsConns;
  if (NULL != g_pstActiveTlsConns)
  {
    g_pstActiveTlsConns->pstPrev = pstC;
  }
  g_pstActiveTlsConns = pstC;
  g_u32ActiveTlsConns++;

  memset(&stSa, 0, sizeof(stSa));
  if (0 == dm_ip4_addr(pstUrl->acHost, (int)pstUrl->u16Port, pstIn4))
  {
    return (DM_TRUE ==
            tls__connect_addr(pstC, (const struct sockaddr *)pstIn4, pstUrl->acHost, DM_TRUE))
               ? pstC
               : NULL;
  }
  if (0 == dm_ip6_addr(pstUrl->acHost, (int)pstUrl->u16Port, pstIn6))
  {
    return (DM_TRUE ==
            tls__connect_addr(pstC, (const struct sockaddr *)pstIn6, pstUrl->acHost, DM_TRUE))
               ? pstC
               : NULL;
  }
  memset(acIp, 0, sizeof(acIp));
  if (DM_TRUE == tls__dns_cache_get(pstUrl->acHost, pstUrl->u16Port, &stSa, acIp, sizeof(acIp)))
  {
    return (DM_TRUE == tls__connect_addr(pstC, (const struct sockaddr *)&stSa, acIp, DM_TRUE))
               ? pstC
               : NULL;
  }

  {
    proxy_dns_req_st *pstDns =
        (proxy_dns_req_st *)dm_calloc_tag(1u, sizeof(*pstDns), DM_MEM_TAG_SCENARIO);
    struct addrinfo stHints;
    char acPort[16];

    if (NULL == pstDns)
    {
      bf_proxy_tls_close(pstC);
      return NULL;
    }
    pstDns->u32Epoch = g_u32TlsEpoch;
    pstDns->pstConn = pstC;
    bf_str_copy(pstDns->acHost, sizeof(pstDns->acHost), pstUrl->acHost);
    pstDns->u16Port = pstUrl->u16Port;
    dm_req_set_data((dm_req_st *)&pstDns->stReq, pstDns);
    memset(&stHints, 0, sizeof(stHints));
    stHints.ai_family = AF_UNSPEC;
    stHints.ai_socktype = SOCK_STREAM;
    (void)snprintf(acPort, sizeof(acPort), "%u", (unsigned)pstUrl->u16Port);

    pstC->pstDnsReq = pstDns;
    g_u32PendingDnsReqs++;
    if (0 != dm_getaddrinfo(dm_default_loop(), &pstDns->stReq, tls__on_gai_done, pstUrl->acHost,
                            acPort, &stHints))
    {
      g_u32PendingDnsReqs--;
      pstC->pstDnsReq = NULL;
      dm_free_tag(pstDns);
      bf_proxy_tls_close(pstC);
      return NULL;
    }
  }
  return pstC;
}

int bf_proxy_tls_write(dm_io bf_proxy_tls_conn_st *pstConn, dm_in const void *pvData,
                       dm_in size_t uLen, dm_in bool_t bSensitive)
{
  if ((NULL == pstConn) || (DM_TRUE == pstConn->bClosing))
  {
    return DM_IO;
  }
  if (0u == uLen)
  {
    return DM_OK;
  }
#ifdef BF_HAS_MBEDTLS
  if (DM_TRUE == pstConn->stUrl.bIsHttps)
  {
    if (DM_OK != bf_jbuf_append_n(&pstConn->stPlainTx, (const char *)pvData, uLen))
    {
      return DM_ALLOC;
    }
    if (DM_TRUE == bSensitive)
    {
      pstConn->bPlainTxSensitive = DM_TRUE;
    }
    pstConn->u32InCallback++;
    tls__flush_plain_tx(pstConn);
    {
      bool_t bClosed = pstConn->bClosing;
      pstConn->u32InCallback--;
      if (DM_TRUE == bClosed)
      {
        tls__conn_try_free(pstConn);
        return DM_IO;
      }
    }
    return DM_OK;
  }
#endif
  return tls__tcp_write_raw(pstConn, pvData, uLen, bSensitive);
}

void bf__proxy_tls_global_fini(void)
{
  bf_proxy_tls_conn_st *pstCur = g_pstActiveTlsConns;
  uint32 u32Spin = 0u;

  g_u32TlsEpoch++;
  while (NULL != pstCur)
  {
    bf_proxy_tls_conn_st *pstNext = pstCur->pstNext;
    bf_proxy_tls_close(pstCur);
    pstCur = pstNext;
  }
  for (u32Spin = 0u; (u32Spin < 512u) && ((g_u32ActiveTlsConns > 0u) || (g_u32PendingDnsReqs > 0u));
       u32Spin++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if ((g_u32ActiveTlsConns > 0u) || (g_u32PendingDnsReqs > 0u))
    {
      dm_sleep(2u);
    }
  }
  memset(g_astDnsCache, 0, sizeof(g_astDnsCache));
#ifdef BF_HAS_MBEDTLS
  if (DM_TRUE == g_stTlsGlobal.bInited)
  {
    mbedtls_x509_crt_free(&g_stTlsGlobal.stCaChain);
    mbedtls_ctr_drbg_free(&g_stTlsGlobal.stDrbg);
    mbedtls_entropy_free(&g_stTlsGlobal.stEntropy);
    memset(&g_stTlsGlobal, 0, sizeof(g_stTlsGlobal));
  }
#endif
}
