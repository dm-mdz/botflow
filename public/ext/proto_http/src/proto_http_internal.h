/**
 ******************************************************************************
 * @file    proto_http_internal.h
 * @brief   public/ext/proto_http 模块私有结构体与桥接声明（仅 http.c、http_reply.c 与 ws.c
 * 内部包含）。
 ******************************************************************************
 */
#ifndef DM_PROTO_HTTP_INTERNAL_H
#define DM_PROTO_HTTP_INTERNAL_H

#include <dm/link_http.h>
#include <dm/list.h>
#include <dm/mem.h>
#include <llhttp.h>

/* 本扩展私有内存标签（映射到核心预留槽，不污染公共头文件） */
#define DM_MEM_TAG_HTTP DM_MEM_TAG_EXT_2 /* "ext.http" */
#define DM_MEM_TAG_WS DM_MEM_TAG_EXT_3   /* "ext.ws" */

#define DM__HTTP_PATH_MAX 256u
#define DM__HTTP_TX_HIGH_WATER ((size_t)2u * 1024u * 1024u)

#define DM__HTTP_ST_HEAD 0u
#define DM__HTTP_ST_BODY 1u
#define DM__HTTP_ST_SSE 2u
#define DM__HTTP_ST_WS 3u
#define DM__HTTP_ST_CLOSING 4u

typedef struct dm__http_buf
{
  uint8 *pu8Data;
  uint32 u32Len;
  uint32 u32Cap;
} dm__http_buf_st;

typedef struct dm__http_route_ent
{
  uint8 u8Used;
  uint8 u8IsStream;
  uint32 u32PrefixLen;
  uint64 u64MaxBodyBytes;
  char acPrefix[DM__HTTP_PATH_MAX];
  dm_http_handler_cb pfCb;
  dm_http_stream_head_cb pfStreamHead;
  dm_http_stream_chunk_cb pfStreamChunk;
  dm_http_stream_end_cb pfStreamEnd;
  void *pvUser;
} dm__http_route_ent_st;

typedef struct dm__http_conn
{
  dm_tcp_st stTcp;
  dm_list_node_st stConnNode;
  dm_list_node_st stHeadNode;
  llhttp_t stParser;
  const dm_link_proto_up_st *pstUp;
  dm_conn_id_t u64ConnID;
  uint64 u64HeadDeadlineMs;
  dm__http_buf_st stUrl;
  dm__http_buf_st stHdrField;
  dm__http_buf_st stHdrVal;
  dm__http_buf_st stBody;
  dm__http_buf_st stPendingRx;
  char *pcHost;
  char *pcOrigin;
  char *pcAuth;
  char *pcContentType;
  char *pcUpgrade;
  char *pcConnection;
  char *pcWsKey;
  char *pcWsVer;
  char *pcRange;
  char *pcAccept;
  char *pcPath;
  char *pcQuery;
  char *apcExtHdrName[DM_HTTP_CUSTOM_HDR_MAX];
  char *apcExtHdrVal[DM_HTTP_CUSTOM_HDR_MAX];
  uint32 u32ExtHdrCount;
  dm__http_route_ent_st *pstStreamRoute;
  void *pvStreamCtx;
  uint64 u64StreamRxBytes;
  uint8 u8StreamActive;
  void *pvWsSess;
  uint32 u32HeadBytes;
  uint32 u32HeaderCount;
  int iHttpErrStatus;
  int iCloseReason;
  bool_t bKeepAlive;
  uint8 u8State;
  uint8 u8InHeadList;
  uint8 u8InConnList;
  uint8 u8WantWsUpgrade;
  uint8 u8Opened;
  uint8 u8Closing;
  uint8 u8Replied;
  uint8 u8AwaitingReply;
  uint8 u8PeerEof;
  uint8 u8ReadStopped;
  uint8 u8ShuttingDown;
  uint8 u8ShutdownDone;
  uint8 u8SseDrainClose;
  uint32 u32PendingWrites;
  size_t uInflightTxBytes;
} dm__http_conn_st;

typedef struct dm__http_write
{
  dm_write_st stReq;
  dm_conn_id_t u64ConnID;
  size_t uAllocBytes;
  int iCloseReason;
  uint8 u8CloseAfter;
  uint8 au8Data[];
} dm__http_write_st;

/* ws.c -> http.c 共享桥（全部 <= 4 参，过 T-RULE-11） */
int dm__ext_ws_register(void);
void dm__ws_routes_clear(void);
int dm__ws_has_route(dm_in const char *pcPath);
int dm__ws_handshake_accept(dm_in const char *pcKey, dm_out char *pcAccept, dm_in size_t uCap);
void *dm__ws_session_open(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcPath,
                          dm_io dm_stream_st *pstStream, dm_io void *pvHttpConn);
void dm__ws_session_mark_closing(dm_io void *pvSess);
int dm__ws_session_feed(dm_io void *pvSess, dm_in const uint8 *pu8Data, dm_in uint32 u32Len);
void dm__ws_session_close(dm_io void *pvSess, dm_in int iReason);

/* http.c -> ws.c 共享桥 */
uint32 dm__http_max_ws_frame_get(void);
void dm__http_conn_close_by_id(dm_in dm_conn_id_t u64ConnID, dm_in int iReason);

/* http.c -> http_reply.c 共享桥（全部 <= 5 参，过 T-RULE-11） */
dm__http_conn_st *dm__http_conn_find(dm_in dm_conn_id_t u64ConnID);
dm_list_st *dm__http_conn_list_get(void);
int dm__http_write_submit(dm_io dm__http_conn_st *pstConn, dm_io dm__http_write_st *pstWrite,
                          dm_in uint32 u32Total, dm_in uint8 u8CloseAfter, dm_in int iCloseReason);
int dm__http_write_buf(dm_io dm__http_conn_st *pstConn, dm_in const uint8 *pu8Data,
                       dm_in uint32 u32Len);
void dm__http_head_wait_del(dm_io dm__http_conn_st *pstConn);
void dm__http_resume_after_async(dm_io dm__http_conn_st *pstConn);
void dm__http_close_conn_inner(dm_io dm__http_conn_st *pstConn, dm_in int iReason);
void dm__http_graceful_close(dm_io dm__http_conn_st *pstConn, dm_in int iReason);
void dm__http_buf_free(dm_io dm__http_buf_st *pstBuf, dm_in int iSensitive);
int dm__http_strcasecmp(dm_in const char *pcA, dm_in const char *pcB);
size_t dm__http_inflight_global_get(void);

/* http_reply.c -> http.c 共享桥（全部 <= 3 参，过 T-RULE-11） */
int dm__http_reply_ex_conn(dm_io dm__http_conn_st *pstConn, dm_in const dm_http_resp_st *pstResp,
                           dm_in uint8 u8ForceClose);
void dm__http_send_err_close(dm_io dm__http_conn_st *pstConn, dm_in int iStatus);

#endif /* DM_PROTO_HTTP_INTERNAL_H */
