/**
 ******************************************************************************
 * @file    bf_rpc_preview_proxy.c
 * @brief   BF-1031 统一控制端 127.0.0.1 回环预览票据签发、/preview/lb/<ticket>/...
 *          HTTP 反向代理、HTML fetch/XHR 路径改写与集群 M3 Channel-2 (_lb_proxy) 转发。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.prev_proxy"

#include "bf_rpc_preview_proxy_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_dfx_log.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/codec.h>
#include <dm/crypto.h>
#include <dm/json.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_LB_TICKET_MAX 64u
#define BF_LB_REMOTE_WAIT_MAX 32u
#define BF_LB_TTL_DEFAULT_MS 600000LL
#define BF_LB_TTL_MIN_MS 10000LL
#define BF_LB_TTL_MAX_MS 1800000LL
#define BF_LB_MAX_USES_CAP 1000u
#define BF_LB_REMOTE_TIMEOUT_MS 15000u

typedef struct bf__lb_ticket
{
  bool_t bUsed;
  bool_t bRemote;
  bool_t bIpv6;
  uint16 u16Port;
  uint64 u64AuthEpoch;
  int64 i64IssuedMs;
  int64 i64ExpireMs;
  uint32 u32UsesLeft; /* 0 = unlimited within TTL */
  char acTicket[49];
  char acTargetDev[64];
} bf__lb_ticket_st;

typedef struct bf__lb_http_bridge
{
  dm_conn_id_t u64ConnID;
  uint16 u16Port;
  bool_t bIsHead;
  char acTicket[49];
  char acCors[96];
  char acReqHost[128];
} bf__lb_http_bridge_st;

typedef struct bf__lb_remote_waiter
{
  bool_t bUsed;
  uint32 u32Gen;
  dm_conn_id_t u64ConnID;
  uint16 u16Port;
  bool_t bIsHead;
  char acTargetDev[64];
  char acTicket[49];
  char acCors[96];
  char acReqHost[128];
} bf__lb_remote_waiter_st;

typedef struct bf__lb_remote_cb
{
  uint32 u32Slot;
  uint32 u32Gen;
} bf__lb_remote_cb_st;

typedef struct bf__lb_peer_rpc_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__lb_peer_rpc_ctx_st;

static bf__lb_ticket_st g_astLbTickets[BF_LB_TICKET_MAX];
static bf__lb_remote_waiter_st g_astLbWaiters[BF_LB_REMOTE_WAIT_MAX];
static uint32 g_u32LbWaitGen = 1u;
static bf_dfx_rl_bucket_st s_stLbReplyRl;
static bf_dfx_rl_bucket_st s_stLbDenyRl;

/* ======================== 统一 5696 入参分流 ======================== */

const char *bf__rpc_preview_extract_file_path(dm_in const dm_json_val_t *pstRoot)
{
  const char *pcFile = NULL;
  const char *pcTarget = NULL;
  if (NULL == pstRoot)
    return "";
  pcFile = dm_json_str(pstRoot, "/file_path", "");
  if ('\0' != pcFile[0])
    return pcFile;
  pcTarget = dm_json_str(pstRoot, "/target_url", "");
  if ('\0' == pcTarget[0])
    pcTarget = dm_json_str(pstRoot, "/url", "");
  if ((strlen(pcTarget) >= 7u) && (DM_TRUE == bf__lb_ieq_n(pcTarget, "file://", 7u)))
    return pcTarget;
  return "";
}

bool_t bf__rpc_lb_proxy_is_loopback_req(dm_in const dm_json_val_t *pstRoot)
{
  const char *pcTarget = NULL;
  if (NULL == pstRoot)
    return DM_FALSE;
  if (DM_TRUE == dm_json_bool(pstRoot, "/_lb_proxy", DM_FALSE))
    return DM_TRUE;
  pcTarget = dm_json_str(pstRoot, "/loopback_url", "");
  if ('\0' != pcTarget[0])
    return DM_TRUE;
  pcTarget = dm_json_str(pstRoot, "/target_url", "");
  if ('\0' == pcTarget[0])
    pcTarget = dm_json_str(pstRoot, "/url", "");
  if ('\0' == pcTarget[0])
    return DM_FALSE;
  return ((strlen(pcTarget) >= 7u) && (DM_TRUE == bf__lb_ieq_n(pcTarget, "file://", 7u))) ? DM_FALSE
                                                                                          : DM_TRUE;
}

/* ======================== 48-hex CSPRNG 短命令牌表 ======================== */

static bool_t bf__lb_is_hex48(dm_in const char *pcS)
{
  size_t uI = 0u;
  if (NULL == pcS)
    return DM_FALSE;
  for (uI = 0u; uI < 48u; uI++)
  {
    char c = pcS[uI];
    if (!(((c >= '0') && (c <= '9')) || ((c >= 'a') && (c <= 'f'))))
      return DM_FALSE;
  }
  return ('\0' == pcS[48u]) ? DM_TRUE : DM_FALSE;
}

static int64 bf__lb_clamp_ttl(dm_in int64 i64Opt)
{
  if (i64Opt <= 0)
    return BF_LB_TTL_DEFAULT_MS;
  if (i64Opt < BF_LB_TTL_MIN_MS)
    return BF_LB_TTL_MIN_MS;
  if (i64Opt > BF_LB_TTL_MAX_MS)
    return BF_LB_TTL_MAX_MS;
  return i64Opt;
}

static int bf__lb_ticket_mint(dm_in const char *pcTargetDev, dm_in bool_t bRemote,
                              dm_in bool_t bIpv6, dm_in uint16 u16Port, dm_in int64 i64TtlMsOpt,
                              dm_in uint32 u32MaxUsesOpt, dm_out char acTicketOut[49],
                              dm_out int64 *pi64TtlOut, dm_out uint32 *pu32UsesOut)
{
  uint8 au8Rand[24];
  char acHex[49];
  int64 i64Now = bf_now_utc_ms();
  int64 i64Ttl = bf__lb_clamp_ttl(i64TtlMsOpt);
  uint32 u32Uses = (u32MaxUsesOpt > BF_LB_MAX_USES_CAP) ? BF_LB_MAX_USES_CAP : u32MaxUsesOpt;
  uint64 u64Epoch = bf__rpc_session_auth_epoch();
  uint32 u32I = 0u;
  int32 i32Slot = -1, i32Oldest = 0;
  int iRc = DM_OK;

  memset(au8Rand, 0, sizeof(au8Rand));
  iRc = dm_crypto_random(au8Rand, sizeof(au8Rand));
  if (DM_OK != iRc)
    return iRc;
  iRc = dm_hex_encode(au8Rand, sizeof(au8Rand), acHex, sizeof(acHex), DM_HEX_FLAG_LOWER);
  dm_crypto_zero(au8Rand, sizeof(au8Rand));
  if (DM_OK != iRc)
    return iRc;

  for (u32I = 0u; u32I < BF_LB_TICKET_MAX; u32I++)
  {
    bf__lb_ticket_st *pstT = &g_astLbTickets[u32I];
    if ((DM_FALSE == pstT->bUsed) || (pstT->u64AuthEpoch != u64Epoch) ||
        (i64Now > pstT->i64ExpireMs))
    {
      i32Slot = (int32)u32I;
      break;
    }
    if (pstT->i64IssuedMs < g_astLbTickets[i32Oldest].i64IssuedMs)
      i32Oldest = (int32)u32I;
  }
  if (i32Slot < 0)
    i32Slot = i32Oldest;

  dm_crypto_zero(&g_astLbTickets[i32Slot], sizeof(g_astLbTickets[i32Slot]));
  g_astLbTickets[i32Slot].bUsed = DM_TRUE;
  g_astLbTickets[i32Slot].bRemote = bRemote;
  g_astLbTickets[i32Slot].bIpv6 = bIpv6;
  g_astLbTickets[i32Slot].u16Port = u16Port;
  g_astLbTickets[i32Slot].u64AuthEpoch = u64Epoch;
  g_astLbTickets[i32Slot].i64IssuedMs = i64Now;
  g_astLbTickets[i32Slot].i64ExpireMs = i64Now + i64Ttl;
  g_astLbTickets[i32Slot].u32UsesLeft = u32Uses;
  bf_str_copy(g_astLbTickets[i32Slot].acTicket, sizeof(g_astLbTickets[i32Slot].acTicket), acHex);
  bf_str_copy(g_astLbTickets[i32Slot].acTargetDev, sizeof(g_astLbTickets[i32Slot].acTargetDev),
              pcTargetDev);

  bf_str_copy(acTicketOut, 49u, acHex);
  dm_crypto_zero(acHex, sizeof(acHex));
  if (NULL != pi64TtlOut)
    *pi64TtlOut = i64Ttl;
  if (NULL != pu32UsesOut)
    *pu32UsesOut = u32Uses;
  return DM_OK;
}

static bool_t bf__lb_ticket_resolve(dm_in const char *pcTicket, dm_in bool_t bConsume,
                                    dm_out bf__lb_ticket_st *pstOut)
{
  int64 i64Now = bf_now_utc_ms();
  uint64 u64Epoch = bf__rpc_session_auth_epoch();
  uint32 u32I = 0u;

  if ((DM_FALSE == bf__lb_is_hex48(pcTicket)) || (NULL == pstOut))
    return DM_FALSE;
  for (u32I = 0u; u32I < BF_LB_TICKET_MAX; u32I++)
  {
    bf__lb_ticket_st *pstT = &g_astLbTickets[u32I];
    if (DM_FALSE == pstT->bUsed)
      continue;
    if (DM_TRUE == dm_crypto_const_eq(pstT->acTicket, pcTicket, 48u))
    {
      if ((pstT->u64AuthEpoch != u64Epoch) || (i64Now > pstT->i64ExpireMs))
      {
        dm_crypto_zero(pstT, sizeof(*pstT));
        return DM_FALSE;
      }
      *pstOut = *pstT;
      if ((DM_TRUE == bConsume) && (pstT->u32UsesLeft > 0u))
      {
        pstT->u32UsesLeft--;
        if (0u == pstT->u32UsesLeft)
          dm_crypto_zero(pstT, sizeof(*pstT));
      }
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

/* ======================== HTTP 响应、重定向与 HTML 改写 ======================== */

static void bf__lb_reply_ex(dm_in dm_conn_id_t u64ID, dm_in int iSt, dm_in const char *pcCt,
                            dm_in const dm_http_hdr_kv_st *pastHdrs, dm_in uint32 u32HdrCnt,
                            dm_in const void *pvBody, dm_in uint32 u32Len, dm_in bool_t bHead,
                            dm_in uint64 u64HeadLen)
{
  char acEffCt[160];
  const char *pcEffCt = bf__rpc_http_ensure_utf8_mime(pcCt, acEffCt, sizeof(acEffCt));
  int iRc = DM_OK;
  if (DM_TRUE == bHead)
  {
    dm_http_head_resp_st stHead = {iSt, pcEffCt, pastHdrs, u32HdrCnt, u64HeadLen, DM_FALSE};
    iRc = dm_http_reply_head_ex(u64ID, &stHead);
  }
  else
  {
    dm_http_resp_st stResp = {iSt, pcEffCt, pastHdrs, u32HdrCnt, pvBody, u32Len, DM_FALSE};
    iRc = dm_http_reply_ex(u64ID, &stResp);
  }
  if (DM_OK != iRc)
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "PREVIEW_LB_REPLY_FAIL", .i32Rc = iRc};
    BF_DFX_WARN_RL(&s_stLbReplyRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "status=%d len=%u", iSt,
                   (unsigned)u32Len);
  }
}

static void bf__lb_reply_txt(dm_in dm_conn_id_t u64ID, dm_in int iSt, dm_in const char *pcMsg)
{
  const char *pcUse = (NULL != pcMsg) ? pcMsg : "error";
  dm_http_hdr_kv_st astH[2] = {{"X-Content-Type-Options", "nosniff"},
                               {"Cache-Control", "no-store"}};
  bf__lb_reply_ex(u64ID, iSt, "text/plain; charset=utf-8", astH, 2u, pcUse, (uint32)strlen(pcUse),
                  DM_FALSE, 0u);
}

static bool_t bf__lb_host_hdr_ok(dm_in const char *pcH)
{
  size_t uI = 0u, uLen = (NULL != pcH) ? strlen(pcH) : 0u;
  if ((0u == uLen) || (uLen >= 128u))
    return DM_FALSE;
  for (uI = 0u; uI < uLen; uI++)
  {
    unsigned char uc = (unsigned char)pcH[uI];
    if (!(((uc >= 'a') && (uc <= 'z')) || ((uc >= 'A') && (uc <= 'Z')) ||
          ((uc >= '0') && (uc <= '9')) || ('.' == uc) || ('-' == uc) || (':' == uc) ||
          ('[' == uc) || (']' == uc)))
      return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf__lb_rewrite_location(dm_in const char *pcUpLoc, dm_in const char *pcTicket,
                                      dm_in uint16 u16Port, dm_out char *pcOut, dm_in size_t uCap)
{
  char acSelf1[64], acSelf2[64], acSelf3[64], acPath[512];
  const char *pcRel = NULL, *pcQ = NULL;
  size_t uPathLen = 0u;
  int iN = 0;

  if ((NULL == pcUpLoc) || ('\0' == pcUpLoc[0]) || (NULL == pcOut) || (0u == uCap) ||
      (DM_FALSE == bf__lb_hdr_ok(pcUpLoc)) || (NULL != strchr(pcUpLoc, '#')))
    return DM_FALSE;
  pcOut[0] = '\0';
  if (('/' == pcUpLoc[0]) && ('/' != pcUpLoc[1]) && ('\\' != pcUpLoc[1]))
  {
    pcRel = pcUpLoc;
  }
  else
  {
    (void)snprintf(acSelf1, sizeof(acSelf1), "http://127.0.0.1:%u/", (unsigned)u16Port);
    (void)snprintf(acSelf2, sizeof(acSelf2), "http://localhost:%u/", (unsigned)u16Port);
    (void)snprintf(acSelf3, sizeof(acSelf3), "http://[::1]:%u/", (unsigned)u16Port);
    if (DM_TRUE == bf__lb_ieq_n(pcUpLoc, acSelf1, strlen(acSelf1)))
      pcRel = pcUpLoc + strlen(acSelf1) - 1u;
    else if (DM_TRUE == bf__lb_ieq_n(pcUpLoc, acSelf2, strlen(acSelf2)))
      pcRel = pcUpLoc + strlen(acSelf2) - 1u;
    else if (DM_TRUE == bf__lb_ieq_n(pcUpLoc, acSelf3, strlen(acSelf3)))
      pcRel = pcUpLoc + strlen(acSelf3) - 1u;
    else
      return DM_FALSE;
  }
  if (('/' != pcRel[0]) || ('/' == pcRel[1]) || ('\\' == pcRel[1]))
    return DM_FALSE;
  pcQ = strchr(pcRel + 1u, '?');
  uPathLen = (NULL != pcQ) ? (size_t)(pcQ - (pcRel + 1u)) : strlen(pcRel + 1u);
  if (uPathLen >= sizeof(acPath))
    return DM_FALSE;
  memcpy(acPath, pcRel + 1u, uPathLen);
  acPath[uPathLen] = '\0';
  if (DM_FALSE == bf__lb_subpath_is_safe(acPath))
    return DM_FALSE;
  if ((NULL != pcQ) && ('\0' != pcQ[1]) && (DM_FALSE == bf__lb_query_ok(pcQ + 1u)))
    return DM_FALSE;
  iN = snprintf(pcOut, uCap, "/preview/lb/%s%s", pcTicket, pcRel);
  return ((iN > 0) && ((size_t)iN < uCap)) ? DM_TRUE : DM_FALSE;
}

static uint8 *bf__lb_inject_html_shim(dm_in const uint8 *pu8B, dm_in size_t uBL,
                                      dm_in const char *pcTicket, dm_out size_t *puNew)
{
  char acSh[768];
  int iSL = snprintf(
      acSh, sizeof(acSh),
      "<script>(function(){var P='/preview/lb/%s';function rw(u){return(typeof u==='string'&&"
      "u.charAt(0)==='/'&&u.charAt(1)!=='/'&&u.indexOf('/preview/lb/')!==0)?(P+u):u;}"
      "var f=window.fetch;if(f){window.fetch=function(i,o){if(typeof i==='string')i=rw(i);"
      "else if(i&&typeof i.url==='string'){var nu=rw(i.url);if(nu!==i.url)i=new Request(nu,i);}"
      "return f.call(this,i,o);};}var xo=XMLHttpRequest.prototype.open;"
      "XMLHttpRequest.prototype.open=function(m,u){arguments[1]=rw(u);"
      "return xo.apply(this,arguments);};})();</script>",
      pcTicket);
  size_t uI = 0u, uPre = 0u;
  uint8 *pu8O = NULL;
  if ((iSL <= 0) || ((size_t)iSL >= sizeof(acSh)))
    return NULL;
  for (uI = 0u; (uI + 5u) < uBL; uI++)
  {
    if (('<' == pu8B[uI]) && bf__lb_ieq_n((const char *)pu8B + uI + 1u, "head", 4u) &&
        (('>' == pu8B[uI + 5u]) || (' ' == pu8B[uI + 5u])))
    {
      const uint8 *pu8Gt = (const uint8 *)memchr(pu8B + uI + 5u, '>', uBL - (uI + 5u));
      if (NULL != pu8Gt)
        uPre = (size_t)((pu8Gt + 1) - pu8B);
      break;
    }
  }
  pu8O = (uint8 *)dm_malloc_tag(uBL + (size_t)iSL + 1u, BF_RPC_MEM_TAG);
  if (NULL == pu8O)
    return NULL;
  if (uPre > 0u)
    memcpy(pu8O, pu8B, uPre);
  memcpy(pu8O + uPre, acSh, (size_t)iSL);
  if (uBL > uPre)
    memcpy(pu8O + uPre + (size_t)iSL, pu8B + uPre, uBL - uPre);
  *puNew = uBL + (size_t)iSL;
  pu8O[*puNew] = '\0';
  return pu8O;
}

static void bf__lb_build_csp(dm_in const char *pcCt, dm_in const char *pcTicket,
                             dm_in const char *pcReqHost, dm_out char *pcCsp, dm_in size_t uCap)
{
  char acBase[256];
  if (bf__lb_ieq_n(pcCt, "text/html", 9u) || bf__lb_ieq_n(pcCt, "application/xhtml+xml", 21u))
  {
    if ((NULL != pcReqHost) && ('\0' != pcReqHost[0]))
      (void)snprintf(acBase, sizeof(acBase), "http://%s/preview/lb/%s/", pcReqHost, pcTicket);
    else
      (void)snprintf(acBase, sizeof(acBase), "/preview/lb/%s/", pcTicket);
    (void)snprintf(pcCsp, uCap,
                   "sandbox allow-scripts allow-forms; default-src 'none'; "
                   "script-src 'unsafe-inline' %s; style-src 'unsafe-inline' %s; "
                   "img-src data: blob: %s; font-src data: %s; media-src blob: %s; "
                   "connect-src %s; form-action %s; frame-src 'none'; object-src 'none'; "
                   "base-uri 'none'; frame-ancestors 'self' botflow://app file: http://127.0.0.1:* "
                   "http://localhost:*",
                   acBase, acBase, acBase, acBase, acBase, acBase, acBase);
    return;
  }
  if (bf__lb_ieq_n(pcCt, "image/svg+xml", 13u))
  {
    bf_str_copy(pcCsp, uCap,
                "sandbox; default-src 'none'; style-src 'unsafe-inline'; img-src data:");
    return;
  }
  bf_str_copy(pcCsp, uCap, "sandbox; default-src 'none'");
}

static void bf__lb_send_http_result(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcTicket,
                                    dm_in uint16 u16Port, dm_in const char *pcCors,
                                    dm_in const char *pcReqHost, dm_in bool_t bIsHead,
                                    dm_in const bf__lb_http_res_st *pstRes)
{
  dm_http_hdr_kv_st astHdrs[7];
  uint32 u32HdrCnt = 0u;
  char acCt[96], acLocOut[320], acCsp[2560];
  const uint8 *pu8Body = pstRes->pu8Body;
  size_t uBL = pstRes->uBodyLen;
  uint8 *pu8Sh = NULL;
  bool_t bIsRedir =
      ((301 == pstRes->iStatus) || (302 == pstRes->iStatus) || (303 == pstRes->iStatus) ||
       (307 == pstRes->iStatus) || (308 == pstRes->iStatus))
          ? DM_TRUE
          : DM_FALSE;

  bf_str_copy(acCt, sizeof(acCt),
              bf__lb_hdr_ok(pstRes->acContentType) ? pstRes->acContentType
                                                   : "application/octet-stream");
  if ((DM_TRUE == bIsRedir) && ('\0' != pstRes->acLocation[0]))
  {
    if (DM_FALSE ==
        bf__lb_rewrite_location(pstRes->acLocation, pcTicket, u16Port, acLocOut, sizeof(acLocOut)))
    {
      bf__lb_reply_txt(u64ConnID, 502, "blocked non-loopback redirect");
      return;
    }
    astHdrs[u32HdrCnt++] = (dm_http_hdr_kv_st){"Location", acLocOut};
  }
  bf__lb_build_csp(acCt, pcTicket, pcReqHost, acCsp, sizeof(acCsp));
  astHdrs[u32HdrCnt++] = (dm_http_hdr_kv_st){"Content-Security-Policy", acCsp};
  astHdrs[u32HdrCnt++] = (dm_http_hdr_kv_st){"X-Content-Type-Options", "nosniff"};
  astHdrs[u32HdrCnt++] = (dm_http_hdr_kv_st){"Cache-Control", "no-store"};
  astHdrs[u32HdrCnt++] = (dm_http_hdr_kv_st){"Referrer-Policy", "no-referrer"};
  if ((NULL != pcCors) && ('\0' != pcCors[0]))
  {
    astHdrs[u32HdrCnt++] = (dm_http_hdr_kv_st){"Access-Control-Allow-Origin", pcCors};
    astHdrs[u32HdrCnt++] = (dm_http_hdr_kv_st){"Vary", "Origin"};
  }
  if (DM_TRUE == bIsHead)
  {
    bf__lb_reply_ex(u64ConnID, pstRes->iStatus, acCt, astHdrs, u32HdrCnt, NULL, 0u, DM_TRUE,
                    (pstRes->i64ContentLen > 0) ? (uint64)pstRes->i64ContentLen : (uint64)uBL);
    return;
  }
  if ((200 == pstRes->iStatus) && (NULL != pu8Body) && (uBL > 0u) &&
      bf__lb_ieq_n(acCt, "text/html", 9u))
  {
    size_t uSL = 0u;
    pu8Sh = bf__lb_inject_html_shim(pu8Body, uBL, pcTicket, &uSL);
    if (NULL != pu8Sh)
    {
      pu8Body = pu8Sh;
      uBL = uSL;
    }
  }
  bf__lb_reply_ex(u64ConnID, pstRes->iStatus, acCt, astHdrs, u32HdrCnt, pu8Body, (uint32)uBL,
                  DM_FALSE, 0u);
  if (NULL != pu8Sh)
    dm_free_tag(pu8Sh);
}

/* ======================== 5696 统一签发 & 远端 Peer 执行 ======================== */

int bf__rpc_lb_proxy_mint_rpc(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcTargetUrl = NULL, *pcFilePath = NULL, *pcDev = NULL;
  bf__lb_parsed_url_st stParsed;
  char acTicket[49], acUrl[1200], acBaseUrl[96], acEffDev[64];
  int64 i64Ttl = 0;
  uint32 u32Uses = 0u;
  bool_t bRemote = DM_FALSE;
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (NULL == pstRoot)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid json");
    return DM_INVALID;
  }
  if (0u == (u32Role & (DM_ROLE_UI | DM_ROLE_CLI | DM_ROLE_MOBILE | DM_ROLE_PEER)))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "role not permitted");
    return DM_PERM;
  }
  pcFilePath = dm_json_str(pstRoot, "/file_path", "");
  pcTargetUrl = dm_json_str(pstRoot, "/loopback_url", "");
  if ('\0' == pcTargetUrl[0])
    pcTargetUrl = dm_json_str(pstRoot, "/target_url", "");
  if ('\0' == pcTargetUrl[0])
    pcTargetUrl = dm_json_str(pstRoot, "/url", "");
  if (('\0' != pcFilePath[0]) && ('\0' != pcTargetUrl[0]))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "file_path and target_url are mutually exclusive");
    return DM_INVALID;
  }

  iRc = bf__lb_parse_target_url(pcTargetUrl, &stParsed);
  if (DM_OK != iRc)
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "PREVIEW_LB_SSRF_DENY", .i32Rc = iRc};
    BF_DFX_WARN_RL(&s_stLbDenyRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "role=%u",
                   (unsigned)u32Role);
    bf__rpc_emit_err(pfDone, pvUser, iRc,
                     "only loopback http://127.0.0.1:<port>, http://localhost:<port>, or "
                     "http://[::1]:<port> allowed");
    return iRc;
  }

  pcDev = dm_json_str(pstRoot, "/exec_device_id", "");
  if ('\0' == pcDev[0])
    pcDev = dm_json_str(pstRoot, "/device_id", "");
  if (('\0' != pcDev[0]) && (0 != strcmp(pcDev, "local")) &&
      (0 != strcmp(pcDev, g_stLocalRpc.acLocalDeviceID)))
  {
    bRemote = DM_TRUE;
    bf_str_copy(acEffDev, sizeof(acEffDev), pcDev);
    if (DM_FALSE == bf_svc_sync_has_authed_peer(acEffDev))
    {
      bf__rpc_emit_err(pfDone, pvUser, BF_CLUSTER_E_DEVICE_OFFLINE,
                       "target execution device is offline");
      return BF_CLUSTER_E_DEVICE_OFFLINE;
    }
  }
  else
  {
    bRemote = DM_FALSE;
    bf_str_copy(acEffDev, sizeof(acEffDev), g_stLocalRpc.acLocalDeviceID);
    if (DM_TRUE == bf__lb_port_is_blocked(stParsed.u16Port))
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "loopback port targets botflow core internal port");
      return DM_PERM;
    }
  }

  memset(acTicket, 0, sizeof(acTicket));
  iRc = bf__lb_ticket_mint(
      acEffDev, bRemote, stParsed.bIpv6, stParsed.u16Port, dm_json_int(pstRoot, "/ttl_ms", 0),
      (uint32)dm_json_u64(pstRoot, "/max_uses", 0u), acTicket, &i64Ttl, &u32Uses);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, "failed to mint loopback preview ticket");
    return iRc;
  }

  (void)snprintf(acBaseUrl, sizeof(acBaseUrl), "/preview/lb/%s/", acTicket);
  if ('\0' != stParsed.acQuery[0])
    (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/%s?%s", acTicket, stParsed.acPath,
                   stParsed.acQuery);
  else
    (void)snprintf(acUrl, sizeof(acUrl), "/preview/lb/%s/%s", acTicket, stParsed.acPath);

  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_str(&stB, DM_FALSE, "mode", "loopback_proxy");
  bf__jbuf_kv_str(&stB, DM_TRUE, "token", acTicket);
  bf__jbuf_kv_str(&stB, DM_TRUE, "ticket", acTicket);
  bf__jbuf_kv_str(&stB, DM_TRUE, "url", acUrl);
  bf__jbuf_kv_str(&stB, DM_TRUE, "preview_url", acUrl);
  bf__jbuf_kv_str(&stB, DM_TRUE, "base_url", acBaseUrl);
  bf__jbuf_kv_str(&stB, DM_TRUE, "target_device_id", acEffDev);
  bf__jbuf_kv_str(&stB, DM_TRUE, "source_device_id", acEffDev);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "target_port", (uint64)stParsed.u16Port);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "is_local", (DM_FALSE == bRemote) ? DM_TRUE : DM_FALSE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "can_inline_preview", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "mime_type", "text/html; charset=utf-8");
  bf__jbuf_kv_i64(&stB, DM_TRUE, "ttl_ms", i64Ttl);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "max_uses", (uint64)u32Uses);
  bf__jbuf_append(&stB, "}");
  dm_crypto_zero(acTicket, sizeof(acTicket));
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

static void bf__lb_peer_exec_done(dm_in int iHttpErr, dm_in const char *pcErrMsg,
                                  dm_in const bf__lb_http_res_st *pstRes, dm_io void *pvUser)
{
  bf__lb_peer_rpc_ctx_st *pstC = (bf__lb_peer_rpc_ctx_st *)pvUser;
  bf_jbuf_st stB;
  char *pcB64 = NULL;

  if (NULL == pstC)
    return;
  if ((0 != iHttpErr) || (NULL == pstRes))
  {
    int iCode = (403 == iHttpErr) ? DM_PERM : ((504 == iHttpErr) ? DM_TIMEOUT : DM_IO);
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iCode,
                     (NULL != pcErrMsg) ? pcErrMsg : "remote loopback proxy failed");
    dm_free_tag(pstC);
    return;
  }
  if ((NULL != pstRes->pu8Body) && (pstRes->uBodyLen > 0u))
  {
    size_t uCap = dm_base64_encode_size(pstRes->uBodyLen, DM_BASE64_FLAG_STANDARD);
    if ((0u == uCap) || (NULL == (pcB64 = (char *)dm_malloc_tag(uCap, BF_RPC_MEM_TAG))) ||
        (DM_OK !=
         dm_base64_encode(pstRes->pu8Body, pstRes->uBodyLen, pcB64, uCap, DM_BASE64_FLAG_STANDARD)))
    {
      if (NULL != pcB64)
        dm_free_tag(pcB64);
      bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, DM_ALLOC, "failed to encode loopback body");
      dm_free_tag(pstC);
      return;
    }
  }

  bf__jbuf_init(&stB, 256u + ((NULL != pcB64) ? strlen(pcB64) : 0u));
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_i64(&stB, DM_FALSE, "status", (int64)pstRes->iStatus);
  bf__jbuf_kv_str(&stB, DM_TRUE, "content_type", pstRes->acContentType);
  bf__jbuf_kv_str(&stB, DM_TRUE, "location", pstRes->acLocation);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "content_length",
                  (pstRes->i64ContentLen >= 0) ? pstRes->i64ContentLen : (int64)pstRes->uBodyLen);
  bf__jbuf_kv_str(&stB, DM_TRUE, "body_b64", (NULL != pcB64) ? pcB64 : "");
  bf__jbuf_append(&stB, "}");
  if (NULL != pcB64)
    dm_free_tag(pcB64);
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  dm_free_tag(pstC);
}

int bf__rpc_lb_proxy_handle_peer_rpc(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                     dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  uint64 u64Port = 0u;
  const char *pcMethod = NULL, *pcPath = NULL, *pcQuery = NULL, *pcCt = NULL, *pcAcc = NULL;
  const char *pcB64 = NULL;
  uint8 *pu8Body = NULL;
  size_t uBodyLen = 0u;
  bf__lb_peer_rpc_ctx_st *pstC = NULL;
  bf__lb_exec_req_st stReq;
  int iRc = DM_OK;

  if (0u == (u32Role & DM_ROLE_PEER))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "_lb_proxy requires DM_ROLE_PEER");
    return DM_PERM;
  }
  if (NULL == pstRoot)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid json");
    return DM_INVALID;
  }
  u64Port = dm_json_u64(pstRoot, "/port", 0u);
  pcMethod = dm_json_str(pstRoot, "/method", "GET");
  pcPath = dm_json_str(pstRoot, "/path", "");
  pcQuery = dm_json_str(pstRoot, "/query", "");
  pcCt = dm_json_str(pstRoot, "/content_type", "");
  pcAcc = dm_json_str(pstRoot, "/accept", "");
  pcB64 = dm_json_str(pstRoot, "/body_b64", "");

  if ((0u == u64Port) || (u64Port > 65535u) || (DM_TRUE == bf__lb_port_is_blocked((uint16)u64Port)))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "invalid or blocked loopback port");
    return DM_PERM;
  }
  if (DM_FALSE == bf__lb_method_allowed(pcMethod))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "method not allowed");
    return DM_INVALID;
  }
  if ((DM_FALSE == bf__lb_subpath_is_safe(pcPath)) ||
      (('\0' != pcQuery[0]) && (DM_FALSE == bf__lb_query_ok(pcQuery))))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_TOOL_E_PATH_ESCAPE, "forbidden loopback path");
    return BF_TOOL_E_PATH_ESCAPE;
  }
  if ('\0' != pcB64[0])
  {
    size_t uB64Len = strlen(pcB64);
    size_t uMaxOut = dm_base64_decode_max_size(uB64Len);
    if ((0u == uMaxOut) || (uMaxOut > BF_LB_REMOTE_REQ_MAX))
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_OVERFLOW, "loopback request body too large");
      return DM_OVERFLOW;
    }
    pu8Body = (uint8 *)dm_malloc_tag(uMaxOut, BF_RPC_MEM_TAG);
    if (NULL == pu8Body)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    uBodyLen = uMaxOut;
    if (DM_OK != dm_base64_decode(pcB64, uB64Len, pu8Body, &uBodyLen, DM_BASE64_FLAG_STANDARD))
    {
      dm_free_tag(pu8Body);
      bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid body_b64");
      return DM_INVALID;
    }
  }

  pstC = (bf__lb_peer_rpc_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    if (NULL != pu8Body)
      dm_free_tag(pu8Body);
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;

  memset(&stReq, 0, sizeof(stReq));
  stReq.bIpv6 = dm_json_bool(pstRoot, "/ipv6", DM_FALSE);
  stReq.u16Port = (uint16)u64Port;
  stReq.uMaxRespBytes = BF_LB_REMOTE_RESP_MAX;
  stReq.pcMethod = pcMethod;
  stReq.pcSubPath = pcPath;
  stReq.pcQuery = pcQuery;
  stReq.pcContentType = pcCt;
  stReq.pcAccept = pcAcc;
  stReq.pu8Body = pu8Body;
  stReq.uBodyLen = uBodyLen;

  iRc = bf__lb_exec_local(&stReq, bf__lb_peer_exec_done, pstC);
  if (NULL != pu8Body)
  {
    dm_crypto_zero(pu8Body, uBodyLen);
    dm_free_tag(pu8Body);
  }
  return iRc;
}

/* ======================== HTTP /preview/lb/<ticket>/... 入口 ======================== */

static void bf__lb_local_http_done(dm_in int iHttpErr, dm_in const char *pcErrMsg,
                                   dm_in const bf__lb_http_res_st *pstRes, dm_io void *pvUser)
{
  bf__lb_http_bridge_st *pstBr = (bf__lb_http_bridge_st *)pvUser;
  if (NULL == pstBr)
    return;
  if ((0 != iHttpErr) || (NULL == pstRes))
    bf__lb_reply_txt(pstBr->u64ConnID, (iHttpErr > 0) ? iHttpErr : 502,
                     (NULL != pcErrMsg) ? pcErrMsg : "bad gateway");
  else
    bf__lb_send_http_result(pstBr->u64ConnID, pstBr->acTicket, pstBr->u16Port, pstBr->acCors,
                            pstBr->acReqHost, pstBr->bIsHead, pstRes);
  dm_crypto_zero(pstBr->acTicket, sizeof(pstBr->acTicket));
  dm_free_tag(pstBr);
}

static void bf__lb_remote_waiter_clear(dm_io bf__lb_remote_waiter_st *pstW)
{
  uint32 u32Next = ++g_u32LbWaitGen;
  dm_crypto_zero(pstW, sizeof(*pstW));
  pstW->u32Gen = u32Next;
}

static void bf__lb_remote_rpc_done(dm_in int iRc, dm_in const char *pcRespJson,
                                   dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__lb_remote_cb_st *pstCb = (bf__lb_remote_cb_st *)pvUser;
  bf__lb_remote_waiter_st stSnap;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcB64 = NULL;
  uint8 *pu8Body = NULL;
  size_t uBodyLen = 0u;
  bf__lb_http_res_st stRes;

  if (NULL == pstCb)
    return;
  if ((pstCb->u32Slot >= BF_LB_REMOTE_WAIT_MAX) ||
      (DM_FALSE == g_astLbWaiters[pstCb->u32Slot].bUsed) ||
      (g_astLbWaiters[pstCb->u32Slot].u32Gen != pstCb->u32Gen))
  {
    dm_free_tag(pstCb);
    return;
  }
  stSnap = g_astLbWaiters[pstCb->u32Slot];
  bf__lb_remote_waiter_clear(&g_astLbWaiters[pstCb->u32Slot]);
  dm_free_tag(pstCb);

  if ((DM_OK != iRc) || (NULL == pcRespJson) || (0u == uRespLen))
  {
    int iSt = (DM_TIMEOUT == iRc)
                  ? 504
                  : ((DM_PERM == iRc) ? 403 : ((BF_CLUSTER_E_DEVICE_OFFLINE == iRc) ? 503 : 502));
    bf__lb_reply_txt(stSnap.u64ConnID, iSt, "remote loopback proxy failed");
    dm_crypto_zero(stSnap.acTicket, sizeof(stSnap.acTicket));
    return;
  }

  pstDoc = dm_json_read(pcRespJson, uRespLen, BF_CHAN_MAX_FRAME_RPC, NULL);
  pstR = (NULL != pstDoc) ? dm_json_doc_root(pstDoc) : NULL;
  if (NULL == pstR)
  {
    if (NULL != pstDoc)
      dm_json_doc_free(pstDoc);
    bf__lb_reply_txt(stSnap.u64ConnID, 502, "invalid remote proxy response");
    dm_crypto_zero(stSnap.acTicket, sizeof(stSnap.acTicket));
    return;
  }

  memset(&stRes, 0, sizeof(stRes));
  stRes.iStatus = (int)dm_json_int(pstR, "/status", 502);
  stRes.i64ContentLen = dm_json_int(pstR, "/content_length", -1);
  bf_str_copy(stRes.acContentType, sizeof(stRes.acContentType),
              dm_json_str(pstR, "/content_type", "application/octet-stream"));
  bf_str_copy(stRes.acLocation, sizeof(stRes.acLocation), dm_json_str(pstR, "/location", ""));
  pcB64 = dm_json_str(pstR, "/body_b64", "");

  if ((DM_FALSE == stSnap.bIsHead) && ('\0' != pcB64[0]))
  {
    size_t uB64Len = strlen(pcB64);
    size_t uMaxOut = dm_base64_decode_max_size(uB64Len);
    if ((0u == uMaxOut) || (uMaxOut > BF_LB_REMOTE_RESP_MAX) ||
        (NULL == (pu8Body = (uint8 *)dm_malloc_tag(uMaxOut, BF_RPC_MEM_TAG))))
    {
      dm_json_doc_free(pstDoc);
      bf__lb_reply_txt(stSnap.u64ConnID, 502, "remote body decode error");
      dm_crypto_zero(stSnap.acTicket, sizeof(stSnap.acTicket));
      return;
    }
    uBodyLen = uMaxOut;
    if (DM_OK != dm_base64_decode(pcB64, uB64Len, pu8Body, &uBodyLen, DM_BASE64_FLAG_STANDARD))
    {
      dm_free_tag(pu8Body);
      dm_json_doc_free(pstDoc);
      bf__lb_reply_txt(stSnap.u64ConnID, 502, "remote body base64 invalid");
      dm_crypto_zero(stSnap.acTicket, sizeof(stSnap.acTicket));
      return;
    }
    stRes.pu8Body = pu8Body;
    stRes.uBodyLen = uBodyLen;
  }
  dm_json_doc_free(pstDoc);

  bf__lb_send_http_result(stSnap.u64ConnID, stSnap.acTicket, stSnap.u16Port, stSnap.acCors,
                          stSnap.acReqHost, stSnap.bIsHead, &stRes);
  if (NULL != pu8Body)
    dm_free_tag(pu8Body);
  dm_crypto_zero(stSnap.acTicket, sizeof(stSnap.acTicket));
}

static void bf__lb_dispatch_remote_http(dm_in const dm_http_req_st *pstReq,
                                        dm_in const bf__lb_ticket_st *pstTik,
                                        dm_in const char *pcSub, dm_in const char *pcCors,
                                        dm_in const char *pcReqHost)
{
  bf_jbuf_st stRpc;
  char *pcB64 = NULL;
  uint32 u32Slot = BF_LB_REMOTE_WAIT_MAX, u32I = 0u;
  bf__lb_remote_cb_st *pstCb = NULL;
  const char *pcAcc = dm_http_req_header_get(pstReq, "Accept");
  int iRc = DM_OK;

  if (pstReq->u32BodyLen > BF_LB_REMOTE_REQ_MAX)
  {
    bf__lb_reply_txt(pstReq->u64ConnID, 413, "request body exceeds 512KiB remote proxy limit");
    return;
  }
  if (DM_FALSE == bf_svc_sync_has_authed_peer(pstTik->acTargetDev))
  {
    bf__lb_reply_txt(pstReq->u64ConnID, 503, "target execution device is offline");
    return;
  }
  for (u32I = 0u; u32I < BF_LB_REMOTE_WAIT_MAX; u32I++)
  {
    if (DM_FALSE == g_astLbWaiters[u32I].bUsed)
    {
      u32Slot = u32I;
      break;
    }
  }
  if (BF_LB_REMOTE_WAIT_MAX == u32Slot)
  {
    bf__lb_reply_txt(pstReq->u64ConnID, 503, "remote preview proxy busy");
    return;
  }

  if ((NULL != pstReq->pu8Body) && (pstReq->u32BodyLen > 0u))
  {
    size_t uCap = dm_base64_encode_size((size_t)pstReq->u32BodyLen, DM_BASE64_FLAG_STANDARD);
    if ((0u == uCap) || (NULL == (pcB64 = (char *)dm_malloc_tag(uCap, BF_RPC_MEM_TAG))) ||
        (DM_OK != dm_base64_encode(pstReq->pu8Body, (size_t)pstReq->u32BodyLen, pcB64, uCap,
                                   DM_BASE64_FLAG_STANDARD)))
    {
      if (NULL != pcB64)
        dm_free_tag(pcB64);
      bf__lb_reply_txt(pstReq->u64ConnID, 500, "oom");
      return;
    }
  }

  pstCb = (bf__lb_remote_cb_st *)dm_calloc_tag(1u, sizeof(*pstCb), BF_RPC_MEM_TAG);
  if (NULL == pstCb)
  {
    if (NULL != pcB64)
      dm_free_tag(pcB64);
    bf__lb_reply_txt(pstReq->u64ConnID, 500, "oom");
    return;
  }

  bf__jbuf_init(&stRpc, 384u + ((NULL != pcB64) ? strlen(pcB64) : 0u));
  bf__jbuf_append(&stRpc, "{\"_lb_proxy\":true");
  bf__jbuf_kv_u64(&stRpc, DM_TRUE, "port", (uint64)pstTik->u16Port);
  bf__jbuf_kv_bool(&stRpc, DM_TRUE, "ipv6", pstTik->bIpv6);
  bf__jbuf_kv_str(&stRpc, DM_TRUE, "method", pstReq->pcMethod);
  bf__jbuf_kv_str(&stRpc, DM_TRUE, "path", pcSub);
  if ((NULL != pstReq->pcQuery) && ('\0' != pstReq->pcQuery[0]) && bf__lb_query_ok(pstReq->pcQuery))
    bf__jbuf_kv_str(&stRpc, DM_TRUE, "query", pstReq->pcQuery);
  if ((NULL != pstReq->pcContentType) && bf__lb_hdr_ok(pstReq->pcContentType))
    bf__jbuf_kv_str(&stRpc, DM_TRUE, "content_type", pstReq->pcContentType);
  if ((NULL != pcAcc) && bf__lb_hdr_ok(pcAcc))
    bf__jbuf_kv_str(&stRpc, DM_TRUE, "accept", pcAcc);
  if (NULL != pcB64)
    bf__jbuf_kv_str(&stRpc, DM_TRUE, "body_b64", pcB64);
  bf__jbuf_append(&stRpc, "}");
  if (NULL != pcB64)
    dm_free_tag(pcB64);
  if ((DM_TRUE == stRpc.bOom) || (NULL == stRpc.pcBuf))
  {
    bf__jbuf_fini(&stRpc);
    dm_free_tag(pstCb);
    bf__lb_reply_txt(pstReq->u64ConnID, 500, "oom");
    return;
  }

  memset(&g_astLbWaiters[u32Slot], 0, sizeof(g_astLbWaiters[u32Slot]));
  g_astLbWaiters[u32Slot].bUsed = DM_TRUE;
  g_astLbWaiters[u32Slot].u32Gen = ++g_u32LbWaitGen;
  g_astLbWaiters[u32Slot].u64ConnID = pstReq->u64ConnID;
  g_astLbWaiters[u32Slot].u16Port = pstTik->u16Port;
  g_astLbWaiters[u32Slot].bIsHead = (0 == strcmp(pstReq->pcMethod, "HEAD")) ? DM_TRUE : DM_FALSE;
  bf_str_copy(g_astLbWaiters[u32Slot].acTargetDev, sizeof(g_astLbWaiters[u32Slot].acTargetDev),
              pstTik->acTargetDev);
  bf_str_copy(g_astLbWaiters[u32Slot].acTicket, sizeof(g_astLbWaiters[u32Slot].acTicket),
              pstTik->acTicket);
  if (NULL != pcCors)
    bf_str_copy(g_astLbWaiters[u32Slot].acCors, sizeof(g_astLbWaiters[u32Slot].acCors), pcCors);
  if (NULL != pcReqHost)
    bf_str_copy(g_astLbWaiters[u32Slot].acReqHost, sizeof(g_astLbWaiters[u32Slot].acReqHost),
                pcReqHost);
  pstCb->u32Slot = u32Slot;
  pstCb->u32Gen = g_astLbWaiters[u32Slot].u32Gen;

  iRc = bf_svc_sync_rpc_call_peer_checked(pstTik->acTargetDev, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, 0u,
                                          stRpc.pcBuf, stRpc.uLen, BF_LB_REMOTE_TIMEOUT_MS,
                                          bf__lb_remote_rpc_done, pstCb);
  bf__jbuf_fini(&stRpc);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstCb);
    bf__lb_remote_waiter_clear(&g_astLbWaiters[u32Slot]);
    bf__lb_reply_txt(pstReq->u64ConnID, 503, "remote loopback rpc dispatch failed");
  }
}

static void bf__lb_reply_options(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcCors)
{
  dm_http_hdr_kv_st astH[4];
  uint32 u32Cnt = 0u;
  if ((NULL != pcCors) && ('\0' != pcCors[0]))
  {
    astH[u32Cnt++] = (dm_http_hdr_kv_st){"Access-Control-Allow-Origin", pcCors};
    astH[u32Cnt++] = (dm_http_hdr_kv_st){"Access-Control-Allow-Methods",
                                         "GET,HEAD,POST,PUT,DELETE,PATCH,OPTIONS"};
    astH[u32Cnt++] = (dm_http_hdr_kv_st){"Access-Control-Allow-Headers", "Content-Type,Accept"};
    astH[u32Cnt++] = (dm_http_hdr_kv_st){"Vary", "Origin"};
  }
  else
  {
    astH[u32Cnt++] = (dm_http_hdr_kv_st){"Cache-Control", "no-store"};
  }
  bf__lb_reply_ex(u64ConnID, 204, "text/plain", astH, u32Cnt, NULL, 0u, DM_FALSE, 0u);
}

static void bf__lb_dispatch_local_http(dm_in const dm_http_req_st *pstReq,
                                       dm_in const bf__lb_ticket_st *pstTik,
                                       dm_in const char *pcSub, dm_in const char *pcCors,
                                       dm_in const char *pcReqHost)
{
  bf__lb_http_bridge_st *pstBr =
      (bf__lb_http_bridge_st *)dm_calloc_tag(1u, sizeof(*pstBr), BF_RPC_MEM_TAG);
  bf__lb_exec_req_st stExec;
  if (NULL == pstBr)
  {
    bf__lb_reply_txt(pstReq->u64ConnID, 500, "oom");
    return;
  }
  pstBr->u64ConnID = pstReq->u64ConnID;
  pstBr->u16Port = pstTik->u16Port;
  pstBr->bIsHead = (0 == strcmp(pstReq->pcMethod, "HEAD")) ? DM_TRUE : DM_FALSE;
  bf_str_copy(pstBr->acTicket, sizeof(pstBr->acTicket), pstTik->acTicket);
  bf_str_copy(pstBr->acCors, sizeof(pstBr->acCors), (NULL != pcCors) ? pcCors : "");
  bf_str_copy(pstBr->acReqHost, sizeof(pstBr->acReqHost), (NULL != pcReqHost) ? pcReqHost : "");

  memset(&stExec, 0, sizeof(stExec));
  stExec.bIpv6 = pstTik->bIpv6;
  stExec.u16Port = pstTik->u16Port;
  stExec.uMaxRespBytes = BF_LB_LOCAL_RESP_MAX;
  stExec.pcMethod = pstReq->pcMethod;
  stExec.pcSubPath = pcSub;
  stExec.pcQuery = pstReq->pcQuery;
  stExec.pcContentType = pstReq->pcContentType;
  stExec.pcAccept = dm_http_req_header_get(pstReq, "Accept");
  stExec.pu8Body = pstReq->pu8Body;
  stExec.uBodyLen = (size_t)pstReq->u32BodyLen;
  (void)bf__lb_exec_local(&stExec, bf__lb_local_http_done, pstBr);
}

void bf__on_http_preview_proxy(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  const char *pcRest = NULL, *pcSlash = NULL, *pcSub = "", *pcHost = NULL;
  char acTicket[49], acCors[96], acReqHost[128];
  bf__lb_ticket_st stTik;
  size_t uTikLen = 0u;
  bool_t bConsume = DM_FALSE;
  (void)pvUser;

  if ((NULL == pstReq) || (NULL == pstReq->pcPath) ||
      (0 != strncmp(pstReq->pcPath, "/preview/", 9u)))
    return;
  if ((DM_FALSE == g_stLocalRpc.bInited) || (DM_TRUE == bf__rpc_session_is_switching()))
  {
    bf__lb_reply_txt(pstReq->u64ConnID, 503, "service unavailable");
    return;
  }

  acCors[0] = '\0';
  acReqHost[0] = '\0';
  pcHost = dm_http_req_header_get(pstReq, "Host");
  if ((NULL != pcHost) && bf__lb_host_hdr_ok(pcHost))
    bf_str_copy(acReqHost, sizeof(acReqHost), pcHost);
  if ((NULL != pstReq->pcOrigin) && ('\0' != pstReq->pcOrigin[0]))
  {
    bool_t bSandboxedNull = ((0 == strcmp(pstReq->pcOrigin, "null")) &&
                             (0 == strncmp(pstReq->pcPath, "/preview/lb/", 12u)))
                                ? DM_TRUE
                                : DM_FALSE;
    if ((DM_FALSE == bSandboxedNull) &&
        (DM_FALSE == bf__rpc_http_origin_is_allowed(pstReq->pcOrigin)))
    {
      bf__lb_reply_txt(pstReq->u64ConnID, 403, "origin not allowed");
      return;
    }
    if (bf__lb_hdr_ok(pstReq->pcOrigin) && (strlen(pstReq->pcOrigin) < sizeof(acCors)))
      bf_str_copy(acCors, sizeof(acCors), pstReq->pcOrigin);
  }
  if ((NULL != pstReq->pcMethod) && (0 == strcmp(pstReq->pcMethod, "OPTIONS")))
  {
    bf__lb_reply_options(pstReq->u64ConnID, acCors);
    return;
  }
  if (DM_FALSE == bf__lb_method_allowed(pstReq->pcMethod))
  {
    bf__lb_reply_txt(pstReq->u64ConnID, 405, "method not allowed");
    return;
  }
  if (0 != strncmp(pstReq->pcPath, "/preview/lb/", 12u))
  {
    bf__lb_reply_txt(pstReq->u64ConnID, 404, "not found");
    return;
  }

  pcRest = pstReq->pcPath + 12u;
  pcSlash = strchr(pcRest, '/');
  uTikLen = (NULL != pcSlash) ? (size_t)(pcSlash - pcRest) : strlen(pcRest);
  if (48u != uTikLen)
  {
    bf__lb_reply_txt(pstReq->u64ConnID, 403, "invalid preview ticket");
    return;
  }
  memcpy(acTicket, pcRest, 48u);
  acTicket[48u] = '\0';
  pcSub = (NULL != pcSlash) ? (pcSlash + 1u) : "";
  if (DM_FALSE == bf__lb_subpath_is_safe(pcSub))
  {
    dm_crypto_zero(acTicket, sizeof(acTicket));
    bf__lb_reply_txt(pstReq->u64ConnID, 403, "forbidden path");
    return;
  }
  if ((NULL != pstReq->pcQuery) && ('\0' != pstReq->pcQuery[0]) &&
      (DM_FALSE == bf__lb_query_ok(pstReq->pcQuery)))
  {
    dm_crypto_zero(acTicket, sizeof(acTicket));
    bf__lb_reply_txt(pstReq->u64ConnID, 400, "invalid query");
    return;
  }
  if (pstReq->u32BodyLen > BF_LB_LOCAL_REQ_MAX)
  {
    dm_crypto_zero(acTicket, sizeof(acTicket));
    bf__lb_reply_txt(pstReq->u64ConnID, 413, "request body too large");
    return;
  }

  bConsume = ((NULL != pcSlash) && (0 != strcmp(pstReq->pcMethod, "HEAD"))) ? DM_TRUE : DM_FALSE;
  memset(&stTik, 0, sizeof(stTik));
  if (DM_FALSE == bf__lb_ticket_resolve(acTicket, bConsume, &stTik))
  {
    dm_crypto_zero(acTicket, sizeof(acTicket));
    bf__lb_reply_txt(pstReq->u64ConnID, 403, "preview ticket invalid or expired");
    return;
  }
  dm_crypto_zero(acTicket, sizeof(acTicket));

  if (NULL == pcSlash)
  {
    char acLoc[640];
    dm_http_hdr_kv_st astH[2];
    int iLocN = 0;
    if ((NULL != pstReq->pcQuery) && ('\0' != pstReq->pcQuery[0]))
      iLocN = snprintf(acLoc, sizeof(acLoc), "/preview/lb/%s/?%s", stTik.acTicket, pstReq->pcQuery);
    else
      iLocN = snprintf(acLoc, sizeof(acLoc), "/preview/lb/%s/", stTik.acTicket);
    dm_crypto_zero(&stTik, sizeof(stTik));
    if ((iLocN <= 0) || ((size_t)iLocN >= sizeof(acLoc)))
    {
      bf__lb_reply_txt(pstReq->u64ConnID, 414, "redirect uri too long");
      return;
    }
    astH[0] = (dm_http_hdr_kv_st){"Location", acLoc};
    astH[1] = (dm_http_hdr_kv_st){"Cache-Control", "no-store"};
    bf__lb_reply_ex(pstReq->u64ConnID, 302, "text/plain", astH, 2u, NULL, 0u, DM_FALSE, 0u);
    return;
  }

  if (DM_TRUE == stTik.bRemote)
    bf__lb_dispatch_remote_http(pstReq, &stTik, pcSub, acCors, acReqHost);
  else
    bf__lb_dispatch_local_http(pstReq, &stTik, pcSub, acCors, acReqHost);
  dm_crypto_zero(&stTik, sizeof(stTik));
}

/* ======================== 生命周期与断连清理 ======================== */

void bf__rpc_lb_proxy_on_peer_lost(dm_in const char *pcPeerID)
{
  uint32 uI = 0u;
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
    return;
  for (uI = 0u; uI < BF_LB_REMOTE_WAIT_MAX; uI++)
  {
    if ((DM_TRUE == g_astLbWaiters[uI].bUsed) &&
        (0 == strcmp(g_astLbWaiters[uI].acTargetDev, pcPeerID)))
    {
      dm_conn_id_t u64Cid = g_astLbWaiters[uI].u64ConnID;
      bf__lb_remote_waiter_clear(&g_astLbWaiters[uI]);
      bf__lb_reply_txt(u64Cid, 503, "remote execution device disconnected");
    }
  }
}

void bf__rpc_lb_proxy_reset_all(void)
{
  uint32 uI = 0u;
  dm_crypto_zero(g_astLbTickets, sizeof(g_astLbTickets));
  for (uI = 0u; uI < BF_LB_REMOTE_WAIT_MAX; uI++)
  {
    if (DM_TRUE == g_astLbWaiters[uI].bUsed)
    {
      dm_conn_id_t u64Cid = g_astLbWaiters[uI].u64ConnID;
      bf__lb_remote_waiter_clear(&g_astLbWaiters[uI]);
      bf__lb_reply_txt(u64Cid, 503, "session reset");
    }
  }
  bf__lb_tcp_reset_all();
}

void bf__rpc_lb_proxy_fini(void)
{
  bf__rpc_lb_proxy_reset_all();
  bf__lb_tcp_fini();
}
