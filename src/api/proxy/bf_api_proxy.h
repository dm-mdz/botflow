/**
 ******************************************************************************
 * @file    bf_api_proxy.h
 * @brief   本地 LLM 聚合代理池与 BF-259 Anthropic <-> Gemini 双向跨协议桥接公开契约。
 *
 * 架构边界：
 *   - 仅绑定 127.0.0.1 回环地址，启动由 dm_crypto_random 生成 256-bit bfprx_<64hex> 令牌；
 *   - 独占 3 张代理配置/日志表：proxy_config / proxy_upstream / proxy_req_log；
 *   - 上游密钥写入强制校验 DM_FRAME_F_SENSITIVE(0x04) + dm_json_read_sensitive，缺标先擦零返
 * -211005；
 *   - 首字节发出后上游断流严禁换路重试，精确报 BF_PROXY_E_UPSTREAM_DOWN(-211001) +
 * mid_stream_abort=true；
 *   - protocol_bridge_on == false 时零介入透明直通。
 ******************************************************************************
 */
#ifndef BF_API_PROXY_H
#define BF_API_PROXY_H

#include <dm/errno.h>
#include <dm/type.h>
#include "api/local_rpc/bf_rpc_gen.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_PROXY_UPSTREAM_MAX 64u
#define BF_PROXY_REQ_LOG_MAX 5000u
#define BF_PROXY_MAX_REQ_BODY_BYTES (16u * 1024u * 1024u)
#define BF_PROXY_MAX_SSE_LINE_BYTES (64u * 1024u)
#define BF_PROXY_TOKEN_PREFIX "bfprx_"
#define BF_PROXY_TOKEN_HEX_LEN 64u
#define BF_PROXY_TOKEN_LEN 70u
#define BF_PROXY_TOKEN_CAP 80u

typedef enum bf_proxy_cb_state
{
  BF_PROXY_CB_CLOSED = 0,
  BF_PROXY_CB_OPEN = 1,
  BF_PROXY_CB_HALF_OPEN = 2
} bf_proxy_cb_state_et;

typedef enum bf_proxy_bridge_mode
{
  BF_PROXY_BRIDGE_NONE = 0,
  BF_PROXY_BRIDGE_ANTHROPIC_TO_GEMINI = 1,
  BF_PROXY_BRIDGE_GEMINI_TO_ANTHROPIC = 2
} bf_proxy_bridge_mode_et;

typedef enum bf_proxy_auth_mode
{
  BF_PROXY_AUTH_BEARER = 0,
  BF_PROXY_AUTH_X_API_KEY = 1,
  BF_PROXY_AUTH_QUERY = 2
} bf_proxy_auth_mode_et;

typedef struct bf_proxy_config
{
  bool_t bEnabled;
  uint16 u16ListenPort;          /* 0 = OS auto-assign on 127.0.0.1 */
  uint32 u32DefaultCbFails;      /* 1..20, default 3 */
  uint32 u32DefaultCbCooldownMs; /* 1000..600000, default 30000 */
  bool_t bFailoverOn429;
  bool_t bFailoverOn5xx;
  uint32 u32MaxFailoverHops; /* 0..16, default 3 */
  bool_t bProtocolBridgeOn;  /* BF-259 master switch, default DM_FALSE */
  int64 i64ConfigEpoch;
  int64 i64UpdatedMs;
} bf_proxy_config_st;

/* Public upstream view (NEVER contains plaintext API key) */
typedef struct bf_proxy_upstream
{
  int64 i64ID;
  char acVendor[32];
  char acName[128];
  char acBaseUrl[512];
  bf_proxy_auth_mode_et eAuthMode;
  char acSecretRef[128];
  bool_t bHasSecret;
  int32 i32Priority;      /* 1..1000, smaller = higher priority */
  int32 i32Weight;        /* 1..1000 */
  uint32 u32CbFails;      /* 1..20 */
  uint32 u32CbCooldownMs; /* 1000..600000 */
  char acModelMapJson[512];
  char acProtocol[32];   /* "openai_compat" | "anthropic_compat" | "gemini_compat" | "" */
  char acTemplateID[64]; /* Optional preset template_id from proxy_templates.json */
  bf_proxy_bridge_mode_et eBridgeMode;
  bool_t bEnabled;
  int64 i64UpdatedMs;

  /* Live circuit breaker runtime snapshot */
  bf_proxy_cb_state_et eCbState;
  uint32 u32ConsecFails;
  int64 i64OpenUntilMs;
  uint64 u64ReqTotal;
  uint64 u64FailTotal;
  bool_t bAllowSelfSigned;
} bf_proxy_upstream_st;

typedef struct bf_proxy_test_res
{
  bool_t bReachable;
  bool_t bAuthOk;
  int32 i32HttpStatus;
  uint32 u32LatencyMs;
  char acResolvedIp[64];
  char acTlsVersion[32];
  char acError[256];
} bf_proxy_test_res_st;

typedef struct bf_proxy_status
{
  bool_t bInited;
  bool_t bEnabled;
  bool_t bListening;
  uint16 u16ListenPort;
  bool_t bProtocolBridgeOn;
  int64 i64ConfigEpoch;
  uint32 u32UpstreamCount;
  uint32 u32OpenCircuitCount;
  uint64 u64TotalRequests;
  uint64 u64TotalFailovers;
  uint64 u64TotalMidStreamAborts;
  uint64 u64TotalAuthRejects;
  uint64 u64TotalBudgetRejects;
  int iLastErrCode;
} bf_proxy_status_st;

typedef struct bf_proxy_usage_ev
{
  int64 i64ProjID;
  int64 i64UpstreamID;
  char acVendor[32];
  char acModel[128];
  int64 i64InputTokens;
  int64 i64OutputTokens;
  int64 i64CacheReadTokens;
  int64 i64CacheCreateTokens;
  int64 i64ReasoningTokens;
  int64 i64StartMs;
  int64 i64FirstChunkMs;
  int64 i64EndMs;
} bf_proxy_usage_ev_st;

typedef struct bf_proxy_circuit_ev
{
  int64 i64UpstreamID;
  char acVendor[32];
  char acName[128];
  bf_proxy_cb_state_et eOldState;
  bf_proxy_cb_state_et eNewState;
  uint32 u32ConsecFails;
  int64 i64OpenUntilMs;
  int iErrCode;
} bf_proxy_circuit_ev_st;

typedef void (*bf_proxy_done_cb)(dm_in int iRc, dm_io void *pvUser);
typedef void (*bf_proxy_usage_cb)(dm_in const bf_proxy_usage_ev_st *pstEv, dm_io void *pvUser);
typedef void (*bf_proxy_circuit_cb)(dm_in const bf_proxy_circuit_ev_st *pstEv, dm_io void *pvUser);
/* Return DM_TRUE when budget is blocked (proxy will reject with BF_PROXY_E_BUDGET_EXCEEDED). */
typedef bool_t (*bf_proxy_budget_blocked_fn)(dm_in int64 i64ProjID, dm_io void *pvUser);

typedef struct bf_proxy_hooks
{
  bf_proxy_usage_cb pfOnUsage;
  bf_proxy_circuit_cb pfOnCircuit;
  bf_proxy_budget_blocked_fn pfIsBudgetBlocked;
  bool_t bForwardUsageToM6; /* DM_TRUE: also call M6 usage_record_turn() if initialized */
  uint32 u32ReqTimeoutMs;   /* 0 = default 30000ms */
  void *pvUser;
} bf_proxy_hooks_st;

/* Lifecycle (called on dm_default_loop() thread; init during dm_in_init() for DB migration) */
int bf_api_proxy_init(dm_in const bf_proxy_hooks_st *pstHooks);
void bf_api_proxy_fini(void);

typedef struct bf_proxy_outbound_cfg
{
  bool_t bConfigured;
  char acUrl[512];
  char acUser[128];
  char acSecretRefID[128];
  char acNoProxy[512];
  bool_t bHasPassword;
  int64 i64UpdatedMs;
} bf_proxy_outbound_cfg_st;

/* Core proxy management APIs (align with RPCs 6913..6918) */
int bf_proxy_status_get(dm_out bf_proxy_status_st *pstOut);
int bf_proxy_outbound_get(dm_out bf_proxy_outbound_cfg_st *pstOut);
int bf_proxy_outbound_set(dm_in const bf_proxy_outbound_cfg_st *pstCfg,
                          dm_in bf_proxy_done_cb pfDone, dm_io void *pvUser);
int bf_proxy_outbound_build_url(dm_out char *pcOut, dm_in size_t uCap);
struct bf_usage_proxy_cfg;
int bf_proxy_outbound_get_fields(dm_out bool_t *pbConfigured, dm_out char *pcUrl,
                                 dm_in size_t uUrlCap, dm_out char *pcUser, dm_in size_t uUserCap,
                                 dm_out char *pcSecretRef, dm_in size_t uRefCap,
                                 dm_out bool_t *pbHasPass, dm_out char *pcNoProxy,
                                 dm_in size_t uNoProxyCap, dm_io void *pvUser);
int bf_proxy_outbound_set_fields(dm_in const char *pcUrl, dm_in const char *pcUser,
                                 dm_in const char *pcSecretRef, dm_in bool_t bHasPass,
                                 dm_in const char *pcNoProxy);
bool_t bf_proxy_resolve_acp_env(dm_out char *pcProxyUrl, dm_in size_t uUrlCap,
                                dm_out char *pcNoProxy, dm_in size_t uNoProxyCap,
                                dm_io void *pvUser);
bool_t bf_proxy_resolve_api_relay(dm_in const char *pcVendor, dm_out char *pcBaseUrl,
                                  dm_in size_t uUrlCap, dm_out char *pcToken, dm_in size_t uTokCap,
                                  dm_io void *pvUser);
bool_t bf_proxy_build_opencode_config(dm_in bool_t bRestrictSubagents, dm_out char *pcJsonOut,
                                      dm_in size_t uJsonCap, dm_io void *pvUser);
void bf_proxy_compute_env_fp(dm_in const char *pcVendor, dm_out char *pcFpOut, dm_in size_t uCap,
                             dm_io void *pvUser);
bool_t bf_proxy_usage_cfg_get(dm_out struct bf_usage_proxy_cfg *pstOut, dm_io void *pvUser);
int bf_proxy_config_set(dm_in const bf_proxy_config_st *pstCfg, dm_in bf_proxy_done_cb pfDone,
                        dm_io void *pvUser);
int bf_proxy_upstream_list(dm_out bf_proxy_upstream_st *pastOut, dm_in uint32 u32Cap,
                           dm_out uint32 *pu32CountOut);
/* BF-ARCH-06: requires DM_FRAME_F_SENSITIVE (0x04); missing flag zeroizes payload & returns -211005
 */
int bf_proxy_upstream_upsert_frame(dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                                   dm_in size_t uPayloadLen, dm_out int64 *pi64IdOut,
                                   dm_in bf_proxy_done_cb pfDone, dm_io void *pvUser);
int bf_proxy_upstream_delete(dm_in int64 i64UpstreamID, dm_in bf_proxy_done_cb pfDone,
                             dm_io void *pvUser);
/* i64UpstreamID == 0 resets all upstreams to CLOSED */
int bf_proxy_health_reset(dm_in int64 i64UpstreamID);

/* Loopback listener & token accessors */
int bf_proxy_token_get(dm_out char *pcOut, dm_in size_t uCap);
uint16 bf_proxy_listen_port_get(void);
int bf_proxy_validate_upstream_url(dm_in const char *pcBaseUrl, dm_in uint16 u16SelfPort);

/* Unified RPC dispatcher for BF_RPC_PROXY_* (6913..6918); caller frees *ppcRespOut via dm_free_tag
 */
int bf_proxy_rpc_dispatch(dm_in uint32 u32LinkID, dm_in uint8 u8FrameFlag, dm_io uint8 *pu8Payload,
                          dm_in size_t uPayloadLen, dm_out char **ppcRespOut,
                          dm_out size_t *puRespLenOut);

/* Async RPC completion callback (isomorphic to bf_api_rpc_done_cb) */
typedef void (*bf_proxy_rpc_done_cb)(dm_in int iRc, dm_in const char *pcRespJson,
                                     dm_in size_t uRespLen, dm_io void *pvUser);

/* Async RPC dispatcher for BF_RPC_PROXY_* (6913..6919); 6913..6918 delegates to
 * bf_proxy_rpc_dispatch */
int bf_proxy_rpc_dispatch_async(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                                dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                dm_in bf_proxy_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                                dm_io void *pvExtUser);

/* ---- BF-259 Bidirectional Protocol Bridge (Anthropic <-> Gemini) ---- */

typedef struct bf_proxy_bridge_sse bf_proxy_bridge_sse_st;

typedef int (*bf_proxy_bridge_emit_fn)(dm_in const char *pcSseBytes, dm_in size_t uLen,
                                       dm_io void *pvUser);

/* Translate request path & JSON body between Anthropic Messages and Gemini GenerateContent.
 * Caller frees *ppcOutBody via dm_free_tag. */
int bf_proxy_bridge_req_translate(dm_in bf_proxy_bridge_mode_et eMode, dm_in const char *pcInPath,
                                  dm_in const char *pcInBody, dm_in size_t uInLen,
                                  dm_in const char *pcModelMapJson, dm_out char *pcOutPath,
                                  dm_in size_t uOutPathCap, dm_out char **ppcOutBody,
                                  dm_out size_t *puOutLen, dm_out char *pcMappedModel,
                                  dm_in size_t uModelCap);

bf_proxy_bridge_sse_st *bf_proxy_bridge_sse_create(dm_in bf_proxy_bridge_mode_et eMode,
                                                   dm_in const char *pcModel,
                                                   dm_in bf_proxy_bridge_emit_fn pfEmit,
                                                   dm_io void *pvUser);
int bf_proxy_bridge_sse_feed(dm_io bf_proxy_bridge_sse_st *pstBridge, dm_in const char *pcChunk,
                             dm_in size_t uLen);
int bf_proxy_bridge_sse_finish(dm_io bf_proxy_bridge_sse_st *pstBridge);
void bf_proxy_bridge_sse_usage_get(dm_in const bf_proxy_bridge_sse_st *pstBridge,
                                   dm_out bf_proxy_usage_ev_st *pstOut);
void bf_proxy_bridge_sse_destroy(dm_io bf_proxy_bridge_sse_st *pstBridge);

#ifdef __cplusplus
}
#endif

#endif /* BF_API_PROXY_H */
