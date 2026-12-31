/**
 ******************************************************************************
 * @file    bf_svc_sync_catchup.c
 * @brief   M3 跨设备同步 DB 作业桥接（delta 回放与星型中继、摘要对账、
 *          断线重连 oplog_pull 全量/墓碑补齐、24h 墓碑清理）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sync.tr"

#include "bf_svc_sync_priv.h"
#include "common/bf_dfx_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stSyncPeerAuthRlBkt;
static bf_dfx_rl_bucket_st g_stSyncLinkEofRlBkt;
static bf_dfx_rl_bucket_st g_stSyncLinkTimeoutRlBkt;
static bf_dfx_rl_bucket_st g_stSyncDeltaWarnRlBkt;
static bf_dfx_rl_bucket_st g_stSyncDeltaInfoRlBkt;
static bf_dfx_rl_bucket_st g_stSyncOplogWarnRlBkt;
static bf_dfx_rl_bucket_st g_stOplogOverRlBkt;
static bf_dfx_rl_bucket_st g_stOplogRawOverRlBkt;

void sync__tr_dfx_conn_ev(dm_in uint32 u32Kind, dm_in const char *pcPeerID,
                          dm_in const char *pcRemoteIp, dm_in int64 i64Val, dm_in int32 i32Rc)
{
  const char *pcPeer = ((NULL != pcPeerID) && ('\0' != pcPeerID[0])) ? pcPeerID : "-";
  const char *pcIp = ((NULL != pcRemoteIp) && ('\0' != pcRemoteIp[0])) ? pcRemoteIp : "-";
  bf_dfx_ctx_st stDfx = {.i32Rc = i32Rc};

  if (BF_SYNC_DFX_PEER_AUTH == u32Kind)
  {
    stDfx.pcOp = "SYNC_PEER_AUTH";
    BF_DFX_INFO_RL(&g_stSyncPeerAuthRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                   "peer=%s ip=%s port=%lld", pcPeer, pcIp, (long long)i64Val);
  }
  else if (BF_SYNC_DFX_LINK_EOF == u32Kind)
  {
    stDfx.pcOp = "SYNC_LINK_EOF";
    BF_DFX_WARN_RL(&g_stSyncLinkEofRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                   "peer=%s ip=%s err=%lld", pcPeer, pcIp, (long long)i64Val);
  }
  else
  {
    const char *pcStage = (BF_SYNC_DFX_HELLO_TIMEOUT == u32Kind) ? "hello" : "keepalive";
    stDfx.pcOp = "SYNC_LINK_TIMEOUT";
    stDfx.i64Ms = i64Val;
    BF_DFX_WARN_RL(&g_stSyncLinkTimeoutRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                   "stage=%s peer=%s ip=%s", pcStage, pcPeer, pcIp);
  }
}

static int sync__hex_nib(dm_in char cCh)
{
  if ((cCh >= '0') && (cCh <= '9'))
  {
    return cCh - '0';
  }
  if ((cCh >= 'a') && (cCh <= 'f'))
  {
    return 10 + (cCh - 'a');
  }
  if ((cCh >= 'A') && (cCh <= 'F'))
  {
    return 10 + (cCh - 'A');
  }
  return -1;
}

static bool_t sync__parse_u16_hex(dm_in const char *pcS, dm_out uint32 *pu32Cp)
{
  int i0 = sync__hex_nib(pcS[0]);
  int i1 = sync__hex_nib(pcS[1]);
  int i2 = sync__hex_nib(pcS[2]);
  int i3 = sync__hex_nib(pcS[3]);
  if ((i0 < 0) || (i1 < 0) || (i2 < 0) || (i3 < 0))
  {
    return DM_FALSE;
  }
  *pu32Cp = ((uint32)i0 << 12u) | ((uint32)i1 << 8u) | ((uint32)i2 << 4u) | (uint32)i3;
  return DM_TRUE;
}

static bool_t sync__emit_utf8(dm_in uint32 u32Cp, dm_out char *pcOut, dm_in size_t uCap,
                              dm_io size_t *puOut)
{
  size_t uO = *puOut;
  if (u32Cp < 0x80u)
  {
    if ((uO + 1u) >= uCap)
    {
      return DM_FALSE;
    }
    pcOut[uO++] = (char)u32Cp;
  }
  else if (u32Cp < 0x800u)
  {
    if ((uO + 2u) >= uCap)
    {
      return DM_FALSE;
    }
    pcOut[uO++] = (char)(0xC0u | (u32Cp >> 6u));
    pcOut[uO++] = (char)(0x80u | (u32Cp & 0x3Fu));
  }
  else if (u32Cp < 0x10000u)
  {
    if ((uO + 3u) >= uCap)
    {
      return DM_FALSE;
    }
    pcOut[uO++] = (char)(0xE0u | (u32Cp >> 12u));
    pcOut[uO++] = (char)(0x80u | ((u32Cp >> 6u) & 0x3Fu));
    pcOut[uO++] = (char)(0x80u | (u32Cp & 0x3Fu));
  }
  else
  {
    if ((uO + 4u) >= uCap)
    {
      return DM_FALSE;
    }
    pcOut[uO++] = (char)(0xF0u | (u32Cp >> 18u));
    pcOut[uO++] = (char)(0x80u | ((u32Cp >> 12u) & 0x3Fu));
    pcOut[uO++] = (char)(0x80u | ((u32Cp >> 6u) & 0x3Fu));
    pcOut[uO++] = (char)(0x80u | (u32Cp & 0x3Fu));
  }
  *puOut = uO;
  return DM_TRUE;
}

bool_t sync__json_unescape_str(dm_in const char *pcRaw, dm_in size_t uRawLen, dm_out char *pcOut,
                               dm_in size_t uCap, dm_out size_t *puOutLen)
{
  size_t uI = 0u;
  size_t uO = 0u;

  if ((NULL == pcRaw) || (NULL == pcOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  while (uI < uRawLen)
  {
    char cCh = pcRaw[uI++];
    if ('\\' != cCh)
    {
      if ((uO + 1u) >= uCap)
      {
        return DM_FALSE;
      }
      pcOut[uO++] = cCh;
      continue;
    }
    if (uI >= uRawLen)
    {
      return DM_FALSE;
    }
    cCh = pcRaw[uI++];
    if ('u' == cCh)
    {
      uint32 u32Cp = 0u;
      if (((uI + 4u) > uRawLen) || !sync__parse_u16_hex(pcRaw + uI, &u32Cp))
      {
        return DM_FALSE;
      }
      uI += 4u;
      if ((u32Cp >= 0xD800u) && (u32Cp <= 0xDBFFu) && ((uI + 6u) <= uRawLen) &&
          ('\\' == pcRaw[uI]) && ('u' == pcRaw[uI + 1u]))
      {
        uint32 u32Lo = 0u;
        if (sync__parse_u16_hex(pcRaw + uI + 2u, &u32Lo) && (u32Lo >= 0xDC00u) &&
            (u32Lo <= 0xDFFFu))
        {
          u32Cp = 0x10000u + (((u32Cp - 0xD800u) << 10u) | (u32Lo - 0xDC00u));
          uI += 6u;
        }
      }
      if (!sync__emit_utf8(u32Cp, pcOut, uCap, &uO))
      {
        return DM_FALSE;
      }
      continue;
    }
    if ('b' == cCh)
    {
      cCh = '\b';
    }
    else if ('f' == cCh)
    {
      cCh = '\f';
    }
    else if ('n' == cCh)
    {
      cCh = '\n';
    }
    else if ('r' == cCh)
    {
      cCh = '\r';
    }
    else if ('t' == cCh)
    {
      cCh = '\t';
    }
    if ((uO + 1u) >= uCap)
    {
      return DM_FALSE;
    }
    pcOut[uO++] = cCh;
  }
  pcOut[uO] = '\0';
  if (NULL != puOutLen)
  {
    *puOutLen = uO;
  }
  return DM_TRUE;
}

bool_t sync__extract_field_raw(dm_in const char *pcObj, dm_in size_t uLen, dm_in const char *pcKey,
                               dm_out size_t *puVS, dm_out size_t *puVE)
{
  size_t uKeyLen = strlen(pcKey);
  size_t uP = sync__skip_ws(pcObj, 0u, uLen);
  if ((uP >= uLen) || ('{' != pcObj[uP]))
  {
    return DM_FALSE;
  }
  uP++;
  while (uP < uLen)
  {
    size_t uKE = 0u;
    size_t uColon = 0u;
    size_t uVS = 0u;
    size_t uVE = 0u;

    uP = sync__skip_ws(pcObj, uP, uLen);
    if ((uP >= uLen) || ('}' == pcObj[uP]) || !sync__scan_json_str(pcObj, uLen, uP, &uKE))
    {
      break;
    }
    uColon = sync__skip_ws(pcObj, uKE, uLen);
    if ((uColon >= uLen) || (':' != pcObj[uColon]))
    {
      return DM_FALSE;
    }
    uVS = sync__skip_ws(pcObj, uColon + 1u, uLen);
    if (!sync__scan_json_val(pcObj, uLen, uVS, &uVE))
    {
      return DM_FALSE;
    }
    if (((uKE - uP - 2u) == uKeyLen) && (0 == memcmp(pcObj + uP + 1u, pcKey, uKeyLen)))
    {
      *puVS = uVS;
      *puVE = uVE;
      return DM_TRUE;
    }
    uP = sync__skip_ws(pcObj, uVE, uLen);
    if ((uP < uLen) && (',' == pcObj[uP]))
    {
      uP++;
    }
  }
  return DM_FALSE;
}

void sync__tr_delta_job_free(dm_io sync__delta_rx_job_st *pstJ)
{
  if (NULL == pstJ)
    return;
  if (NULL != pstJ->pcPayload)
    dm_free_tag(pstJ->pcPayload);
  dm_free_tag(pstJ);
}

static void sync__dispatch_after_commit_now(dm_in const uint32 au32EntApplied[BF_SYNC_ENTITY_MAX],
                                            dm_in uint32 u32Applied)
{
  uint32 u32E = 0u;
  for (u32E = 0u; u32E < BF_SYNC_ENTITY_MAX; u32E++)
  {
    if ((au32EntApplied[u32E] > 0u) && (DM_TRUE == g_stSync.astEntities[u32E].bUsed) &&
        (NULL != g_stSync.astEntities[u32E].stReg.pfAfterCommit))
    {
      g_stSync.astEntities[u32E].stReg.pfAfterCommit(au32EntApplied[u32E],
                                                     g_stSync.astEntities[u32E].stReg.pvCtx);
    }
  }
  if ((NULL != g_stSync.pfOnApplied) && (u32Applied > 0u))
  {
    g_stSync.pfOnApplied("delta", u32Applied, g_stSync.pvUser);
  }
}

void sync__queue_or_dispatch_after_commit(dm_in const uint32 au32EntApplied[BF_SYNC_ENTITY_MAX],
                                          dm_in uint32 u32Applied)
{
  if (0u == u32Applied)
  {
    return;
  }
  if (DM_TRUE == dm_in_loop())
  {
    sync__dispatch_after_commit_now(au32EntApplied, u32Applied);
    return;
  }
  if (DM_TRUE == g_stSync.bTxLockInited)
  {
    uint32 u32E = 0u;
    dm_mutex_lock(&g_stSync.stTxLock);
    for (u32E = 0u; u32E < BF_SYNC_ENTITY_MAX; u32E++)
    {
      g_stSync.au32PendingAfterCommit[u32E] += au32EntApplied[u32E];
    }
    g_stSync.u32PendingAppliedTotal += u32Applied;
    dm_mutex_unlock(&g_stSync.stTxLock);
    sync__wake_main_loop();
  }
}

void sync__drain_pending_after_commit_main(void)
{
  uint32 au32After[BF_SYNC_ENTITY_MAX];
  uint32 u32Applied = 0u;

  if ((DM_TRUE != g_stSync.bInited) || (DM_TRUE != g_stSync.bTxLockInited) ||
      (DM_TRUE != dm_in_loop()))
  {
    return;
  }
  memset(au32After, 0, sizeof(au32After));
  dm_mutex_lock(&g_stSync.stTxLock);
  u32Applied = g_stSync.u32PendingAppliedTotal;
  if (u32Applied > 0u)
  {
    memcpy(au32After, g_stSync.au32PendingAfterCommit, sizeof(au32After));
    memset(g_stSync.au32PendingAfterCommit, 0, sizeof(g_stSync.au32PendingAfterCommit));
    g_stSync.u32PendingAppliedTotal = 0u;
  }
  dm_mutex_unlock(&g_stSync.stTxLock);
  if (u32Applied > 0u)
  {
    sync__dispatch_after_commit_now(au32After, u32Applied);
  }
}

int sync__tr_delta_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sync__delta_rx_job_st *pstJ = (sync__delta_rx_job_st *)pvUser;
  int iRc = DM_OK;
  if ((DM_TRUE != g_stSync.bInited) || (NULL == pstJ))
    return DM_OK;
  iRc = sync_apply_delta_frame(pstDb, pstJ->acPeerID, pstJ->pcPayload, (size_t)pstJ->u32Len);
  if (DM_OK == iRc)
  {
    pstJ->u32Applied = g_stSync.u32LastDeltaApplied;
    pstJ->u32Changed = g_stSync.u32LastDeltaChanged;
  }
  return iRc;
}

static void sync__tr_extract_delta_meta(dm_in const char *pcPayload, dm_in uint32 u32Len,
                                        dm_out char *pcOriginOut, dm_in size_t uOriginCap,
                                        dm_out char acKeyHex[DM_SHA256_HEX_SIZE])
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  char acKeySrc[256];
  const char *pcSrc = pcPayload;
  size_t uSrcLen = (size_t)u32Len;

  if ((NULL != pcOriginOut) && (uOriginCap > 0u))
  {
    pcOriginOut[0] = '\0';
  }
  memset(acKeyHex, 0, DM_SHA256_HEX_SIZE);
  if ((NULL == pcPayload) || (0u == u32Len))
  {
    return;
  }
  pstDoc = dm_json_read(pcPayload, (size_t)u32Len, BF_SYNC_FRAME_MAX, &iErr);
  if (NULL != pstDoc)
  {
    const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
    const char *pcOrig = dm_json_str(pstR, "/origin_dev", "");
    const char *pcFid = dm_json_str(pstR, "/frame_id", "");
    uint64 u64Epoch = dm_json_u64(pstR, "/epoch", 0u);
    uint64 u64Seq = dm_json_u64(pstR, "/seq", 0u);

    if ((NULL != pcOriginOut) && (uOriginCap > 0u) && ('\0' != pcOrig[0]))
    {
      bf_str_copy(pcOriginOut, uOriginCap, pcOrig);
    }
    if ('\0' != pcFid[0])
    {
      int iN = snprintf(acKeySrc, sizeof(acKeySrc), "fid:%s", pcFid);
      if ((iN > 0) && ((size_t)iN < sizeof(acKeySrc)))
      {
        pcSrc = acKeySrc;
        uSrcLen = (size_t)iN;
      }
    }
    else if (('\0' != pcOrig[0]) && (u64Seq > 0u))
    {
      int iN = snprintf(acKeySrc, sizeof(acKeySrc), "oseq:%s:%llu:%llu", pcOrig,
                        (unsigned long long)u64Epoch, (unsigned long long)u64Seq);
      if ((iN > 0) && ((size_t)iN < sizeof(acKeySrc)))
      {
        pcSrc = acKeySrc;
        uSrcLen = (size_t)iN;
      }
    }
    dm_json_doc_free(pstDoc);
  }
  (void)dm_sha256_buf(pcSrc, uSrcLen, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, acKeyHex, DM_SHA256_HEX_SIZE);
}

static bool_t sync__tr_seen_frame_check_add(dm_in const char acKeyHex[DM_SHA256_HEX_SIZE])
{
  uint32 u32I = 0u;
  uint32 u32Lim = (g_stSync.u32SeenFrameCnt < BF_SYNC_SEEN_FRAME_MAX) ? g_stSync.u32SeenFrameCnt
                                                                      : BF_SYNC_SEEN_FRAME_MAX;

  if ('\0' == acKeyHex[0])
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < u32Lim; u32I++)
  {
    if (0 == strcmp(g_stSync.aacSeenFrameKeys[u32I], acKeyHex))
    {
      return DM_TRUE;
    }
  }
  bf_str_copy(g_stSync.aacSeenFrameKeys[g_stSync.u32SeenFrameHead % BF_SYNC_SEEN_FRAME_MAX],
              DM_SHA256_HEX_SIZE, acKeyHex);
  g_stSync.u32SeenFrameHead = (g_stSync.u32SeenFrameHead + 1u) % BF_SYNC_SEEN_FRAME_MAX;
  if (g_stSync.u32SeenFrameCnt < BF_SYNC_SEEN_FRAME_MAX)
  {
    g_stSync.u32SeenFrameCnt++;
  }
  return DM_FALSE;
}

static void sync__tr_relay_delta_except(dm_in const char *pcFromPeerID,
                                        dm_in const char *pcOriginDevID, dm_in const char *pcJson,
                                        dm_in uint32 u32Len)
{
  uint32 u32I = 0u;
  uint32 u32Seq = (uint32)(++g_stSync.u64LocalSeq);

  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    bf__sync_peer_st *pstP = &g_stSync.astPeers[u32I];
    if ((DM_TRUE != pstP->bUsed) || (DM_TRUE != pstP->bAuthed) || (DM_TRUE != pstP->bConnected))
    {
      continue;
    }
    if ((NULL != pcFromPeerID) && (0 == strcmp(pstP->acPeerID, pcFromPeerID)))
    {
      continue;
    }
    if ((NULL != pcOriginDevID) && ('\0' != pcOriginDevID[0]) &&
        (0 == strcmp(pstP->acPeerID, pcOriginDevID)))
    {
      continue;
    }
    if (0 == strcmp(pstP->acPeerID, g_stSync.acLocalDevID))
    {
      continue;
    }
    (void)sync__send_framed_chan3(pstP->acPeerID, BF_SYNC_OP_DELTA, u32Seq, pcJson, u32Len);
  }
}

void sync__tr_delta_db_done(dm_in int iRc, dm_io void *pvUser)
{
  sync__delta_rx_job_st *pstJ = (sync__delta_rx_job_st *)pvUser;
  uint64 u64Now = 0u;
  uint64 u64PaceGen = 0u;
  int64 i64Ms = 0;

  if (NULL == pstJ)
    return;
  u64PaceGen = pstJ->u64PaceGen;
  u64Now = (uint64)bf_now_mono_ms();
  i64Ms = (u64Now >= pstJ->u64StartMonoMs) ? (int64)(u64Now - pstJ->u64StartMonoMs) : 0;
  sync__pace_log_slow("delta_apply", "-", pstJ->u32Applied, i64Ms);
  if (!((DM_OK == iRc) && (0u == pstJ->u32Changed) && (i64Ms <= 200)))
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "SYNC_DELTA_APPLY", .i32Rc = iRc, .i64Ms = i64Ms};
    if ((DM_OK != iRc) || (i64Ms > 200))
      BF_DFX_WARN_RL(&g_stSyncDeltaWarnRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                     "peer=%s items=%u changed=%u", pstJ->acPeerID, (unsigned)pstJ->u32Applied,
                     (unsigned)pstJ->u32Changed);
    else
      BF_DFX_INFO_RL(&g_stSyncDeltaInfoRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                     "peer=%s items=%u changed=%u", pstJ->acPeerID, (unsigned)pstJ->u32Applied,
                     (unsigned)pstJ->u32Changed);
  }
  if ((DM_OK == iRc) && (DM_TRUE == g_stSync.bInited))
  {
    sync__tr_digest_pull_on_delta_done(pstJ->acPeerID, pstJ->u32Changed);
    if (pstJ->u32Changed > 0u)
      sync__tr_relay_delta_except(pstJ->acPeerID, pstJ->acOriginDev, pstJ->pcPayload, pstJ->u32Len);
  }
  sync__tr_delta_job_free(pstJ);
  if (DM_TRUE == g_stSync.bInited)
    sync_drain_main_pending();
  sync__rx_pace_on_delta_done(u64PaceGen);
}

void sync__tr_submit_delta_rx(dm_in const char *pcPeerID, dm_in const char *pcPayload,
                              dm_in uint32 u32Len)
{
  char acOriginDev[BF_SYNC_DEV_CAP];
  char acKeyHex[DM_SHA256_HEX_SIZE];
  sync__delta_rx_job_st *pstJ = NULL;

  sync__tr_extract_delta_meta(pcPayload, u32Len, acOriginDev, sizeof(acOriginDev), acKeyHex);
  if ((('\0' != acOriginDev[0]) && (0 == strcmp(acOriginDev, g_stSync.acLocalDevID))) ||
      (DM_TRUE == sync__tr_seen_frame_check_add(acKeyHex)))
  {
    g_stSync.stStats.u64EchoSuppressed++;
    return;
  }
  pstJ = (sync__delta_rx_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return;
  bf_str_copy(pstJ->acPeerID, sizeof(pstJ->acPeerID), pcPeerID);
  bf_str_copy(pstJ->acOriginDev, sizeof(pstJ->acOriginDev), acOriginDev);
  pstJ->pcPayload = (char *)dm_malloc_tag((size_t)u32Len + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pcPayload)
  {
    dm_free_tag(pstJ);
    return;
  }
  memcpy(pstJ->pcPayload, pcPayload, u32Len);
  pstJ->pcPayload[u32Len] = '\0';
  pstJ->u32Len = u32Len;
  pstJ->u64StartMonoMs = (uint64)bf_now_mono_ms();
  sync__rx_pace_enqueue_delta(pstJ);
}

typedef struct sync__oplog_req_job
{
  char acPeerID[BF_SYNC_DEV_CAP];
  int64 i64SinceMs;
  uint64 u64StartMonoMs;
  bool_t bHasPagedEntities;
  bool_t bTombstonesOnly;
} sync__oplog_req_job_st;

int sync__tr_stage_chunk(dm_in const char *pcPeerID, dm_in const char *pcItems,
                         dm_in size_t uItemsLen, dm_io bf__sync_tx_frame_st **ppstHead,
                         dm_io bf__sync_tx_frame_st **ppstTail)
{
  char *pcFrame = NULL;
  size_t uLen = 0u;
  size_t uCap = uItemsLen + 320u;
  char acHead[320];
  uint64 u64Seq = ++g_stSync.u64LocalSeq;
  int iHL = 0;
  bf__sync_tx_frame_st *pstNode = NULL;

  pcFrame = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcFrame)
  {
    return DM_ALLOC;
  }
  pcFrame[0] = '\0';
  iHL = snprintf(acHead, sizeof(acHead),
                 "{\"type\":\"delta\",\"epoch\":%llu,\"seq\":%llu,\"origin_dev\":\"%s\","
                 "\"frame_id\":\"%s:%llu:%llu\",\"items\":[",
                 (unsigned long long)g_stSync.u64ClusterEpoch, (unsigned long long)u64Seq,
                 g_stSync.acLocalDevID, g_stSync.acLocalDevID,
                 (unsigned long long)g_stSync.u64ClusterEpoch, (unsigned long long)u64Seq);
  if ((iHL <= 0) || ((size_t)iHL >= sizeof(acHead)) ||
      !sync__buf_append(&pcFrame, &uLen, &uCap, acHead, (size_t)iHL) ||
      !sync__buf_append(&pcFrame, &uLen, &uCap, pcItems, uItemsLen) ||
      !sync__buf_append(&pcFrame, &uLen, &uCap, "]}", 2u))
  {
    dm_free_tag(pcFrame);
    return DM_ALLOC;
  }
  pstNode = sync__tx_frame_new(pcPeerID, BF_SYNC_OP_DELTA, (uint32)u64Seq, pcFrame, (uint32)uLen,
                               DM_TRUE);
  dm_free_tag(pcFrame);
  if (NULL == pstNode)
  {
    return DM_ALLOC;
  }
  if (NULL == *ppstTail)
  {
    *ppstHead = pstNode;
    *ppstTail = pstNode;
  }
  else
  {
    (*ppstTail)->pstNext = pstNode;
    *ppstTail = pstNode;
  }
  return DM_OK;
}

static int sync__tr_append_item(dm_in const char *pcPeerID, dm_in const char *pcItem,
                                dm_in size_t uItemLen, dm_io char **ppcItems,
                                dm_io size_t *puItemsLen, dm_io size_t *puItemsCap,
                                dm_io uint32 *pu32ChunkItems, dm_io bf__sync_tx_frame_st **ppstH,
                                dm_io bf__sync_tx_frame_st **ppstT)
{
  if ((uItemLen + 320u) > BF_SYNC_FRAME_MAX)
  {
    BF_DFX_WARN_RL(&g_stOplogOverRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "OPLOG_PULL_OVERSIZED", .i32Rc = DM_OVERFLOW}),
                   "peer=%s len=%llu", pcPeerID, (unsigned long long)uItemLen);
    return DM_OK;
  }
  if ((*pu32ChunkItems > 0u) && ((*puItemsLen + uItemLen + 320u) > BF_SYNC_FRAME_MAX))
  {
    int iRc = sync__tr_stage_chunk(pcPeerID, *ppcItems, *puItemsLen, ppstH, ppstT);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    *puItemsLen = 0u;
    (*ppcItems)[0] = '\0';
    *pu32ChunkItems = 0u;
  }
  if (((*pu32ChunkItems > 0u) && !sync__buf_append(ppcItems, puItemsLen, puItemsCap, ",", 1u)) ||
      !sync__buf_append(ppcItems, puItemsLen, puItemsCap, pcItem, uItemLen))
  {
    return DM_ALLOC;
  }
  (*pu32ChunkItems)++;
  return DM_OK;
}

static void sync__tr_append_tombstone_obj(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID,
                                          dm_in const char *pcObj, dm_in size_t uObjLen,
                                          dm_io char **ppcItems, dm_io size_t *puItemsLen,
                                          dm_io size_t *puItemsCap, dm_io uint32 *pu32ChunkItems,
                                          dm_io bf__sync_tx_frame_st **ppstH,
                                          dm_io bf__sync_tx_frame_st **ppstT)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcObj, uObjLen, 8192u, &iErr);
  const dm_json_val_t *pstRoot = NULL;
  const char *pcT = NULL;
  const char *pcU = NULL;
  int64 i64D = 0;
  char *pcBuf = NULL;
  size_t uBLen = 0u;
  size_t uBCap = 160u;
  char acTail[64];
  int iTL = 0;
  bf__sync_entity_st *pstEnt = NULL;

  if (NULL == pstDoc)
  {
    return;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcT = dm_json_str(pstRoot, "/entity_type", "");
  pcU = dm_json_str(pstRoot, "/uid", "");
  i64D = dm_json_int(pstRoot, "/deleted_ms", 0);
  if (('\0' == pcT[0]) || ('\0' == pcU[0]))
  {
    dm_json_doc_free(pstDoc);
    return;
  }
  pstEnt = sync__find_entity(pcT);
  if ((NULL != pstEnt) && (DM_FALSE == sync__proj_gate_allow_db(pstDb, pstEnt, pcU, NULL)))
  {
    dm_json_doc_free(pstDoc);
    return;
  }
  pcBuf = (char *)dm_malloc_tag(uBCap, DM_MEM_TAG_SCENARIO);
  if (NULL != pcBuf)
  {
    pcBuf[0] = '\0';
    iTL = snprintf(acTail, sizeof(acTail), ",\"op\":\"del\",\"deleted_ms\":%lld}", (long long)i64D);
    if (sync__buf_append(&pcBuf, &uBLen, &uBCap, "{\"entity_type\":", 15u) &&
        sync__append_json_escaped(&pcBuf, &uBLen, &uBCap, pcT) &&
        sync__buf_append(&pcBuf, &uBLen, &uBCap, ",\"uid\":", 7u) &&
        sync__append_json_escaped(&pcBuf, &uBLen, &uBCap, pcU) &&
        sync__buf_append(&pcBuf, &uBLen, &uBCap, acTail, (size_t)iTL))
    {
      (void)sync__tr_append_item(pcPeerID, pcBuf, uBLen, ppcItems, puItemsLen, puItemsCap,
                                 pu32ChunkItems, ppstH, ppstT);
    }
    dm_free_tag(pcBuf);
  }
  dm_json_doc_free(pstDoc);
}

static void sync__tr_collect_tombstones_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID,
                                           dm_in int64 i64SinceMs, dm_io char **ppcItems,
                                           dm_io size_t *puItemsLen, dm_io size_t *puItemsCap,
                                           dm_io uint32 *pu32ChunkItems,
                                           dm_io bf__sync_tx_frame_st **ppstH,
                                           dm_io bf__sync_tx_frame_st **ppstT)
{
  char *pcOplog = NULL;
  size_t uArrS = 0u;
  size_t uArrE = 0u;
  size_t uP = 0u;

  if (DM_OK != sync_oplog_pull_db(pstDb, pcPeerID, i64SinceMs, sync__now_ms(), &pcOplog))
  {
    return;
  }
  if ((NULL == pcOplog) ||
      !sync__extract_field_raw(pcOplog, strlen(pcOplog), "tombstones", &uArrS, &uArrE) ||
      ('[' != pcOplog[uArrS]))
  {
    if (NULL != pcOplog)
    {
      dm_free_tag(pcOplog);
    }
    return;
  }
  uP = uArrS + 1u;
  while (uP < uArrE)
  {
    size_t uObjEnd = 0u;
    uP = sync__skip_ws(pcOplog, uP, uArrE);
    if ((uP >= uArrE) || (']' == pcOplog[uP]) || !sync__scan_json_val(pcOplog, uArrE, uP, &uObjEnd))
    {
      break;
    }
    sync__tr_append_tombstone_obj(pstDb, pcPeerID, pcOplog + uP, uObjEnd - uP, ppcItems, puItemsLen,
                                  puItemsCap, pu32ChunkItems, ppstH, ppstT);
    uP = sync__skip_ws(pcOplog, uObjEnd, uArrE);
    if ((uP < uArrE) && (',' == pcOplog[uP]))
    {
      uP++;
    }
  }
  dm_free_tag(pcOplog);
}

void sync__tr_append_live_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID,
                                 dm_in const bf__sync_entity_st *pstEnt, dm_in const char *pcUid,
                                 dm_io char **ppcItems, dm_io size_t *puItemsLen,
                                 dm_io size_t *puItemsCap, dm_io uint32 *pu32ChunkItems,
                                 dm_io bf__sync_tx_frame_st **ppstH,
                                 dm_io bf__sync_tx_frame_st **ppstT)
{
  char *pcRaw = NULL;
  char *pcClean = NULL;
  char *pcItem = NULL;
  size_t uILen = 0u;
  size_t uICap = 256u;

  if (('\0' == pcUid[0]) || ((0 == strcmp(pstEnt->acType, "proj")) &&
                             (DM_FALSE == sync__proj_gate_allow_db(pstDb, pstEnt, pcUid, NULL))))
  {
    return;
  }
  if ((DM_OK != pstEnt->stReg.pfSerialize(pstDb, pcUid, &pcRaw, pstEnt->stReg.pvCtx)) ||
      (NULL == pcRaw))
  {
    return;
  }
  if (DM_FALSE == sync__proj_gate_allow_db(pstDb, pstEnt, pcUid, pcRaw))
  {
    dm_free_tag(pcRaw);
    return;
  }
  if ((strlen(pcRaw) > (BF_SYNC_FRAME_MAX - 512u)) ||
      (DM_OK != sync_strip_local_paths_json(pcRaw, &pcClean)))
  {
    BF_DFX_WARN_RL(&g_stOplogRawOverRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "OPLOG_PULL_RAW_OVERSIZED", .i32Rc = DM_OVERFLOW}),
                   "entity=%s uid=%s peer=%s", pstEnt->acType, pcUid, pcPeerID);
    dm_free_tag(pcRaw);
    return;
  }
  dm_free_tag(pcRaw);
  pcItem = (char *)dm_malloc_tag(uICap, DM_MEM_TAG_SCENARIO);
  if (NULL != pcItem)
  {
    pcItem[0] = '\0';
    if (sync__buf_append(&pcItem, &uILen, &uICap, "{\"entity_type\":", 15u) &&
        sync__append_json_escaped(&pcItem, &uILen, &uICap, pstEnt->acType) &&
        sync__buf_append(&pcItem, &uILen, &uICap, ",\"uid\":", 7u) &&
        sync__append_json_escaped(&pcItem, &uILen, &uICap, pcUid) &&
        sync__buf_append(&pcItem, &uILen, &uICap, ",\"op\":\"put\",\"payload\":", 22u) &&
        sync__buf_append(&pcItem, &uILen, &uICap, pcClean, strlen(pcClean)) &&
        sync__buf_append(&pcItem, &uILen, &uICap, "}", 1u))
    {
      (void)sync__tr_append_item(pcPeerID, pcItem, uILen, ppcItems, puItemsLen, puItemsCap,
                                 pu32ChunkItems, ppstH, ppstT);
    }
    dm_free_tag(pcItem);
  }
  dm_free_tag(pcClean);
}

static void sync__tr_collect_entity_live_db(dm_in dm_db_st *pstDb, dm_in const char *pcPeerID,
                                            dm_in const bf__sync_entity_st *pstEnt,
                                            dm_io char **ppcItems, dm_io size_t *puItemsLen,
                                            dm_io size_t *puItemsCap, dm_io uint32 *pu32ChunkItems,
                                            dm_io bf__sync_tx_frame_st **ppstH,
                                            dm_io bf__sync_tx_frame_st **ppstT)
{
  bf_sync_digest_st stDig;
  size_t uLen = 0u;
  size_t uP = 0u;

  if ((NULL == pstEnt->stReg.pfDigest) || (NULL == pstEnt->stReg.pfSerialize))
  {
    return;
  }
  memset(&stDig, 0, sizeof(stDig));
  if ((DM_OK != pstEnt->stReg.pfDigest(pstDb, &stDig, pstEnt->stReg.pvCtx)) ||
      (NULL == stDig.pcLiveUidsJson))
  {
    return;
  }
  uLen = strlen(stDig.pcLiveUidsJson);
  uP = sync__skip_ws(stDig.pcLiveUidsJson, 0u, uLen);
  if ((uP < uLen) && ('[' == stDig.pcLiveUidsJson[uP]))
  {
    uP++;
    while (uP < uLen)
    {
      size_t uEnd = 0u;
      char acUid[BF_SYNC_UID_CAP];
      size_t uDecLen = 0u;

      uP = sync__skip_ws(stDig.pcLiveUidsJson, uP, uLen);
      if ((uP >= uLen) || (']' == stDig.pcLiveUidsJson[uP]) ||
          !sync__scan_json_str(stDig.pcLiveUidsJson, uLen, uP, &uEnd))
      {
        break;
      }
      if (sync__json_unescape_str(stDig.pcLiveUidsJson + uP + 1u, (uEnd - uP) - 2u, acUid,
                                  sizeof(acUid), &uDecLen))
      {
        sync__tr_append_live_uid_db(pstDb, pcPeerID, pstEnt, acUid, ppcItems, puItemsLen,
                                    puItemsCap, pu32ChunkItems, ppstH, ppstT);
      }
      uP = sync__skip_ws(stDig.pcLiveUidsJson, uEnd, uLen);
      if ((uP < uLen) && (',' == stDig.pcLiveUidsJson[uP]))
      {
        uP++;
      }
    }
  }
  dm_free_tag(stDig.pcLiveUidsJson);
}

static void sync__tr_collect_all_live_db(dm_in dm_db_st *pstDb, dm_io sync__oplog_req_job_st *pstJ,
                                         dm_io char **ppcItems, dm_io size_t *puItemsLen,
                                         dm_io size_t *puItemsCap, dm_io uint32 *pu32ChunkItems,
                                         dm_io bf__sync_tx_frame_st **ppstHead,
                                         dm_io bf__sync_tx_frame_st **ppstTail)
{
  uint32 u32E = 0u;

  for (uint32 u32Pass = 0u; u32Pass < 2u; u32Pass++)
  {
    for (u32E = 0u; u32E < BF_SYNC_ENTITY_MAX; u32E++)
    {
      const bf__sync_entity_st *pstE = &g_stSync.astEntities[u32E];
      bool_t bLeaf = DM_FALSE;
      if (DM_FALSE == pstE->bUsed)
      {
        continue;
      }
      bLeaf =
          ((0 == strcmp(pstE->acType, "sec_gate_pending")) ||
           (0 == strcmp(pstE->acType, "acct_usage")) || (0 == strcmp(pstE->acType, "acct_budget")))
              ? DM_TRUE
              : DM_FALSE;
      if (((0u == u32Pass) && (DM_TRUE == bLeaf)) || ((1u == u32Pass) && (DM_FALSE == bLeaf)))
      {
        continue;
      }
      if (NULL != pstE->stReg.pfListPage)
      {
        pstJ->bHasPagedEntities = DM_TRUE;
        continue;
      }
      sync__tr_collect_entity_live_db(pstDb, pstJ->acPeerID, pstE, ppcItems, puItemsLen, puItemsCap,
                                      pu32ChunkItems, ppstHead, ppstTail);
    }
  }
}

static int sync__tr_oplog_req_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sync__oplog_req_job_st *pstJ = (sync__oplog_req_job_st *)pvUser;
  char *pcItems = NULL;
  size_t uItemsLen = 0u;
  size_t uItemsCap = 1024u;
  uint32 u32ChunkItems = 0u;
  bf__sync_tx_frame_st *pstHead = NULL;
  bf__sync_tx_frame_st *pstTail = NULL;

  pcItems = (char *)dm_malloc_tag(uItemsCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcItems)
  {
    return DM_ALLOC;
  }
  pcItems[0] = '\0';

  if ((pstJ->i64SinceMs > 0) && ((sync__now_ms() - pstJ->i64SinceMs) >= BF_SYNC_TOMBSTONE_KEEP_MS))
  {
    pstJ->i64SinceMs = 0;
  }
  sync__tr_collect_tombstones_db(pstDb, pstJ->acPeerID, pstJ->i64SinceMs, &pcItems, &uItemsLen,
                                 &uItemsCap, &u32ChunkItems, &pstHead, &pstTail);
  if (DM_FALSE == pstJ->bTombstonesOnly)
  {
    sync__tr_collect_all_live_db(pstDb, pstJ, &pcItems, &uItemsLen, &uItemsCap, &u32ChunkItems,
                                 &pstHead, &pstTail);
  }
  if (u32ChunkItems > 0u)
    (void)sync__tr_stage_chunk(pstJ->acPeerID, pcItems, uItemsLen, &pstHead, &pstTail);
  dm_free_tag(pcItems);
  if (NULL != pstHead)
    sync__tx_queue_append_and_wake(pstHead, pstTail);
  return DM_OK;
}

static void sync__tr_oplog_req_db_done(dm_in int iRc, dm_io void *pvUser)
{
  sync__oplog_req_job_st *pstJ = (sync__oplog_req_job_st *)pvUser;
  bool_t bStartPaged = DM_FALSE;
  int64 i64SinceMs = 0;
  char acPeer[BF_SYNC_DEV_CAP] = "";

  if (NULL != pstJ)
  {
    uint64 u64Now = (uint64)bf_now_mono_ms();
    int64 i64Ms = (u64Now >= pstJ->u64StartMonoMs) ? (int64)(u64Now - pstJ->u64StartMonoMs) : 0;
    bf__sync_peer_st *pstPeer =
        (DM_TRUE == g_stSync.bInited) ? sync__find_peer(pstJ->acPeerID) : NULL;
    if (NULL != pstPeer)
      pstPeer->bOplogInFlight = DM_FALSE;
    sync__pace_log_slow("oplog_pull", "-", 0u, i64Ms);
    if ((DM_OK != iRc) || (i64Ms > 200))
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "SYNC_OPLOG_PULL", .i32Rc = iRc, .i64Ms = i64Ms};
      BF_DFX_WARN_RL(&g_stSyncOplogWarnRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                     "peer=%s since_ms=%lld", pstJ->acPeerID, (long long)pstJ->i64SinceMs);
    }
    bStartPaged = ((DM_OK == iRc) && (DM_TRUE == pstJ->bHasPagedEntities)) ? DM_TRUE : DM_FALSE;
    if (DM_TRUE == bStartPaged)
    {
      bf_str_copy(acPeer, sizeof(acPeer), pstJ->acPeerID);
      i64SinceMs = pstJ->i64SinceMs;
    }
    dm_free_tag(pstJ);
  }
  if (DM_TRUE == g_stSync.bInited)
  {
    sync_drain_main_pending();
    if (DM_TRUE == bStartPaged)
      sync__page_catchup_start(acPeer, i64SinceMs);
  }
}

void sync__tr_submit_oplog_req(dm_in const char *pcPeerID, dm_in const char *pcPayload,
                               dm_in uint32 u32Len)
{
  int iErr = DM_OK;
  bf__sync_peer_st *pstPeer = sync__find_peer(pcPeerID);
  dm_json_doc_t *pstDoc = NULL;
  sync__oplog_req_job_st *pstJ = NULL;

  if ((NULL != pstPeer) && (DM_TRUE == pstPeer->bOplogInFlight))
    return;
  pstDoc = dm_json_read(pcPayload, (size_t)u32Len, 8192u, &iErr);
  pstJ = (sync__oplog_req_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL != pstJ)
  {
    bf_str_copy(pstJ->acPeerID, sizeof(pstJ->acPeerID), pcPeerID);
    if (NULL != pstDoc)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
      bool_t bTombOnly = dm_json_bool(pstR, "/tombstones_only", DM_FALSE);
      bool_t bNeedSnap = dm_json_bool(pstR, "/need_snapshot", DM_TRUE);
      pstJ->i64SinceMs = dm_json_int(pstR, "/since_ms", 0);
      pstJ->bTombstonesOnly =
          ((DM_TRUE == bTombOnly) || (DM_FALSE == bNeedSnap)) ? DM_TRUE : DM_FALSE;
    }
    pstJ->u64StartMonoMs = (uint64)bf_now_mono_ms();
    if (NULL != pstPeer)
      pstPeer->bOplogInFlight = DM_TRUE;
    if (DM_OK != dm_db_submit(sync__tr_oplog_req_db_job, sync__tr_oplog_req_db_done, pstJ))
    {
      if (NULL != pstPeer)
        pstPeer->bOplogInFlight = DM_FALSE;
      dm_free_tag(pstJ);
    }
  }
  if (NULL != pstDoc)
    dm_json_doc_free(pstDoc);
}

void sync__tr_handle_sync_op(dm_in const char *pcPeerID, dm_in uint16 u16OpID,
                             dm_in const char *pcPayload, dm_in uint32 u32Len)
{
  if (BF_SYNC_OP_DELTA == u16OpID)
  {
    sync__tr_submit_delta_rx(pcPeerID, pcPayload, u32Len);
  }
  else if (BF_SYNC_OP_DIGEST == u16OpID)
  {
    sync__tr_submit_digest_rx(pcPeerID, pcPayload, u32Len);
  }
  else if (BF_SYNC_OP_OPLOG_REQ == u16OpID)
  {
    sync__tr_submit_oplog_req(pcPeerID, pcPayload, u32Len);
  }
}

void sync__tr_send_oplog_req(dm_in const char *pcPeerID, dm_in int64 i64SinceMs)
{
  char acReq[160];
  int iLen = snprintf(acReq, sizeof(acReq), "{\"since_ms\":%lld,\"need_snapshot\":true}",
                      (long long)i64SinceMs);
  if ((iLen > 0) && ((size_t)iLen < sizeof(acReq)))
  {
    (void)sync__send_framed_chan3(pcPeerID, BF_SYNC_OP_OPLOG_REQ, (uint32)(++g_stSync.u64LocalSeq),
                                  acReq, (uint32)iLen);
  }
}

int bf_svc_sync_request_catchup(dm_in const char *pcPeerIDOpt)
{
  const char *pcTarget = NULL;

  if (DM_FALSE == sync__tr_is_running())
  {
    return DM_OK;
  }
  pcTarget =
      ((NULL != pcPeerIDOpt) && ('\0' != pcPeerIDOpt[0])) ? pcPeerIDOpt : g_stSync.acPrimaryDevID;
  if ((NULL == pcTarget) || ('\0' == pcTarget[0]) || (0 == strcmp(pcTarget, g_stSync.acLocalDevID)))
  {
    return DM_OK;
  }
  if (DM_TRUE == bf_svc_sync_is_direct_peer(pcTarget))
  {
    sync__tr_send_oplog_req(pcTarget, 0);
  }
  return DM_OK;
}

int sync__tr_gc_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  uint32 u32Purged = 0u;
  (void)pvUser;
  return sync_tombstone_gc_db(pstDb, 0, &u32Purged);
}

/* ========================================================================== */
/* HTTP /cluster/peer-info 轻量探针（堆分配安全排空 + 纯 OS TCP 直连）         */
/* ========================================================================== */

#define BF_SYNC_PROBE_TIMEOUT_MS 5000u
#define BF_SYNC_PROBE_HTTP_BUF_MAX 8192u

typedef struct bf__sync_probe_wr
{
  dm_write_st stReq;
  uint8 *pu8Buf;
} bf__sync_probe_wr_st;

typedef struct bf__sync_probe
{
  uint32 u32Slot;
  uint64 u64Gen;
  bool_t bTcpInited;
  bool_t bClosing;
  bool_t bUsedAlt;
  bool_t bGotPort;
  dm_tcp_st stTcp;
  dm_connect_st stConnReq;
  char acPeerID[BF_SYNC_DEV_CAP];
  char acHost[64];
  uint16 u16HttpPort;
  char acFoundRealID[BF_SYNC_DEV_CAP];
  uint16 u16FoundSyncPort;
  uint64 u64StartMonoMs;
  char acResp[BF_SYNC_PROBE_HTTP_BUF_MAX];
  size_t uRespLen;
  char acScratch[2048];
} bf__sync_probe_st;

static bf__sync_probe_st *g_apstProbes[BF_SYNC_PEER_MAX];

static void sync__tr_probe_write_done(dm_io dm_write_st *pstReq, dm_in int iStatus)
{
  bf__sync_probe_wr_st *pstWr = (bf__sync_probe_wr_st *)pstReq->data;
  (void)iStatus;
  if (NULL != pstWr)
  {
    if (NULL != pstWr->pu8Buf)
    {
      dm_free_tag(pstWr->pu8Buf);
    }
    dm_free_tag(pstWr);
  }
}

static void sync__tr_on_probe_closed(dm_io dm_handle_st *pstH)
{
  bf__sync_probe_st *pstP = (bf__sync_probe_st *)pstH->data;
  char acPeer[BF_SYNC_DEV_CAP];
  char acReal[BF_SYNC_DEV_CAP];
  uint16 u16Found = 0u;
  uint64 u64Gen = 0u;
  bool_t bUsedAlt = DM_FALSE;
  bool_t bGotPort = DM_FALSE;

  if (NULL == pstP)
  {
    sync__tr_closing_dec();
    return;
  }
  bf_str_copy(acPeer, sizeof(acPeer), pstP->acPeerID);
  bf_str_copy(acReal, sizeof(acReal), pstP->acFoundRealID);
  u16Found = pstP->u16FoundSyncPort;
  u64Gen = pstP->u64Gen;
  bUsedAlt = pstP->bUsedAlt;
  bGotPort = pstP->bGotPort;
  dm_free_tag(pstP);
  sync__tr_closing_dec();

  if ((DM_TRUE == sync__tr_is_running()) && (u64Gen == sync__tr_gen()))
  {
    sync__tr_on_probe_done(acPeer, ('\0' != acReal[0]) ? acReal : NULL, u16Found, bUsedAlt,
                           bGotPort);
  }
}

static void sync__tr_close_probe(dm_io bf__sync_probe_st *pstP)
{
  if ((NULL == pstP) || (DM_TRUE == pstP->bClosing))
  {
    return;
  }
  pstP->bClosing = DM_TRUE;
  if ((pstP->u32Slot < BF_SYNC_PEER_MAX) && (g_apstProbes[pstP->u32Slot] == pstP))
  {
    g_apstProbes[pstP->u32Slot] = NULL;
    sync__tr_tick_sync();
  }
  if (DM_TRUE == pstP->bTcpInited)
  {
    if (!dm_is_closing((dm_handle_st *)&pstP->stTcp))
    {
      (void)dm_read_stop((dm_stream_st *)&pstP->stTcp);
      sync__tr_closing_inc();
      dm_close((dm_handle_st *)&pstP->stTcp, sync__tr_on_probe_closed);
    }
  }
  else
  {
    dm_free_tag(pstP);
  }
}

static void sync__tr_probe_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug,
                                 dm_out dm_buf_st *pstB)
{
  bf__sync_probe_st *pstP = (bf__sync_probe_st *)pstH->data;
  (void)uSug;
  pstB->base = pstP->acScratch;
  pstB->len = sizeof(pstP->acScratch);
}

static void sync__tr_probe_parse_body(dm_io bf__sync_probe_st *pstP, dm_in const char *pcBody)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcBody, strlen(pcBody), 4096u, &iErr);
  const dm_json_val_t *pstPR = NULL;
  uint16 u16SP = 0u;
  const char *pcRealID = NULL;

  if (NULL == pstDoc)
  {
    return;
  }
  pstPR = dm_json_doc_root(pstDoc);
  u16SP = (uint16)dm_json_u64(pstPR, "/sync_port", 0u);
  pcRealID = dm_json_str(pstPR, "/device_id", "");
  if (u16SP > 0u)
  {
    pstP->u16FoundSyncPort = u16SP;
    bf_str_copy(pstP->acFoundRealID, sizeof(pstP->acFoundRealID), pcRealID);
    pstP->bGotPort = DM_TRUE;
  }
  dm_json_doc_free(pstDoc);
}

static void sync__tr_probe_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                                dm_in const dm_buf_st *pstB)
{
  bf__sync_probe_st *pstP = (bf__sync_probe_st *)pstS->data;
  if ((NULL == pstP) || (DM_TRUE == pstP->bClosing))
  {
    return;
  }
  if (nRead > 0)
  {
    size_t uAvail = sizeof(pstP->acResp) - 1u - pstP->uRespLen;
    size_t uCopy = ((size_t)nRead < uAvail) ? (size_t)nRead : uAvail;
    if (uCopy > 0u)
    {
      memcpy(pstP->acResp + pstP->uRespLen, pstB->base, uCopy);
      pstP->uRespLen += uCopy;
      pstP->acResp[pstP->uRespLen] = '\0';
    }
    return;
  }
  if (nRead < 0)
  {
    const char *pcBody = strstr(pstP->acResp, "\r\n\r\n");
    if (NULL != pcBody)
    {
      sync__tr_probe_parse_body(pstP, pcBody + 4);
    }
    sync__tr_close_probe(pstP);
  }
}

static void sync__tr_probe_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  bf__sync_probe_st *pstP = (bf__sync_probe_st *)pstReq->data;
  char acHttp[256];
  int iLen = 0;
  bf__sync_probe_wr_st *pstWr = NULL;
  dm_buf_st stBuf;

  if ((NULL == pstP) || (DM_TRUE == pstP->bClosing) || (iStatus < 0) ||
      (DM_FALSE == sync__tr_is_running()))
  {
    sync__tr_close_probe(pstP);
    return;
  }
  if (0 != dm_read_start((dm_stream_st *)&pstP->stTcp, sync__tr_probe_alloc, sync__tr_probe_read))
  {
    sync__tr_close_probe(pstP);
    return;
  }
  iLen = snprintf(acHttp, sizeof(acHttp),
                  "GET /cluster/peer-info HTTP/1.1\r\nHost: %s:%u\r\nConnection: close\r\n\r\n",
                  pstP->acHost, (unsigned)pstP->u16HttpPort);
  pstWr = (bf__sync_probe_wr_st *)dm_calloc_tag(1u, sizeof(*pstWr), DM_MEM_TAG_LINK_FRAME);
  if ((NULL == pstWr) || (iLen <= 0))
  {
    if (NULL != pstWr)
    {
      dm_free_tag(pstWr);
    }
    sync__tr_close_probe(pstP);
    return;
  }
  pstWr->pu8Buf = (uint8 *)dm_malloc_tag((size_t)iLen, DM_MEM_TAG_LINK_FRAME);
  if (NULL == pstWr->pu8Buf)
  {
    dm_free_tag(pstWr);
    sync__tr_close_probe(pstP);
    return;
  }
  memcpy(pstWr->pu8Buf, acHttp, (size_t)iLen);
  pstWr->stReq.data = pstWr;
  stBuf = dm_buf_init((char *)pstWr->pu8Buf, (unsigned int)iLen);
  if (0 !=
      dm_write(&pstWr->stReq, (dm_stream_st *)&pstP->stTcp, &stBuf, 1u, sync__tr_probe_write_done))
  {
    dm_free_tag(pstWr->pu8Buf);
    dm_free_tag(pstWr);
    sync__tr_close_probe(pstP);
  }
}

static void sync__tr_probe_connect_tcp(dm_in const char *pcPeerID, dm_in const char *pcDialIp,
                                       dm_in uint16 u16DialPort, dm_in const char *pcHostHdr,
                                       dm_in uint16 u16HttpPort, dm_in bool_t bUsedAlt)
{
  uint32 u32Slot = BF_SYNC_PEER_MAX;
  uint32 u32I = 0u;
  bf__sync_probe_st *pstP = NULL;
  struct sockaddr_in stAddr;

  memset(&stAddr, 0, sizeof(stAddr));
  if (0 != dm_ip4_addr(pcDialIp, (int)u16DialPort, &stAddr))
  {
    sync__tr_on_probe_done(pcPeerID, NULL, 0u, bUsedAlt, DM_FALSE);
    return;
  }
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    if (NULL == g_apstProbes[u32I])
    {
      u32Slot = u32I;
      break;
    }
  }
  if (u32Slot >= BF_SYNC_PEER_MAX)
  {
    sync__tr_on_probe_done(pcPeerID, NULL, 0u, bUsedAlt, DM_FALSE);
    return;
  }
  pstP = (bf__sync_probe_st *)dm_calloc_tag(1u, sizeof(*pstP), DM_MEM_TAG_UV_TCP);
  if (NULL == pstP)
  {
    sync__tr_on_probe_done(pcPeerID, NULL, 0u, bUsedAlt, DM_FALSE);
    return;
  }
  pstP->u32Slot = u32Slot;
  pstP->u64Gen = sync__tr_gen();
  pstP->bUsedAlt = bUsedAlt;
  bf_str_copy(pstP->acPeerID, sizeof(pstP->acPeerID), pcPeerID);
  bf_str_copy(pstP->acHost, sizeof(pstP->acHost), pcHostHdr);
  pstP->u16HttpPort = u16HttpPort;
  if (0 != dm_tcp_init(dm_default_loop(), &pstP->stTcp))
  {
    dm_free_tag(pstP);
    sync__tr_on_probe_done(pcPeerID, NULL, 0u, bUsedAlt, DM_FALSE);
    return;
  }
  pstP->bTcpInited = DM_TRUE;
  pstP->stTcp.data = pstP;
  pstP->stConnReq.data = pstP;
  pstP->u64StartMonoMs = (uint64)bf_now_mono_ms();
  g_apstProbes[u32Slot] = pstP;
  if (DM_FALSE == bf_svc_sync_transport_tick_armed())
  {
    sync__tr_tick_sync();
  }
  if (0 != dm_tcp_connect(&pstP->stConnReq, &pstP->stTcp, (const struct sockaddr *)&stAddr,
                          sync__tr_probe_on_connect))
  {
    sync__tr_close_probe(pstP);
  }
}

void sync__tr_start_http_probe(dm_in const char *pcPeerID, dm_in const char *pcHost,
                               dm_in uint16 u16HttpPort, dm_in bool_t bUsedAlt)
{
  if ((DM_FALSE == sync__tr_is_running()) || (0u == u16HttpPort) || (NULL == pcHost) ||
      ('\0' == pcHost[0]))
  {
    sync__tr_on_probe_done(pcPeerID, NULL, 0u, bUsedAlt, DM_FALSE);
    return;
  }
  sync__tr_probe_connect_tcp(pcPeerID, pcHost, u16HttpPort, pcHost, u16HttpPort, bUsedAlt);
}

void sync__tr_probes_tick(dm_in uint64 u64NowMono)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    bf__sync_probe_st *pstP = g_apstProbes[u32I];
    if ((NULL != pstP) && (DM_FALSE == pstP->bClosing) && (u64NowMono >= pstP->u64StartMonoMs) &&
        ((u64NowMono - pstP->u64StartMonoMs) >= (uint64)BF_SYNC_PROBE_TIMEOUT_MS))
    {
      sync__tr_close_probe(pstP);
    }
  }
}

void sync__tr_probes_cancel_peer(dm_in const char *pcPeerID)
{
  uint32 u32I = 0u;
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    bf__sync_probe_st *pstP = g_apstProbes[u32I];
    if ((NULL != pstP) && (DM_FALSE == pstP->bClosing) && (0 == strcmp(pstP->acPeerID, pcPeerID)))
    {
      sync__tr_close_probe(pstP);
    }
  }
}

void sync__tr_probes_stop_all(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    if (NULL != g_apstProbes[u32I])
    {
      sync__tr_close_probe(g_apstProbes[u32I]);
    }
  }
}

bool_t sync__tr_has_active_probes(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_SYNC_PEER_MAX; u32I++)
  {
    if ((NULL != g_apstProbes[u32I]) && (DM_FALSE == g_apstProbes[u32I]->bClosing))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}
