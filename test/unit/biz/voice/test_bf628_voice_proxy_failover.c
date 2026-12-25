/**
 ******************************************************************************
 * @file    test_bf628_voice_proxy_failover.c
 * @brief   BF-628 跨机语音 ASR 代理、M3 非敏感同步、0x04 Vault 复制、HTTP 状态分级
 *          故障转移与 BF-658 DFX 锚点全场景单测（S1..S6 + P1-2 + P2-2 + P2-3 + 0B 泄漏）：
 *          - S1: 本机直连 127.0.0.1 ASR（0 M3
 * 跳，executed_on_device_id=本机，failover_used=false）；
 *          - S2: 从机代理 5722/5723 至远端 GPU 主机 + 单次 proxy_device_id 覆盖；
 *          - S3: 0x04 Vault 密文复制（_bf_vault_replica）、acVaultRefID 落盘与默认 ref 回退、
 *                反环（0 二次广播）与 clear_api_key 清除；
 *          - S4: auto_failover 离线跳过与 5xx/DM_IO 跨机切备（5722+5723 均覆盖）vs
 *                401/403/400/413/422/429 语义错误零切换（严格不打备机，保留 http_status）；
 *          - S5: pinned 离线立即快败 BF_CLUSTER_E_DEVICE_OFFLINE（含 failed_device_id +
 *                proxy_candidates[]）；
 *          - S6: M3 voice_asr_cfg 严格非敏感序列化/LWW 合入/摘要对账（零密钥字段，保留本机
 * Vault）；
 *          - 960 KiB 远端单帧超限 DM_OVERFLOW 护栏；
 *          - BF-658 DFX 限频锚点（VOICE/4/ASR_FAILOVER, VOICE/3/ASR_FAIL, VOICE/6/ASR_DONE，
 *            0 音频/0 转写文本/0 API Key 泄漏）。
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "api/local_rpc/bf_rpc_proxy_voice.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/voice/bf_biz_voice_asr.h"
#include "biz/voice/bf_biz_voice_priv.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);
extern void bf_dfx_log_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);

#define T628_CHECK(cond)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define T628_EQ(a, b)                                                                              \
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

typedef struct t628_race_ctx
{
  volatile int iStop;
  int64 i64BaseMs;
  uint32 u32Iters;
} t628_race_ctx_st;

static void t628__race_sync_worker(void *pvArg)
{
  t628_race_ctx_st *pstC = (t628_race_ctx_st *)pvArg;
  uint32 u32I = 0u;

  for (u32I = 0u; (u32I < pstC->u32Iters) && (0 == pstC->iStop); u32I++)
  {
    bf_voice_asr_cfg_st stRem;
    bool_t bApplied = DM_FALSE;
    memset(&stRem, 0, sizeof(stRem));
    stRem.bEnabled = DM_FALSE;
    bf_str_copy(stRem.acMode, sizeof(stRem.acMode), "cloud");
    bf_str_copy(stRem.acEndpointUrl, sizeof(stRem.acEndpointUrl),
                (0u == (u32I & 1u)) ? "ftp://race-invalid-a.local" : "ftp://race-invalid-b.local");
    bf_str_copy(stRem.acModel, sizeof(stRem.acModel),
                (0u == (u32I & 1u)) ? "whisper-race-a" : "whisper-race-b");
    bf_str_copy(stRem.acLanguage, sizeof(stRem.acLanguage), (0u == (u32I & 1u)) ? "zh" : "en");
    bf_str_copy(stRem.acProxyPolicy, sizeof(stRem.acProxyPolicy), "auto_failover");
    stRem.u32TimeoutMs = (0u == (u32I & 1u)) ? 5000u : 8000u;
    stRem.i64UpdatedMs = pstC->i64BaseMs + (int64)(u32I + 1u);
    (void)bf_voice__cfg_apply_remote_sync(&stRem, &bApplied);
  }
}

static void t628__noop_test_cb(dm_in int iRc, dm_in const bf_voice_asr_test_res_st *pstRes,
                               dm_io void *pvUser)
{
  (void)iRc;
  (void)pstRes;
  (void)pvUser;
}

static void t628__noop_tr_cb(dm_in int iRc, dm_in const bf_voice_asr_transcribe_res_st *pstRes,
                             dm_io void *pvUser)
{
  (void)iRc;
  (void)pstRes;
  (void)pvUser;
}

typedef struct t628_rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[8192];
} t628_rpc_cap_st;

typedef struct t628_peer_rule
{
  char acPeerID[64];
  int iReplyRc;
  char acReplyJson[512];
  uint32 u32HitCount;
  uint32 u32ReplicaHitCount;
  uint8 u8ReplicaFlags;
  uint32 u32LastLinkID;
  char acReplicaBody[512];
} t628_peer_rule_st;

typedef struct t628_dfx_cap
{
  uint32 u32FailoverCnt;
  uint32 u32FailCnt;
  uint32 u32DoneCnt;
  bool_t bSawSuppressed;
  bool_t bSawLeak;
} t628_dfx_cap_st;

typedef struct t628_mock_http_srv
{
  dm_tcp_st stListen;
  uint16 u16Port;
  const char *pcRespRaw;
  bool_t bSawAuthHeader;
} t628_mock_http_srv_st;

typedef struct t628_mock_http_conn
{
  dm_tcp_st stTcp;
  dm_write_st stWr;
  t628_mock_http_srv_st *pstSrv;
  char acRx[4096];
  size_t uRxLen;
  bool_t bSent;
} t628_mock_http_conn_st;

static t628_peer_rule_st g_astRules[8];
static uint32 g_u32RuleCnt = 0u;
static uint32 g_u32TotalTx = 0u;
static t628_dfx_cap_st g_stDfx;

static uint32 t628__get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void t628__put_u32_be(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static void t628__dfx_sink(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                           dm_io void *pvUser)
{
  (void)eLevel;
  (void)pvUser;
  if (NULL == pcLine)
  {
    return;
  }
  if (NULL != strstr(pcLine, "VOICE/4/ASR_FAILOVER"))
  {
    g_stDfx.u32FailoverCnt++;
  }
  if (NULL != strstr(pcLine, "VOICE/3/ASR_FAIL"))
  {
    g_stDfx.u32FailCnt++;
  }
  if (NULL != strstr(pcLine, "VOICE/6/ASR_DONE"))
  {
    g_stDfx.u32DoneCnt++;
  }
  if (NULL != strstr(pcLine, "suppressed="))
  {
    g_stDfx.bSawSuppressed = DM_TRUE;
  }
  if ((NULL != strstr(pcLine, "sk-bf628-secret")) ||
      (NULL != strstr(pcLine, "PRIVATE_TRANSCRIPT_SECRET")) || (NULL != strstr(pcLine, "UklGR")))
  {
    g_stDfx.bSawLeak = DM_TRUE;
  }
}

static void t628__on_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                              dm_io void *pvUser)
{
  t628_rpc_cap_st *pstC = (t628_rpc_cap_st *)pvUser;
  size_t uCopy = uRespLen;

  pstC->iRc = iRc;
  if (uCopy >= sizeof(pstC->acJson))
  {
    uCopy = sizeof(pstC->acJson) - 1u;
  }
  if ((NULL != pcRespJson) && (uCopy > 0u))
  {
    memcpy(pstC->acJson, pcRespJson, uCopy);
  }
  pstC->acJson[uCopy] = '\0';
  pstC->bDone = DM_TRUE;
}

static void t628__drain(void)
{
  int iI = 0;
  for (iI = 0; iI < 12; iI++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void t628__wait_done(dm_in const t628_rpc_cap_st *pstC)
{
  int iLim = 0;
  while ((DM_FALSE == pstC->bDone) && (iLim < 3000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  T628_CHECK(DM_TRUE == pstC->bDone);
}

static t628_peer_rule_st *t628__rule_set(dm_in const char *pcPeer, dm_in int iRc,
                                         dm_in const char *pcJson)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < g_u32RuleCnt; u32I++)
  {
    if (0 == strcmp(g_astRules[u32I].acPeerID, pcPeer))
    {
      g_astRules[u32I].iReplyRc = iRc;
      bf_str_copy(g_astRules[u32I].acReplyJson, sizeof(g_astRules[u32I].acReplyJson), pcJson);
      g_astRules[u32I].u32HitCount = 0u;
      g_astRules[u32I].u32ReplicaHitCount = 0u;
      g_astRules[u32I].u8ReplicaFlags = 0u;
      g_astRules[u32I].u32LastLinkID = 0u;
      g_astRules[u32I].acReplicaBody[0] = '\0';
      return &g_astRules[u32I];
    }
  }
  T628_CHECK(g_u32RuleCnt < 8u);
  memset(&g_astRules[g_u32RuleCnt], 0, sizeof(g_astRules[0]));
  bf_str_copy(g_astRules[g_u32RuleCnt].acPeerID, sizeof(g_astRules[0].acPeerID), pcPeer);
  g_astRules[g_u32RuleCnt].iReplyRc = iRc;
  bf_str_copy(g_astRules[g_u32RuleCnt].acReplyJson, sizeof(g_astRules[0].acReplyJson), pcJson);
  return &g_astRules[g_u32RuleCnt++];
}

static int t628__mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                              dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  uint32 u32ReqID = 0u;
  uint32 u32LinkID = 0u;
  uint32 u32Off = 0u;
  uint32 u32I = 0u;
  t628_peer_rule_st *pstR = NULL;

  (void)pvUser;
  if ((BF_CHAN_ID_RPC != u8ChanID) || (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
  {
    return DM_OK;
  }
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  if ((BF_SYNC_RPC_OP_REQ != stHead.u.stNotify.u16TopicID) || (u32PayLen < 10u))
  {
    return DM_OK;
  }
  u32ReqID = t628__get_u32_be(pu8Pay);
  u32LinkID = t628__get_u32_be(pu8Pay + 4u);
  u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
  if (u32Off > u32PayLen)
  {
    return DM_OK;
  }

  g_u32TotalTx++;
  for (u32I = 0u; u32I < g_u32RuleCnt; u32I++)
  {
    if (0 == strcmp(g_astRules[u32I].acPeerID, pcPeerID))
    {
      pstR = &g_astRules[u32I];
      break;
    }
  }
  if (NULL != pstR)
  {
    size_t uBodyLen = (size_t)(u32PayLen - u32Off);
    pstR->u32LastLinkID = u32LinkID;
    if (BF_RPC_VOICE_ASR_CONFIG_SET == u32LinkID)
    {
      size_t uCopy = (uBodyLen < (sizeof(pstR->acReplicaBody) - 1u))
                         ? uBodyLen
                         : (sizeof(pstR->acReplicaBody) - 1u);
      pstR->u32ReplicaHitCount++;
      pstR->u8ReplicaFlags = stHead.u8Flag;
      memcpy(pstR->acReplicaBody, pu8Pay + u32Off, uCopy);
      pstR->acReplicaBody[uCopy] = '\0';
    }
    else if (BF_RPC_VOICE_ASR_CONFIG_GET != u32LinkID)
    {
      pstR->u32HitCount++;
    }

    /* Reply to 5720 capability probe with ready+has_api_key unless overridden */
    {
      const char *pcDst = g_stLocalRpc.acLocalDeviceID;
      const char *pcPay = (BF_RPC_VOICE_ASR_CONFIG_GET == u32LinkID)
                              ? "{\"ok\":true,\"has_api_key\":true,\"local_asr_ready\":true}"
                              : pstR->acReplyJson;
      int iUseRc = (BF_RPC_VOICE_ASR_CONFIG_GET == u32LinkID) ? DM_OK : pstR->iReplyRc;
      size_t uSL = strlen(pcPeerID);
      size_t uDL = strlen(pcDst);
      size_t uRL = strlen(pcPay);
      uint8 au8Resp[1024];
      uint32 u32RespLen = (uint32)(10u + uSL + uDL + uRL);

      t628__put_u32_be(au8Resp, u32ReqID);
      t628__put_u32_be(au8Resp + 4u, (uint32)iUseRc);
      au8Resp[8] = (uint8)uSL;
      au8Resp[9] = (uint8)uDL;
      memcpy(au8Resp + 10u, pcPeerID, uSL);
      memcpy(au8Resp + 10u + uSL, pcDst, uDL);
      memcpy(au8Resp + 10u + uSL + uDL, pcPay, uRL);
      sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, au8Resp, u32RespLen);
    }
  }
  return DM_OK;
}

/* ======================== 本机 127.0.0.1 Mock ASR HTTP Server ======================== */

static void t628__http_on_alloc(dm_handle_st *pstH, size_t uSug, dm_buf_st *pstBuf)
{
  (void)pstH;
  (void)uSug;
  pstBuf->base = (char *)dm_malloc_tag(2048u, DM_MEM_TAG_SCENARIO);
  pstBuf->len = (NULL != pstBuf->base) ? 2048u : 0u;
}

static void t628__http_on_close(dm_handle_st *pstH)
{
  t628_mock_http_conn_st *pstC = (t628_mock_http_conn_st *)dm_handle_get_data(pstH);
  dm_free_tag(pstC);
}

static void t628__http_on_write(dm_write_st *pstReq, int iStatus)
{
  t628_mock_http_conn_st *pstC = (t628_mock_http_conn_st *)dm_req_get_data((dm_req_st *)pstReq);
  (void)iStatus;
  dm_close((dm_handle_st *)&pstC->stTcp, t628__http_on_close);
}

static void t628__http_on_read(dm_stream_st *pstS, ssize_t nRead, const dm_buf_st *pstBuf)
{
  t628_mock_http_conn_st *pstC = (t628_mock_http_conn_st *)dm_handle_get_data((dm_handle_st *)pstS);
  if (nRead > 0)
  {
    size_t uRem = (sizeof(pstC->acRx) - 1u) - pstC->uRxLen;
    size_t uCopy = ((size_t)nRead < uRem) ? (size_t)nRead : uRem;
    if (uCopy > 0u)
    {
      memcpy(pstC->acRx + pstC->uRxLen, pstBuf->base, uCopy);
      pstC->uRxLen += uCopy;
      pstC->acRx[pstC->uRxLen] = '\0';
    }
    if (NULL != strstr(pstC->acRx, "Authorization: Bearer sk-bf628-secret"))
    {
      pstC->pstSrv->bSawAuthHeader = DM_TRUE;
    }
    if ((DM_FALSE == pstC->bSent) && (NULL != strstr(pstC->acRx, "\r\n\r\n")))
    {
      dm_buf_st stW;
      pstC->bSent = DM_TRUE;
      stW.base = (char *)pstC->pstSrv->pcRespRaw;
      stW.len = strlen(pstC->pstSrv->pcRespRaw);
      dm_req_set_data((dm_req_st *)&pstC->stWr, pstC);
      (void)dm_write(&pstC->stWr, pstS, &stW, 1u, t628__http_on_write);
    }
  }
  else if (nRead < 0)
  {
    if (DM_FALSE == pstC->bSent)
    {
      dm_close((dm_handle_st *)&pstC->stTcp, t628__http_on_close);
    }
  }
  if (NULL != pstBuf->base)
  {
    dm_free_tag(pstBuf->base);
  }
}

static void t628__http_on_conn(dm_stream_st *pstListen, int iStatus)
{
  t628_mock_http_srv_st *pstSrv =
      (t628_mock_http_srv_st *)dm_handle_get_data((dm_handle_st *)pstListen);
  t628_mock_http_conn_st *pstC = NULL;

  if (iStatus < 0)
  {
    return;
  }
  pstC = (t628_mock_http_conn_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  T628_CHECK(NULL != pstC);
  pstC->pstSrv = pstSrv;
  T628_EQ(dm_tcp_init(dm_default_loop(), &pstC->stTcp), 0);
  dm_handle_set_data((dm_handle_st *)&pstC->stTcp, pstC);
  T628_EQ(dm_accept(pstListen, (dm_stream_st *)&pstC->stTcp), 0);
  T628_EQ(dm_read_start((dm_stream_st *)&pstC->stTcp, t628__http_on_alloc, t628__http_on_read), 0);
}

static void t628__start_mock_http(dm_out t628_mock_http_srv_st *pstSrv)
{
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iNameLen = (int)sizeof(stBound);

  memset(pstSrv, 0, sizeof(*pstSrv));
  T628_EQ(dm_tcp_init(dm_default_loop(), &pstSrv->stListen), 0);
  dm_handle_set_data((dm_handle_st *)&pstSrv->stListen, pstSrv);
  T628_EQ(dm_ip4_addr("127.0.0.1", 0, &stAddr), 0);
  T628_EQ(dm_tcp_bind(&pstSrv->stListen, (const struct sockaddr *)&stAddr, 0u), 0);
  T628_EQ(dm_tcp_getsockname(&pstSrv->stListen, (struct sockaddr *)&stBound, &iNameLen), 0);
  pstSrv->u16Port = ntohs(((const struct sockaddr_in *)&stBound)->sin_port);
  T628_CHECK(pstSrv->u16Port > 0u);
  T628_EQ(dm_listen((dm_stream_st *)&pstSrv->stListen, 8, t628__http_on_conn), 0);
}

static void t628__make_tmpdir(dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8R[4];

  memset(acTmp, 0, sizeof(acTmp));
  T628_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8R, 0, sizeof(au8R));
  T628_EQ(dm_crypto_random(au8R, sizeof(au8R)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf628_vpx_%u_%02x%02x%02x%02x", acTmp, (unsigned)dm_os_getpid(),
                 (unsigned)au8R[0], (unsigned)au8R[1], (unsigned)au8R[2], (unsigned)au8R[3]);
  T628_EQ(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

static const bf__sync_entity_st *t628__find_sync_entity(dm_in const char *pcType)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_SYNC_ENTITY_MAX; u32I++)
  {
    if ((DM_TRUE == g_stSync.astEntities[u32I].bUsed) &&
        (0 == strcmp(g_stSync.astEntities[u32I].acType, pcType)))
    {
      return &g_stSync.astEntities[u32I];
    }
  }
  return NULL;
}

static void t628__register_node(dm_in const char *pcDevID, dm_in const char *pcName,
                                dm_in uint32 u32Tier, dm_in bool_t bOnline)
{
  bf_cluster_node_st stN;

  memset(&stN, 0, sizeof(stN));
  bf_str_copy(stN.acDeviceID, sizeof(stN.acDeviceID), pcDevID);
  bf_str_copy(stN.acName, sizeof(stN.acName), pcName);
  bf_str_copy(stN.acOs, sizeof(stN.acOs), "macos");
  bf_str_copy(stN.acFormFactor, sizeof(stN.acFormFactor),
              (u32Tier <= BF_ROLE_TIER_CONTROL_ONLY) ? "tablet" : "desktop");
  stN.u32RoleTier = u32Tier;
  stN.bOnline = bOnline;
  stN.i64LastSeenMs = bf_now_utc_ms();
  stN.i64UpdatedMs = stN.i64LastSeenMs;
  T628_EQ(bf_cluster_node_upsert(&stN), DM_OK);
}

static void t628__test_http_status_mapping(void)
{
  T628_EQ(bf_voice_asr_http_status_to_rc(200), DM_OK);
  T628_EQ(bf_voice_asr_http_status_to_rc(401), DM_PERM);
  T628_EQ(bf_voice_asr_http_status_to_rc(403), DM_PERM);
  T628_EQ(bf_voice_asr_http_status_to_rc(400), DM_INVALID);
  T628_EQ(bf_voice_asr_http_status_to_rc(413), DM_INVALID);
  T628_EQ(bf_voice_asr_http_status_to_rc(422), DM_INVALID);
  T628_EQ(bf_voice_asr_http_status_to_rc(429), DM_BUSY);
  T628_EQ(bf_voice_asr_http_status_to_rc(408), DM_TIMEOUT);
  T628_EQ(bf_voice_asr_http_status_to_rc(504), DM_TIMEOUT);
  T628_EQ(bf_voice_asr_http_status_to_rc(500), DM_IO);
  T628_EQ(bf_voice_asr_http_status_to_rc(502), DM_IO);
  T628_EQ(bf_voice_asr_http_status_to_rc(503), DM_IO);
  T628_EQ(bf_voice_asr_http_status_to_rc(0), DM_IO);
}

int main(void)
{
  char acDir[512];
  char acDb[576];
  char acCfgPath[576];
  char acUrl[128];
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  t628_mock_http_srv_st stSrv;
  t628_rpc_cap_st stCap;
  dm_json_doc_t *pstDoc = NULL;

  t628__test_http_status_mapping();

  t628__make_tmpdir(acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/bf628.db", acDir);
  (void)snprintf(acCfgPath, sizeof(acCfgPath), "%s/voice_asr.json", acDir);

  T628_EQ(dm_db_open(acDb), DM_OK);
  dm_set_init_phase(DM_TRUE);
  T628_EQ(bf_svc_push_init(NULL), DM_OK);
  T628_EQ(bf_svc_sec_init(NULL), DM_OK);

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev-local-mac";
  T628_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  bf_svc_sync_set_epoch(3u, DM_TRUE);
  bf_svc_sync_set_primary("dev-local-mac");
  {
    bf_svc_sync_transport_hooks_st stTrH;
    memset(&stTrH, 0, sizeof(stTrH));
    stTrH.pfOnRpcReq = bf_api_local_rpc_on_peer_req;
    T628_EQ(bf_svc_sync_transport_start(0u, &stTrH), DM_OK);
  }

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev-local-mac";
  stClOpt.pcLocalName = "MacMini";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  T628_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev-local-mac");

  /* Wire voice sync via bf_biz_voice_init + cluster nodes (incl. control-only iPad filtered out) */
  T628_EQ(bf_biz_voice_init(acDir), DM_OK);
  t628__register_node("dev-local-mac", "MacMini", BF_ROLE_TIER_DESKTOP, DM_TRUE);
  t628__register_node("dev-gpu-a", "desktop-win-01-GPU", BF_ROLE_TIER_DESKTOP, DM_TRUE);
  t628__register_node("dev-gpu-b", "Linux-Backup", BF_ROLE_TIER_SERVER, DM_TRUE);
  t628__register_node("dev-offline-x", "OfflinePC", BF_ROLE_TIER_DESKTOP, DM_FALSE);
  t628__register_node("dev-ipad-ctrl", "iPad", BF_ROLE_TIER_CONTROL_ONLY, DM_TRUE);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcDataDir = acDir;
  stRpcOpt.pcLocalDeviceID = "dev-local-mac";
  T628_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  bf_dfx_log_set_mono_ms(100000u);
  bf_dfx_log_set_sink(t628__dfx_sink, NULL);

  /* Register authed peers dev-gpu-a & dev-gpu-b */
  T628_EQ(sync_peer_register("dev-gpu-a", NULL, DM_TRUE, t628__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-gpu-a", DM_TRUE);
  T628_EQ(sync_peer_register("dev-gpu-b", NULL, DM_TRUE, t628__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-gpu-b", DM_TRUE);

  t628__start_mock_http(&stSrv);
  (void)snprintf(acUrl, sizeof(acUrl), "http://127.0.0.1:%u/v1/audio/transcriptions",
                 (unsigned)stSrv.u16Port);

  /* ======================== S3: 0x04 Vault Replica + Fallback + Anti-Loop ========================
   */
  {
    /* Reject missing 0x04 */
    {
      const char *pcRep = "{\"_bf_vault_replica\":true,\"api_key\":\"sk-bf628-secret\"}";
      memset(&stCap, 0, sizeof(stCap));
      (void)bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, 0u, BF_RPC_VOICE_ASR_CONFIG_SET, pcRep,
                                            strlen(pcRep), t628__on_rpc_done, &stCap);
      t628__wait_done(&stCap);
      T628_EQ(stCap.iRc, BF_SEC_E_SENSITIVE_REQUIRED);

      /* Apply 0x04 Vault replica -> persists acVaultRefID=BF_VOICE_VAULT_REF_DEFAULT & 0
       * re-broadcast */
      g_u32TotalTx = 0u;
      memset(&stCap, 0, sizeof(stCap));
      (void)bf_api_local_rpc_dispatch_async(DM_ROLE_PEER, DM_FRAME_F_SENSITIVE,
                                            BF_RPC_VOICE_ASR_CONFIG_SET, pcRep, strlen(pcRep),
                                            t628__on_rpc_done, &stCap);
      t628__wait_done(&stCap);
    }
    T628_EQ(stCap.iRc, DM_OK);
    T628_EQ(g_u32TotalTx, 0u); /* Anti-loop: 0 re-broadcast! */
    {
      bf_voice_asr_cfg_st stReload;
      bf_biz_voice_fini();
      T628_EQ(bf_biz_voice_init(acDir), DM_OK);
      T628_EQ(bf_voice_asr_cfg_get(&stReload), DM_OK);
      T628_CHECK(DM_TRUE == stReload.bHasApiKey);
      T628_EQ(strcmp(stReload.acVaultRefID, BF_VOICE_VAULT_REF_DEFAULT), 0);
    }

    /* P1-2A fallback: wipe vault_ref_id on disk -> still detects key via BF_VOICE_VAULT_REF_DEFAULT
     */
    {
      const char *pcNoRefJson = "{\"enabled\":true,\"mode\":\"local\",\"vault_ref_id\":\"\"}";
      bf_voice_asr_cfg_st stFb;
      T628_EQ(dm_fs_write_atomic(acCfgPath, pcNoRefJson, strlen(pcNoRefJson), 0600), DM_OK);
      bf_biz_voice_fini();
      T628_EQ(bf_biz_voice_init(acDir), DM_OK);
      T628_EQ(bf_voice_asr_cfg_get(&stFb), DM_OK);
      T628_CHECK(DM_TRUE == stFb.bHasApiKey);
      T628_EQ(strcmp(stFb.acVaultRefID, BF_VOICE_VAULT_REF_DEFAULT), 0);
    }
  }

  /* ======================== S1: Local Direct 127.0.0.1 ASR (0 M3 Hops) ======================== */
  {
    char acSetReq[512];
    t628_peer_rule_st *pstRuleA = t628__rule_set("dev-gpu-a", DM_OK, "{\"ok\":true}");
    t628_peer_rule_st *pstRuleB = t628__rule_set("dev-gpu-b", DM_OK, "{\"ok\":true}");

    (void)snprintf(acSetReq, sizeof(acSetReq),
                   "{\"enabled\":true,\"mode\":\"local\",\"endpoint_url\":\"%s\","
                   "\"model\":\"whisper-v3\",\"proxy_device_id\":\"dev-local-mac\","
                   "\"proxy_policy\":\"pinned\",\"fallback_device_ids\":[\"dev-gpu-a\"]}",
                   acUrl);
    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                          BF_RPC_VOICE_ASR_CONFIG_SET, acSetReq, strlen(acSetReq),
                                          t628__on_rpc_done, &stCap);
    t628__wait_done(&stCap);
    T628_EQ(stCap.iRc, DM_OK);
    pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 8192u, NULL);
    T628_CHECK(NULL != pstDoc);
    T628_EQ(strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/proxy_device_id", ""), "dev-local-mac"),
            0);
    T628_EQ(strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/proxy_policy", ""), "pinned"), 0);
    T628_EQ(strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/active_proxy_device_id", ""),
                   "dev-local-mac"),
            0);
    /* Control-only iPad must NOT appear in proxy_candidates */
    T628_CHECK(NULL == strstr(stCap.acJson, "dev-ipad-ctrl"));
    dm_json_doc_free(pstDoc);

    /* Local 5722 test -> 0 M3 hops, Bearer key fetched from Vault via fallback ref */
    g_u32TotalTx = 0u;
    pstRuleA->u32HitCount = 0u;
    pstRuleB->u32HitCount = 0u;
    stSrv.bSawAuthHeader = DM_FALSE;
    stSrv.pcRespRaw = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                      "Content-Length: 38\r\nConnection: close\r\n\r\n"
                      "{\"text\":\"PRIVATE_TRANSCRIPT_SECRET\"}";
    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TEST, "{}", 2u,
                                          t628__on_rpc_done, &stCap);
    t628__wait_done(&stCap);
    T628_EQ(stCap.iRc, DM_OK);
    T628_EQ(g_u32TotalTx, 0u);
    T628_EQ(pstRuleA->u32HitCount, 0u);
    T628_EQ(pstRuleB->u32HitCount, 0u);
    T628_CHECK(DM_TRUE == stSrv.bSawAuthHeader);
    pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 8192u, NULL);
    T628_CHECK(NULL != pstDoc);
    T628_EQ(strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/executed_on_device_id", ""),
                   "dev-local-mac"),
            0);
    T628_CHECK(DM_FALSE == dm_json_bool(dm_json_doc_root(pstDoc), "/failover_used", DM_TRUE));
    dm_json_doc_free(pstDoc);
  }

  /* ======================== S6: M3 voice_asr_cfg Non-Secret LWW Sync ======================== */
  {
    const bf__sync_entity_st *pstEnt = t628__find_sync_entity("voice_asr_cfg");
    char *pcSer = NULL;
    bf_sync_digest_st stDig;
    bf_voice_asr_cfg_st stAfter;
    const char *pcNewer =
        "{\"enabled\":true,\"mode\":\"cloud\",\"endpoint_url\":\"https://asr.example.com/v1\","
        "\"model\":\"whisper-large-v3\",\"language\":\"zh\",\"timeout_ms\":20000,"
        "\"format_bullets\":true,\"proxy_device_id\":\"dev-gpu-a\","
        "\"proxy_policy\":\"auto_failover\",\"fallback_device_ids\":[\"dev-gpu-b\"],"
        "\"updated_ms\":9000000000000}";
    const char *pcStale =
        "{\"enabled\":false,\"mode\":\"local\",\"endpoint_url\":\"http://127.0.0.1:9999/v1\","
        "\"proxy_device_id\":\"dev-old\",\"updated_ms\":100}";

    T628_CHECK(NULL != pstEnt);
    T628_CHECK(NULL != pstEnt->stReg.pfSerialize);
    T628_CHECK(NULL != pstEnt->stReg.pfApply);
    T628_CHECK(NULL != pstEnt->stReg.pfDigest);
    T628_CHECK(NULL == pstEnt->stReg.pfDelete);

    /* Serialize MUST exclude api_key / vault_ref_id / has_api_key */
    T628_EQ(pstEnt->stReg.pfSerialize(NULL, "default", &pcSer, NULL), DM_OK);
    T628_CHECK(NULL != pcSer);
    T628_CHECK(NULL == strstr(pcSer, "api_key"));
    T628_CHECK(NULL == strstr(pcSer, "vault_ref_id"));
    T628_CHECK(NULL == strstr(pcSer, "has_api_key"));
    T628_CHECK(NULL == strstr(pcSer, "sk-bf628-secret"));
    T628_CHECK(NULL != strstr(pcSer, "\"proxy_device_id\""));
    dm_free_tag(pcSer);

    /* Apply newer remote LWW -> updates config & preserves local Vault key */
    T628_EQ(pstEnt->stReg.pfApply(NULL, "default", pcNewer, NULL), DM_OK);
    T628_EQ(bf_voice_asr_cfg_get(&stAfter), DM_OK);
    T628_EQ(strcmp(stAfter.acMode, "cloud"), 0);
    T628_EQ(strcmp(stAfter.acProxyDeviceID, "dev-gpu-a"), 0);
    T628_EQ(strcmp(stAfter.acProxyPolicy, "auto_failover"), 0);
    T628_EQ(stAfter.u32FallbackCount, 1u);
    T628_EQ(strcmp(stAfter.aacFallbackDeviceIDs[0], "dev-gpu-b"), 0);
    T628_CHECK(DM_TRUE == stAfter.bHasApiKey);
    T628_EQ(strcmp(stAfter.acVaultRefID, BF_VOICE_VAULT_REF_DEFAULT), 0);

    /* Apply stale LWW -> ignored */
    T628_EQ(pstEnt->stReg.pfApply(NULL, "default", pcStale, NULL), DM_OK);
    T628_EQ(bf_voice_asr_cfg_get(&stAfter), DM_OK);
    T628_EQ(strcmp(stAfter.acProxyDeviceID, "dev-gpu-a"), 0);

    /* Digest returns liveCount=1 and ["default"] */
    memset(&stDig, 0, sizeof(stDig));
    T628_EQ(pstEnt->stReg.pfDigest(NULL, &stDig, NULL), DM_OK);
    T628_EQ(stDig.u32LiveCount, 1u);
    T628_CHECK(NULL != stDig.pcLiveUidsJson);
    T628_EQ(strcmp(stDig.pcLiveUidsJson, "[\"default\"]"), 0);
    T628_EQ(strlen(stDig.acSha256Hex), 64u);
    dm_free_tag(stDig.pcLiveUidsJson);
  }

  /* ======================== S2: Remote Preferred Host + Override ======================== */
  {
    t628_peer_rule_st *pstRuleA = t628__rule_set(
        "dev-gpu-a", DM_OK,
        "{\"ok\":true,\"text\":\"remote ok\",\"raw_text\":\"remote ok\",\"latency_ms\":42,"
        "\"model\":\"whisper-large-v3\"}");
    t628_peer_rule_st *pstRuleB =
        t628__rule_set("dev-gpu-b", DM_OK,
                       "{\"ok\":true,\"http_status\":200,\"latency_ms\":18,\"message\":\"ok\"}");

    {
      const char *pcTr = "{\"audio_b64\":\"AAAA\",\"format\":\"wav\"}";
      const char *pcOv = "{\"proxy_device_id\":\"dev-gpu-b\"}";
      memset(&stCap, 0, sizeof(stCap));
      (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TRANSCRIBE, pcTr,
                                            strlen(pcTr), t628__on_rpc_done, &stCap);
      t628__wait_done(&stCap);
      T628_EQ(stCap.iRc, DM_OK);
      T628_EQ(pstRuleA->u32HitCount, 1u);
      T628_EQ(pstRuleB->u32HitCount, 0u);
      pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 8192u, NULL);
      T628_CHECK(NULL != pstDoc);
      T628_EQ(
          strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/executed_on_device_id", ""), "dev-gpu-a"),
          0);
      T628_CHECK(DM_FALSE == dm_json_bool(dm_json_doc_root(pstDoc), "/failover_used", DM_TRUE));
      dm_json_doc_free(pstDoc);

      /* One-shot proxy_device_id override on 5722 routes directly to dev-gpu-b */
      memset(&stCap, 0, sizeof(stCap));
      (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TEST, pcOv,
                                            strlen(pcOv), t628__on_rpc_done, &stCap);
      t628__wait_done(&stCap);
    }
    T628_EQ(stCap.iRc, DM_OK);
    T628_EQ(pstRuleB->u32HitCount, 1u);
    pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 8192u, NULL);
    T628_CHECK(NULL != pstDoc);
    T628_EQ(
        strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/executed_on_device_id", ""), "dev-gpu-b"),
        0);
    dm_json_doc_free(pstDoc);
  }

  /* ======================== S4: auto_failover (5xx/IO yes, 4xx NO!) ======================== */
  {
    /* 4a: 5723 HTTP 503 (DM_IO) on dev-gpu-a -> auto failover to dev-gpu-b */
    t628_peer_rule_st *pstRuleA = t628__rule_set(
        "dev-gpu-a", DM_IO,
        "{\"ok\":false,\"http_status\":503,\"error\":{\"code\":-100006,\"message\":\"HTTP 503\"}}");
    t628_peer_rule_st *pstRuleB = t628__rule_set(
        "dev-gpu-b", DM_OK,
        "{\"ok\":true,\"text\":\"backup ok\",\"raw_text\":\"backup ok\",\"latency_ms\":55,"
        "\"model\":\"whisper-large-v3\"}");

    memset(&g_stDfx, 0, sizeof(g_stDfx));
    memset(&stCap, 0, sizeof(stCap));
    {
      const char *pcTr = "{\"audio_b64\":\"AAAA\",\"format\":\"wav\"}";
      (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TRANSCRIBE, pcTr,
                                            strlen(pcTr), t628__on_rpc_done, &stCap);
    }
    t628__wait_done(&stCap);
    T628_EQ(stCap.iRc, DM_OK);
    T628_EQ(pstRuleA->u32HitCount, 1u);
    T628_EQ(pstRuleB->u32HitCount, 1u);
    pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 8192u, NULL);
    T628_CHECK(NULL != pstDoc);
    T628_EQ(
        strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/executed_on_device_id", ""), "dev-gpu-b"),
        0);
    T628_CHECK(DM_TRUE == dm_json_bool(dm_json_doc_root(pstDoc), "/failover_used", DM_FALSE));
    T628_EQ(
        strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/failover_from_device_id", ""), "dev-gpu-a"),
        0);
    dm_json_doc_free(pstDoc);
    /* DFX: VOICE/4/ASR_FAILOVER + VOICE/6/ASR_DONE emitted on failover_used=true */
    T628_EQ(g_stDfx.u32FailoverCnt, 1u);
    T628_EQ(g_stDfx.u32DoneCnt, 1u);
    T628_CHECK(DM_FALSE == g_stDfx.bSawLeak);

    /* 4b: 5722 DM_TIMEOUT on dev-gpu-a -> auto failover to dev-gpu-b (P2-2 parity) */
    pstRuleA = t628__rule_set("dev-gpu-a", DM_TIMEOUT,
                              "{\"ok\":false,\"http_status\":504,\"message\":\"HTTP 504\"}");
    pstRuleB =
        t628__rule_set("dev-gpu-b", DM_OK,
                       "{\"ok\":true,\"http_status\":200,\"latency_ms\":22,\"message\":\"ok\"}");
    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TEST, "{}", 2u,
                                          t628__on_rpc_done, &stCap);
    t628__wait_done(&stCap);
    T628_EQ(stCap.iRc, DM_OK);
    T628_EQ(pstRuleA->u32HitCount, 1u);
    T628_EQ(pstRuleB->u32HitCount, 1u);
    pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 8192u, NULL);
    T628_CHECK(NULL != pstDoc);
    T628_CHECK(DM_TRUE == dm_json_bool(dm_json_doc_root(pstDoc), "/failover_used", DM_FALSE));
    T628_EQ(
        strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/executed_on_device_id", ""), "dev-gpu-b"),
        0);
    dm_json_doc_free(pstDoc);

    /* 4c: P1-2B & P2-2 NO-FAILOVER on 401/403(DM_PERM), 400/413/422(DM_INVALID), 429(DM_BUSY) */
    {
      static const int s_aiNoFailoverRcs[3] = {DM_PERM, DM_INVALID, DM_BUSY};
      static const int s_aiHttpCodes[3] = {401, 413, 429};
      uint32 u32K = 0u;
      for (u32K = 0u; u32K < 3u; u32K++)
      {
        char acErrJson[160];
        (void)snprintf(
            acErrJson, sizeof(acErrJson),
            "{\"ok\":false,\"http_status\":%d,\"error\":{\"code\":%d,\"message\":\"err\"}}",
            s_aiHttpCodes[u32K], s_aiNoFailoverRcs[u32K]);
        pstRuleA = t628__rule_set("dev-gpu-a", s_aiNoFailoverRcs[u32K], acErrJson);
        pstRuleB = t628__rule_set("dev-gpu-b", DM_OK, "{\"ok\":true}");

        memset(&stCap, 0, sizeof(stCap));
        {
          const char *pcTr = "{\"audio_b64\":\"AAAA\",\"format\":\"wav\"}";
          (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TRANSCRIBE, pcTr,
                                                strlen(pcTr), t628__on_rpc_done, &stCap);
        }
        t628__wait_done(&stCap);
        T628_EQ(stCap.iRc, s_aiNoFailoverRcs[u32K]);
        T628_EQ(pstRuleA->u32HitCount, 1u);
        T628_EQ(pstRuleB->u32HitCount, 0u); /* STRICTLY NO FAILOVER! */
        pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 8192u, NULL);
        T628_CHECK(NULL != pstDoc);
        T628_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/http_status", 0), s_aiHttpCodes[u32K]);
        T628_CHECK(DM_FALSE == dm_json_bool(dm_json_doc_root(pstDoc), "/failover_used", DM_TRUE));
        dm_json_doc_free(pstDoc);

        /* Same no-failover guarantee on 5722 */
        pstRuleA->u32HitCount = 0u;
        pstRuleB->u32HitCount = 0u;
        memset(&stCap, 0, sizeof(stCap));
        (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TEST, "{}", 2u,
                                              t628__on_rpc_done, &stCap);
        t628__wait_done(&stCap);
        T628_EQ(stCap.iRc, s_aiNoFailoverRcs[u32K]);
        T628_EQ(pstRuleA->u32HitCount, 1u);
        T628_EQ(pstRuleB->u32HitCount, 0u);
      }
      /* 6 consecutive fails within 60s window -> burst=3 capped, then advance 61s -> suppressed= */
      T628_EQ(g_stDfx.u32FailCnt, 3u);
      bf_dfx_log_set_mono_ms(165000u);
      memset(&stCap, 0, sizeof(stCap));
      (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TEST, "{}", 2u,
                                            t628__on_rpc_done, &stCap);
      t628__wait_done(&stCap);
      T628_EQ(g_stDfx.u32FailCnt, 4u);
      T628_CHECK(DM_TRUE == g_stDfx.bSawSuppressed);
      T628_CHECK(DM_FALSE == g_stDfx.bSawLeak);
    }

    /* 4d: Preferred host offline under auto_failover -> immediately routes to fallback dev-gpu-b */
    pstRuleB =
        t628__rule_set("dev-gpu-b", DM_OK,
                       "{\"ok\":true,\"http_status\":200,\"latency_ms\":15,\"message\":\"ok\"}");
    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TEST,
                                          "{\"proxy_device_id\":\"dev-offline-x\"}", 35u,
                                          t628__on_rpc_done, &stCap);
    t628__wait_done(&stCap);
    T628_EQ(stCap.iRc, DM_OK);
    T628_EQ(pstRuleB->u32HitCount, 1u);
    pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 8192u, NULL);
    T628_CHECK(NULL != pstDoc);
    T628_CHECK(DM_TRUE == dm_json_bool(dm_json_doc_root(pstDoc), "/failover_used", DM_FALSE));
    T628_EQ(strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/failover_from_device_id", ""),
                   "dev-offline-x"),
            0);
    T628_EQ(
        strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/executed_on_device_id", ""), "dev-gpu-b"),
        0);
    dm_json_doc_free(pstDoc);
  }

  /* ======================== 960 KiB Remote Single-Frame Guard ======================== */
  {
    size_t uBigLen = BF_VOICE_PROXY_MAX_FRAME_REQ + 1024u;
    char *pcBigReq = (char *)dm_malloc_tag(uBigLen + 1u, DM_MEM_TAG_SCENARIO);
    T628_CHECK(NULL != pcBigReq);
    memset(pcBigReq, 'A', uBigLen);
    memcpy(pcBigReq, "{\"format\":\"wav\",\"audio_b64\":\"", 29u);
    pcBigReq[uBigLen - 2u] = '"';
    pcBigReq[uBigLen - 1u] = '}';
    pcBigReq[uBigLen] = '\0';

    g_u32TotalTx = 0u;
    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TRANSCRIBE, pcBigReq,
                                          uBigLen, t628__on_rpc_done, &stCap);
    t628__wait_done(&stCap);
    T628_EQ(stCap.iRc, DM_OVERFLOW);
    T628_EQ(g_u32TotalTx, 0u);
    dm_free_tag(pcBigReq);
  }

  /* ======================== S5: Pinned Host Offline Fast-Fail ======================== */
  {
    const char *pcPin = "{\"proxy_device_id\":\"dev-offline-x\",\"proxy_policy\":\"pinned\"}";
    t628_peer_rule_st *pstRuleB = t628__rule_set("dev-gpu-b", DM_OK, "{\"ok\":true}");

    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                          BF_RPC_VOICE_ASR_CONFIG_SET, pcPin, strlen(pcPin),
                                          t628__on_rpc_done, &stCap);
    t628__wait_done(&stCap);
    T628_EQ(stCap.iRc, DM_OK);
    pstRuleB->u32HitCount = 0u;

    memset(&stCap, 0, sizeof(stCap));
    {
      const char *pcTr = "{\"audio_b64\":\"AAAA\",\"format\":\"wav\"}";
      (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TRANSCRIBE, pcTr,
                                            strlen(pcTr), t628__on_rpc_done, &stCap);
    }
    t628__wait_done(&stCap);
    T628_EQ(stCap.iRc, BF_CLUSTER_E_DEVICE_OFFLINE);
    T628_EQ(pstRuleB->u32HitCount, 0u);
    pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 8192u, NULL);
    T628_CHECK(NULL != pstDoc);
    T628_EQ(strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/failed_device_id", ""), "dev-offline-x"),
            0);
    T628_CHECK(NULL != strstr(stCap.acJson, "\"proxy_candidates\""));
    dm_json_doc_free(pstDoc);
  }

  /* ======================== S3 Clear API Key + 0x04 Replica ======================== */
  {
    t628_peer_rule_st *pstRuleA = t628__rule_set("dev-gpu-a", DM_OK, "{\"ok\":true}");
    t628_peer_rule_st *pstRuleB = t628__rule_set("dev-gpu-b", DM_OK, "{\"ok\":true}");
    bf_voice_asr_cfg_st stAfterClr;

    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                          BF_RPC_VOICE_ASR_CONFIG_SET, "{\"clear_api_key\":true}",
                                          22u, t628__on_rpc_done, &stCap);
    t628__wait_done(&stCap);
    T628_EQ(stCap.iRc, DM_OK);
    T628_EQ(bf_voice_asr_cfg_get(&stAfterClr), DM_OK);
    T628_CHECK(DM_FALSE == stAfterClr.bHasApiKey);
    T628_EQ(stAfterClr.acVaultRefID[0], '\0');
    /* Both online peers received exact 1 0x04 clear_api_key replica */
    T628_EQ(pstRuleA->u32ReplicaHitCount, 1u);
    T628_EQ(pstRuleB->u32ReplicaHitCount, 1u);
    T628_CHECK(0u != (pstRuleA->u8ReplicaFlags & (uint8)DM_FRAME_F_SENSITIVE));
    T628_CHECK(NULL != strstr(pstRuleA->acReplicaBody, "\"_bf_vault_replica\":true"));
    T628_CHECK(NULL != strstr(pstRuleA->acReplicaBody, "\"clear_api_key\":true"));
  }

  /* ======================== P1-1: Non-NUL Slice Bounds Guard ======================== */
  {
    const char *pcPinA = "{\"proxy_device_id\":\"dev-gpu-a\",\"proxy_policy\":\"pinned\"}";
    t628_peer_rule_st *pstRuleA =
        t628__rule_set("dev-gpu-a", DM_OK,
                       "{\"ok\":true,\"http_status\":200,\"latency_ms\":9,\"message\":\"ok\"}");
    char *pcExact2 = (char *)dm_malloc_tag(2u, DM_MEM_TAG_SCENARIO);
    const char acOuterSlice[] = "{},\"proxy_device_id\":\"dev-offline-x\"}";

    T628_CHECK(NULL != pcExact2);
    pcExact2[0] = '{';
    pcExact2[1] = '}';

    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                          BF_RPC_VOICE_ASR_CONFIG_SET, pcPinA, strlen(pcPinA),
                                          t628__on_rpc_done, &stCap);
    t628__wait_done(&stCap);
    T628_EQ(stCap.iRc, DM_OK);
    pstRuleA->u32HitCount = 0u;

    /* Exact 2-byte non-NUL heap allocation: must NOT over-read past uReqLen */
    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TEST, pcExact2, 2u,
                                          t628__on_rpc_done, &stCap);
    t628__wait_done(&stCap);
    T628_EQ(stCap.iRc, DM_OK);
    T628_EQ(pstRuleA->u32HitCount, 1u);

    /* Sub-slice inside outer envelope containing "proxy_device_id":"dev-offline-x" past uReqLen */
    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_VOICE_ASR_TEST, acOuterSlice, 2u,
                                          t628__on_rpc_done, &stCap);
    t628__wait_done(&stCap);
    T628_EQ(stCap.iRc, DM_OK);
    T628_EQ(pstRuleA->u32HitCount, 2u);
    dm_free_tag(pcExact2);
  }

  /* ======================== P1-2: Cross-Thread M3 Sync vs Test/Transcribe/Init
   * ======================== */
  {
    bf_voice_asr_cfg_st stBaseCfg;
    bf_voice_asr_cfg_st stSeedCfg;
    bool_t bSeedApplied = DM_FALSE;
    t628_race_ctx_st stRace;
    dm_thread_t stThr;
    uint32 u32I = 0u;

    memset(&stBaseCfg, 0, sizeof(stBaseCfg));
    T628_EQ(bf_voice_asr_cfg_get(&stBaseCfg), DM_OK);
    memset(&stSeedCfg, 0, sizeof(stSeedCfg));
    stSeedCfg.bEnabled = DM_FALSE;
    bf_str_copy(stSeedCfg.acMode, sizeof(stSeedCfg.acMode), "cloud");
    bf_str_copy(stSeedCfg.acEndpointUrl, sizeof(stSeedCfg.acEndpointUrl),
                "ftp://race-invalid-seed.local");
    bf_str_copy(stSeedCfg.acModel, sizeof(stSeedCfg.acModel), "whisper-race-a");
    bf_str_copy(stSeedCfg.acLanguage, sizeof(stSeedCfg.acLanguage), "zh");
    bf_str_copy(stSeedCfg.acProxyPolicy, sizeof(stSeedCfg.acProxyPolicy), "auto_failover");
    stSeedCfg.u32TimeoutMs = 5000u;
    stSeedCfg.i64UpdatedMs = stBaseCfg.i64UpdatedMs + 500;
    T628_EQ(bf_voice__cfg_apply_remote_sync(&stSeedCfg, &bSeedApplied), DM_OK);
    T628_CHECK(DM_TRUE == bSeedApplied);

    memset(&stRace, 0, sizeof(stRace));
    stRace.i64BaseMs = stSeedCfg.i64UpdatedMs + 100;
    stRace.u32Iters = 150u;

    T628_EQ(dm_thread_create(&stThr, t628__race_sync_worker, &stRace), 0);
    for (u32I = 0u; u32I < 150u; u32I++)
    {
      bf_voice_asr_cfg_st stSnap;
      bf_voice_asr_transcribe_req_st stTr;
      int iTestRc = DM_OK;
      int iTrRc = DM_OK;

      T628_EQ(bf_biz_voice_init(acDir), DM_OK);
      memset(&stSnap, 0, sizeof(stSnap));
      T628_EQ(bf_voice_asr_cfg_get(&stSnap), DM_OK);
      T628_CHECK((0 == strcmp(stSnap.acModel, "whisper-race-a")) ||
                 (0 == strcmp(stSnap.acModel, "whisper-race-b")));

      iTestRc = bf_voice_asr_test(NULL, t628__noop_test_cb, NULL);
      T628_EQ(iTestRc, DM_PERM);

      memset(&stTr, 0, sizeof(stTr));
      stTr.pcAudioB64 = "AAAA";
      stTr.pcFormat = "wav";
      iTrRc = bf_voice_asr_transcribe(&stTr, t628__noop_tr_cb, NULL);
      T628_EQ(iTrRc, DM_PERM);
    }
    stRace.iStop = 1;
    T628_EQ(dm_thread_join(&stThr), 0);
    t628__drain();
  }

  /* Teardown + strict 0B leak check */
  bf_dfx_log_set_sink(NULL, NULL);
  bf_dfx_log_set_mono_ms(0u);
  dm_close((dm_handle_st *)&stSrv.stListen, NULL);
  t628__drain();
  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_svc_sync_transport_stop();
  t628__drain();
  dm_db_close();
  bf_svc_sync_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  t628__drain();
  (void)dm_fs_rm_rf(acDir);
  (void)dm_loop_close(dm_default_loop());

  T628_EQ(dm_mem_leaked_bytes(), 0u);
  (void)printf("test_bf628_voice_proxy_failover: ALL PASSED (S1..S6 + DFX + leaked_bytes=0)\n");
  return 0;
}
