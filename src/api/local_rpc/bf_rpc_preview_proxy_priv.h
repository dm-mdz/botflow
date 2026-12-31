/**
 ******************************************************************************
 * @file    bf_rpc_preview_proxy_priv.h
 * @brief   BF-1031 127.0.0.1 回环预览代理内部私有契约（URL 校验 + 异步 TCP 客户端）。
 ******************************************************************************
 */
#ifndef BF_RPC_PREVIEW_PROXY_PRIV_H
#define BF_RPC_PREVIEW_PROXY_PRIV_H

#include "bf_rpc_priv.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_LB_LOCAL_REQ_MAX (1024u * 1024u)
#define BF_LB_REMOTE_REQ_MAX (512u * 1024u)
#define BF_LB_LOCAL_RESP_MAX (4u * 1024u * 1024u)
#define BF_LB_REMOTE_RESP_MAX (700u * 1024u)

typedef struct bf__lb_parsed_url
{
  bool_t bIpv6;
  uint16 u16Port;
  char acPath[512];  /* without leading '/' */
  char acQuery[512]; /* without leading '?' */
} bf__lb_parsed_url_st;

typedef struct bf__lb_exec_req
{
  bool_t bIpv6;
  uint16 u16Port;
  size_t uMaxRespBytes;
  const char *pcMethod;
  const char *pcSubPath; /* without leading '/' */
  const char *pcQuery;   /* optional, without leading '?' */
  const char *pcContentType;
  const char *pcAccept;
  const uint8 *pu8Body;
  size_t uBodyLen;
} bf__lb_exec_req_st;

typedef struct bf__lb_http_res
{
  int iStatus;
  int64 i64ContentLen;
  char acContentType[96];
  char acLocation[256];
  const uint8 *pu8Body;
  size_t uBodyLen;
} bf__lb_http_res_st;

typedef void (*bf__lb_exec_done_cb)(dm_in int iHttpErr, dm_in const char *pcErrMsg,
                                    dm_in const bf__lb_http_res_st *pstRes, dm_io void *pvUser);

bool_t bf__lb_ieq_n(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uN);
bool_t bf__lb_hdr_ok(dm_in const char *pcV);
bool_t bf__lb_query_ok(dm_in const char *pcQ);
bool_t bf__lb_method_allowed(dm_in const char *pcM);
bool_t bf__lb_port_is_blocked(dm_in uint16 u16Port);
bool_t bf__lb_subpath_is_safe(dm_in const char *pcSub);
int bf__lb_parse_target_url(dm_in const char *pcUrl, dm_out bf__lb_parsed_url_st *pstOut);
int bf__lb_exec_local(dm_in const bf__lb_exec_req_st *pstReq, dm_in bf__lb_exec_done_cb pfDone,
                      dm_io void *pvUser);
void bf__lb_tcp_reset_all(void);
void bf__lb_tcp_fini(void);

#ifdef __cplusplus
}
#endif

#endif /* BF_RPC_PREVIEW_PROXY_PRIV_H */
