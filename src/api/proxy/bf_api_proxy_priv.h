/**
 ******************************************************************************
 * @file    bf_api_proxy_priv.h
 * @brief   api/proxy 模块内部数据结构与跨文件桥接声明（仅限 src/api/proxy/ 内部包含）。
 ******************************************************************************
 */
#ifndef BF_API_PROXY_PRIV_H
#define BF_API_PROXY_PRIV_H

#include "bf_api_proxy.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/json.h>
#include <dm/link_http.h>
#include <dm/log.h>
#include <dm/mem.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_PROXY_SECRET_MAX 512u
#define BF_PROXY_HOST_MAX 256u
#define BF_PROXY_PATH_MAX 512u
#define BF_PROXY_HEADER_MAX 16384u
#define BF_PROXY_UPSTREAM_TIMEOUT_MS 30000u
#define BF_PROXY_MAX_TOOL_ARGS_BYTES (1024u * 1024u)

typedef struct bf_proxy_url_parts
{
  bool_t bIsHttps;
  char acHost[BF_PROXY_HOST_MAX];
  uint16 u16Port;
  char acBasePath[BF_PROXY_PATH_MAX];
} bf_proxy_url_parts_st;

typedef struct bf_proxy_upstream_slot
{
  bool_t bUsed;
  bf_proxy_upstream_st stPub;
  char acSecretPlain[BF_PROXY_SECRET_MAX]; /* Zeroized on overwrite/delete/fini */
  bool_t bHalfOpenInFlight;
} bf_proxy_upstream_slot_st;

typedef struct bf_proxy_state
{
  bool_t bInited;
  bool_t bStopping;
  bool_t bListening;
  bool_t bListenerClosing;
  dm_tcp_st *pstListenTcp;
  uint16 u16BoundPort;
  char acToken[BF_PROXY_TOKEN_CAP];
  bf_proxy_config_st stCfg;
  bf_proxy_outbound_cfg_st stOutbound;
  bf_proxy_hooks_st stHooks;
  bf_proxy_upstream_slot_st astUpstreams[BF_PROXY_UPSTREAM_MAX];
  int64 i64NextUpstreamID;

  /* Runtime counters */
  uint64 u64TotalRequests;
  uint64 u64TotalFailovers;
  uint64 u64TotalMidStreamAborts;
  uint64 u64TotalAuthRejects;
  uint64 u64TotalBudgetRejects;
  int iLastErrCode;

  /* Active client sessions linked list head (for clean shutdown) */
  void *pvActiveSessions;
  uint32 u32ActiveSessions;
} bf_proxy_state_st;

/* Raw slice into validated JSON text */
typedef struct bf_proxy_json_slice
{
  const char *pcStart;
  size_t uLen;
} bf_proxy_json_slice_st;

typedef struct bf_proxy_fwd_hdrs
{
  char acAnthropicVer[64];
  char acAnthropicBeta[256];
  char acHttpReferer[256];
  char acXTitle[128];
  char acAccept[128];
} bf_proxy_fwd_hdrs_st;

typedef struct bf_proxy_wire_extra
{
  const bf_proxy_fwd_hdrs_st *pstFwd;
  bool_t bIsAnthropicCompat;
} bf_proxy_wire_extra_st;

typedef enum bf_proxy_route_kind
{
  BF_PROXY_ROUTE_NONE = 0,
  BF_PROXY_ROUTE_UPSTREAM_ID = 1,
  BF_PROXY_ROUTE_PROTOCOL = 2,
  BF_PROXY_ROUTE_VENDOR = 3
} bf_proxy_route_kind_et;

typedef struct bf_proxy_route_info
{
  bf_proxy_route_kind_et eKind;
  int64 i64TargetUpstreamID;
  char acRouteVendor[32];
  char acReqProtocol[32];
  char acInnerPath[BF_PROXY_PATH_MAX];
} bf_proxy_route_info_st;

typedef struct bf_proxy_http_req_hdr
{
  char acMethod[16];
  char acPath[BF_PROXY_PATH_MAX];
  char acQuery[512];
  char acContentType[128];
  char acVendorHint[32];
  int64 i64ProjID;
  char acInToken[128];
  uint64 u64ContentLen;
  bool_t bChunked;
  bool_t bUnsupportedTe;
  bf_proxy_fwd_hdrs_st stFwd;
} bf_proxy_http_req_hdr_st;

typedef struct bf_proxy_http_resp_hdr
{
  int iStatus;
  char acContentType[128];
  bool_t bHasContentLen;
  uint64 u64ContentLen;
  bool_t bIsChunked;
  bool_t bIsSse;
} bf_proxy_http_resp_hdr_st;

/* Global state accessor (defined in bf_api_proxy.c) */
bf_proxy_state_st *bf__proxy_state(void);
uint32 bf__proxy_epoch_get(void);

/* Utility helpers (bf_api_proxy.c) */
char bf__proxy_ascii_lower(dm_in char cCh);
int bf__proxy_strcasecmp(dm_in const char *pcA, dm_in const char *pcB);
int bf__proxy_strncasecmp(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uLen);
const char *bf__proxy_bridge_mode_str(dm_in bf_proxy_bridge_mode_et eMode);
bf_proxy_bridge_mode_et bf__proxy_bridge_mode_parse(dm_in const char *pcStr);
const char *bf__proxy_auth_mode_str(dm_in bf_proxy_auth_mode_et eMode);
bf_proxy_auth_mode_et bf__proxy_auth_mode_parse(dm_in const char *pcStr);
const char *bf__proxy_cb_state_str(dm_in bf_proxy_cb_state_et eState);

/* Length-delimited JSON string escape helper on top of common/bf_jbuf.h */
static inline int bf__jbuf_append_json_n(dm_io bf_jbuf_st *pstBuf, dm_in const char *pcStr,
                                         dm_in size_t uLen)
{
  size_t uI = 0u;
  int iRc = bf_jbuf_append_c(pstBuf, '"');

  for (uI = 0u; (DM_OK == iRc) && (uI < uLen); uI++)
  {
    unsigned char u8Ch = (unsigned char)pcStr[uI];
    if ('"' == u8Ch)
    {
      iRc = bf_jbuf_append_n(pstBuf, "\\\"", 2u);
    }
    else if ('\\' == u8Ch)
    {
      iRc = bf_jbuf_append_n(pstBuf, "\\\\", 2u);
    }
    else if ('\b' == u8Ch)
    {
      iRc = bf_jbuf_append_n(pstBuf, "\\b", 2u);
    }
    else if ('\f' == u8Ch)
    {
      iRc = bf_jbuf_append_n(pstBuf, "\\f", 2u);
    }
    else if ('\n' == u8Ch)
    {
      iRc = bf_jbuf_append_n(pstBuf, "\\n", 2u);
    }
    else if ('\r' == u8Ch)
    {
      iRc = bf_jbuf_append_n(pstBuf, "\\r", 2u);
    }
    else if ('\t' == u8Ch)
    {
      iRc = bf_jbuf_append_n(pstBuf, "\\t", 2u);
    }
    else if (u8Ch < 0x20u)
    {
      char acEsc[6];
      acEsc[0] = '\\';
      acEsc[1] = 'u';
      acEsc[2] = '0';
      acEsc[3] = '0';
      acEsc[4] = g_acBfJbufHexLower[(u8Ch >> 4u) & 0x0Fu];
      acEsc[5] = g_acBfJbufHexLower[u8Ch & 0x0Fu];
      iRc = bf_jbuf_append_n(pstBuf, acEsc, 6u);
    }
    else
    {
      iRc = bf_jbuf_append_c(pstBuf, (char)u8Ch);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_c(pstBuf, '"');
  }
  return iRc;
}

/* JSON slice helpers (bf_api_proxy_bridge.c) */
bool_t bf__jscan_obj_get(dm_in bf_proxy_json_slice_st stObj, dm_in const char *pcKey,
                         dm_out bf_proxy_json_slice_st *pstValOut);
bool_t bf__jscan_arr_get(dm_in bf_proxy_json_slice_st stArr, dm_in uint32 u32Idx,
                         dm_out bf_proxy_json_slice_st *pstValOut);

typedef struct bf_proxy_chunk_dec
{
  uint8 u8State; /* 0=size, 1=data, 2=data_crlf, 3=done */
  size_t uChunkRem;
  bf_jbuf_st stLine;
} bf_proxy_chunk_dec_st;

typedef int (*bf_proxy_chunk_data_cb)(dm_io void *pvUser, dm_in const char *pcData,
                                      dm_in size_t uLen);

/* HTTP header & chunk parsing helpers (bf_api_proxy_wire.c) */
void bf__proxy_chunk_dec_reset(dm_io bf_proxy_chunk_dec_st *pstDec);
int bf__proxy_chunk_dec_feed(dm_io bf_proxy_chunk_dec_st *pstDec, dm_in const char *pcData,
                             dm_in size_t uLen, dm_in bf_proxy_chunk_data_cb pfOnData,
                             dm_io void *pvUser);
bool_t bf__proxy_chunk_parse_hex(dm_in const char *pcLine, dm_out size_t *puOut);
bool_t bf__proxy_is_safe_http_target(dm_in const char *pcTarget);
/* Decode complete chunked body slice: returns 1=complete, 0=need more, <0=error
 * (DM_OVERFLOW/DM_HTTP_BAD_REQ) */
int bf__proxy_chunk_decode_buf(dm_in const char *pcIn, dm_in size_t uInLen,
                               dm_in size_t uMaxOutBytes, dm_io bf_jbuf_st *pstOut);
bool_t bf__proxy_parse_client_headers(dm_in const char *pcHdr, dm_in size_t uHdrLen,
                                      dm_out bf_proxy_http_req_hdr_st *pstOut);
bool_t bf__proxy_parse_up_headers(dm_in const char *pcHdr, dm_in size_t uHdrLen,
                                  dm_out bf_proxy_http_resp_hdr_st *pstOut);
int bf__proxy_build_up_wire_req_ex(dm_in const char *pcMethod, dm_in const char *pcOutPath,
                                   dm_in const bf_proxy_url_parts_st *pstUrl,
                                   dm_in bool_t bPrependBasePath, dm_in const char *pcContentType,
                                   dm_in bf_proxy_auth_mode_et eAuthMode,
                                   dm_in const char *pcSecret, dm_in const char *pcBody,
                                   dm_in size_t uBodyLen,
                                   dm_in const bf_proxy_wire_extra_st *pstExtraOpt,
                                   dm_io bf_jbuf_st *pstWire);

/* BF-794 GAP-B1..B7 routing, path join, model_map, probe & OpenCode helpers (bf_api_proxy_route.c)
 */
int bf__proxy_join_upstream_path(dm_in const char *pcBasePath, dm_in const char *pcReqPath,
                                 dm_in const char *pcQueryOpt, dm_out char *pcOut,
                                 dm_in size_t uOutCap);
bool_t bf__proxy_parse_auth_mode_strict(dm_in const char *pcStr,
                                        dm_out bf_proxy_auth_mode_et *peOut);
bool_t bf__proxy_normalize_protocol_strict(dm_in const char *pcStr, dm_out char *pcOut,
                                           dm_in size_t uOutCap);
const char *bf__proxy_infer_protocol(dm_in const bf_proxy_upstream_st *pstUp);
bool_t bf__proxy_is_anthropic_compat(dm_in const bf_proxy_upstream_st *pstUp);
const char *bf__proxy_canonical_family(dm_in const char *pcName);
void bf__proxy_make_json_ptr_key(dm_in const char *pcKey, dm_out char *pcPtr, dm_in size_t uCap);
bool_t bf__proxy_vendor_alias_matches(dm_in const char *pcRouteVendor, dm_in const char *pcUpVendor,
                                      dm_in const char *pcTemplateIDOpt);
int bf__proxy_parse_route_prefix(dm_in const char *pcInPath, dm_out bf_proxy_route_info_st *pstOut);
bf_proxy_upstream_slot_st *bf__proxy_pick_upstream_routed(dm_in const bf_proxy_route_info_st *pstRt,
                                                          dm_in const char *pcVendorOpt,
                                                          dm_in const int64 *pi64TriedIds,
                                                          dm_in uint32 u32TriedCount,
                                                          dm_in int64 i64NowMonoMs,
                                                          dm_out int *piFailStatusOut);
bool_t bf__proxy_is_valid_model_id_ext(dm_in const char *pcModel);
void bf__proxy_strip_1m_suffix(dm_io char *pcModel);
int bf__proxy_rewrite_passthrough_model(dm_in const char *pcBody, dm_in size_t uBodyLen,
                                        dm_in const char *pcModelMapJson, dm_out char **ppcOutBody,
                                        dm_out size_t *puOutLen, dm_out char *pcModelOut,
                                        dm_in size_t uModelCap);
const char *bf__proxy_default_probe_path(dm_in const char *pcProtocol, dm_in const char *pcVendor,
                                         dm_in const char *pcTemplateID,
                                         dm_in const char *pcExplicitProbe);
void bf__proxy_classify_probe_status(dm_in int iHttpStatus, dm_io bf_proxy_test_res_st *pstRes);

/* DB store & URL guardrails (bf_api_proxy_store.c) */
int bf__proxy_store_migrate_init(dm_in dm_db_st *pstDb);
int bf__proxy_store_load_init(dm_in dm_db_st *pstDb, dm_io bf_proxy_state_st *pstSt);
int bf__proxy_store_save_config_async(dm_in const bf_proxy_config_st *pstCfg,
                                      dm_in bf_proxy_done_cb pfDone, dm_io void *pvUser);
int bf__proxy_store_save_outbound_async(dm_in const bf_proxy_outbound_cfg_st *pstCfg,
                                        dm_in bf_proxy_done_cb pfDone, dm_io void *pvUser);
int bf__proxy_store_upsert_upstream_async(dm_in const bf_proxy_upstream_st *pstUp,
                                          dm_in bf_proxy_done_cb pfDone, dm_io void *pvUser);
int bf__proxy_store_delete_upstream_async(dm_in int64 i64ID, dm_in bf_proxy_done_cb pfDone,
                                          dm_io void *pvUser);
void bf__proxy_store_log_req_async(dm_in const char *pcVendor, dm_in int64 i64UpstreamID,
                                   dm_in int iHttpStatus, dm_in int64 i64TtftMs,
                                   dm_in int64 i64TotalMs, dm_in int iErrCode);
int bf__proxy_parse_url(dm_in const char *pcUrl, dm_out bf_proxy_url_parts_st *pstOut);

/* Circuit breaker & routing (bf_api_proxy.c) */
void bf__proxy_emit_circuit_ev(dm_in const bf_proxy_upstream_slot_st *pstSlot,
                               dm_in bf_proxy_cb_state_et eOld, dm_in bf_proxy_cb_state_et eNew,
                               dm_in int iErrCode);
void bf__proxy_record_upstream_success(dm_io bf_proxy_upstream_slot_st *pstSlot);
void bf__proxy_record_upstream_failure(dm_io bf_proxy_upstream_slot_st *pstSlot, dm_in int iErrCode,
                                       dm_in int64 i64NowMonoMs);
void bf__proxy_emit_usage(dm_in const bf_proxy_usage_ev_st *pstEv);
bool_t bf__proxy_check_budget_blocked(dm_in int64 i64ProjID);

/* Loopback HTTP/SSE server & upstream forwarder (bf_api_proxy_http.c) */
int bf__proxy_http_start(dm_io bf_proxy_state_st *pstSt, dm_in uint16 u16Port);
void bf__proxy_http_stop(dm_io bf_proxy_state_st *pstSt);
void bf__proxy_tail_capture(dm_io char *pcTail, dm_in size_t uCap, dm_io size_t *puLen,
                            dm_in const char *pcData, dm_in size_t uLen);
bool_t bf__proxy_extract_passthrough_usage(dm_in const char *pcBuf, dm_in size_t uLen,
                                           dm_io bf_proxy_usage_ev_st *pstOut);

/* Async DNS + mbedTLS 3.6.8 non-blocking BIO & upstream probe (bf_api_proxy_tls.c) */
typedef struct bf_proxy_tls_conn bf_proxy_tls_conn_st;

typedef void (*bf_proxy_tls_ready_cb)(dm_io bf_proxy_tls_conn_st *pstConn, dm_in int iRc,
                                      dm_in const char *pcResolvedIp, dm_in const char *pcTlsVer,
                                      dm_in const char *pcErrMsg, dm_io void *pvUser);
typedef void (*bf_proxy_tls_data_cb)(dm_io bf_proxy_tls_conn_st *pstConn, dm_in const char *pcData,
                                     dm_in size_t uLen, dm_io void *pvUser);
typedef void (*bf_proxy_tls_close_cb)(dm_io bf_proxy_tls_conn_st *pstConn, dm_in int iRc,
                                      dm_io void *pvUser);
typedef void (*bf_proxy_probe_done_cb)(dm_in int iRc, dm_in const bf_proxy_test_res_st *pstRes,
                                       dm_io void *pvUser);

bool_t bf_proxy_host_is_lan_private(dm_in const char *pcHost,
                                    dm_in const struct sockaddr *pstAddrOpt);
bf_proxy_tls_conn_st *bf_proxy_tls_dial(dm_in const bf_proxy_url_parts_st *pstUrl,
                                        dm_in bool_t bAllowSelfSigned,
                                        dm_in bf_proxy_tls_ready_cb pfOnReady,
                                        dm_in bf_proxy_tls_data_cb pfOnData,
                                        dm_in bf_proxy_tls_close_cb pfOnClose, dm_io void *pvUser);
int bf_proxy_tls_write(dm_io bf_proxy_tls_conn_st *pstConn, dm_in const void *pvData,
                       dm_in size_t uLen, dm_in bool_t bSensitive);
void bf_proxy_tls_close(dm_io bf_proxy_tls_conn_st *pstConn);
void bf__proxy_tls_global_fini(void);
void bf__proxy_probe_fini(void);
int bf__proxy_probe_upstream_async_ex(dm_in const bf_proxy_url_parts_st *pstUrl,
                                      dm_in const char *pcVendor, dm_in const char *pcProtocol,
                                      dm_in const char *pcTemplateID, dm_in const char *pcProbePath,
                                      dm_in bf_proxy_auth_mode_et eAuthMode,
                                      dm_in const char *pcSecret, dm_in bool_t bAllowSelfSigned,
                                      dm_in bf_proxy_probe_done_cb pfDone, dm_io void *pvUser);
int bf__proxy_probe_upstream_async(dm_in const bf_proxy_url_parts_st *pstUrl,
                                   dm_in const char *pcVendor,
                                   dm_in bf_proxy_auth_mode_et eAuthMode,
                                   dm_in const char *pcSecret, dm_in bool_t bAllowSelfSigned,
                                   dm_in bf_proxy_probe_done_cb pfDone, dm_io void *pvUser);
int bf__proxy_append_upstream_json(dm_io bf_jbuf_st *pstOut,
                                   dm_in const bf_proxy_upstream_st *pstUp);

#ifdef __cplusplus
}
#endif

#endif /* BF_API_PROXY_PRIV_H */
