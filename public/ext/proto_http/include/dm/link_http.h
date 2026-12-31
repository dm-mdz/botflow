/**
 ******************************************************************************
 * @file    link_http.h
 * @brief   DM 内置 HTTP(6) / WebSocket(7) / SSE 协议插件接口（基于 llhttp，0 泄露第三方头）。
 *          线程约束：所有公开 API 仅在 dm_default_loop() 主循环线程调用。
 ******************************************************************************
 */
#ifndef DM_LINK_HTTP_H
#define DM_LINK_HTTP_H

#include <dm/link.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define DM_HTTP_MAX_HEADER_BYTES 16384u          /* 单请求 HTTP 头最大 16KB */
#define DM_HTTP_DEFAULT_MAX_BODY (1024u * 1024u) /* 默认请求体上限 1MB */
#define DM_HTTP_HEADER_TIMEOUT_MS 10000u         /* 慢速头部攻击读超时 10s */
#define DM_WS_DEFAULT_MAX_FRAME (1024u * 1024u)  /* WebSocket 单消息重组上限 1MB */
#define DM_HTTP_BAD_REQ (DM_ERR_EXT_BASE - 48)   /* -101048：HTTP 请求行/头部畸形或非法 WS 帧 */
#define DM_HTTP_ROUTE_MAX 64u                    /* 最大注册路由数 */
#define DM_HTTP_CUSTOM_HDR_MAX 16u               /* 单请求保留的自定义扩展头上限 */

/* 自定义扩展请求头键值对（只读借用） */
typedef struct dm_http_hdr_kv
{
  const char *pcName;  /* 请求头名（只读借用） */
  const char *pcValue; /* 请求头值（只读借用） */
} dm_http_hdr_kv_st;

/* HTTP 插件全局安全限制配置（dm_ext_http_register 前可选调用） */
typedef struct dm_http_opt
{
  uint32 u32MaxHeaderBytes;  /* 0 = 默认 16KB */
  uint32 u32MaxBodyBytes;    /* 0 = 默认 1MB */
  uint32 u32MaxWsFrameBytes; /* 0 = 默认 1MB */
  uint32 u32HeaderTimeoutMs; /* 0 = 默认 10000ms */
  bool_t bLocalhostOnly;     /* DM_TRUE=强校验 Host/Origin 仅允许本机回环，防 DNS 重绑定 */
} dm_http_opt_st;

/* 入站 HTTP 请求只读视图（仅在 pfCb 回调返回前有效，需异步处理须深拷贝） */
typedef struct dm_http_req
{
  dm_conn_id_t u64ConnID;    /* 来源连接代次句柄 */
  const char *pcMethod;      /* "GET" / "POST" / "DELETE" / "OPTIONS" ... */
  const char *pcPath;        /* 不含 query 的解码前规范化路径 */
  const char *pcQuery;       /* query 字符串（不含 '?'，无则 NULL） */
  const char *pcAuthHeader;  /* Authorization 请求头值（无则 NULL，用完由底层擦零） */
  const char *pcContentType; /* Content-Type 请求头值（无则 NULL） */
  const char *pcOrigin;      /* Origin 请求头值（用于 CSRF / DNS 重绑定核验，无则 NULL） */
  const uint8 *pu8Body;      /* 请求体只读指针（u32BodyLen==0 时可 NULL） */
  uint32 u32BodyLen;         /* 请求体字节数 */
  uint64 u64ContentLength;   /* Content-Length 头解析值（无则为 0） */
  bool_t bHasContentLength;  /* 是否携带显式 Content-Length 头 */
  bool_t bKeepAlive;         /* 客户端是否请求 HTTP/1.1 Keep-Alive */
  const dm_http_hdr_kv_st *pastHeaders; /* 自定义扩展请求头数组（只读借用） */
  uint32 u32HeaderCount;                /* 自定义扩展请求头数量 */
} dm_http_req_st;

typedef void (*dm_http_handler_cb)(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser);
typedef int (*dm_http_stream_head_cb)(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser,
                                      dm_out void **ppvStreamCtx);
typedef int (*dm_http_stream_chunk_cb)(dm_io void *pvStreamCtx, dm_in const uint8 *pu8Data,
                                       dm_in uint32 u32Len);
typedef void (*dm_http_stream_end_cb)(dm_io void *pvStreamCtx, dm_in int iRc);

/* 流式大请求体路由配置包（打包 5 项回调/限额，严格满足 T-RULE-11 <= 5 参） */
typedef struct dm_http_stream_opt
{
  uint64 u64MaxBodyBytes;            /* 流式请求体最大字节数（0 = 默认 DM_HTTP_DEFAULT_MAX_BODY） */
  dm_http_stream_head_cb pfOnHead;   /* 必填：收齐请求头时触发，返回 DM_OK 创建 *ppvStreamCtx */
  dm_http_stream_chunk_cb pfOnChunk; /* 必填：每块请求体到达时实时触发 */
  dm_http_stream_end_cb pfOnEnd;     /* 必填：请求体结束或连接中断时触发一次，用于清理上下文 */
  void *pvUser;                      /* 透传给 pfOnHead 的业务上下文指针 */
} dm_http_stream_opt_st;
typedef void (*dm_ws_msg_cb)(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bBinary,
                             dm_in const uint8 *pu8Data, dm_in uint32 u32Len, dm_io void *pvUser);
typedef void (*dm_ws_close_cb)(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16Code,
                               dm_io void *pvUser);

/* 扩展 HTTP 响应描述包（2 参数满足 T-RULE-11，支持附加自定义响应头） */
typedef struct dm_http_resp
{
  int iStatus;                            /* HTTP 状态码（100..599） */
  const char *pcContentType;              /* Content-Type 头值（NULL/空串默认 octet-stream） */
  const dm_http_hdr_kv_st *pastExtraHdrs; /* 可选额外响应头数组（仅借用，如 CORS/Cache-Control） */
  uint32 u32ExtraHdrCount;                /* 额外响应头数量（pastExtraHdrs==NULL 时须为 0） */
  const void *pvBody;                     /* 响应体只读指针（u32BodyLen==0 时可 NULL） */
  uint32 u32BodyLen;                      /* 响应体字节数 */
  bool_t bForceClose; /* DM_TRUE=发完响应带 Connection: close 并主动关连接；DM_FALSE=沿用请求
                         Keep-Alive */
} dm_http_resp_st;

/* RFC 9110 §14.1.2 单字节区间解析状态 */
typedef enum dm_http_range_status
{
  DM_HTTP_RANGE_NONE = 0, /* 无 Range 头或非 "bytes=" 单位 -> 忽略并按 200 整包语义处理 */
  DM_HTTP_RANGE_OK = 1,   /* 合法可满足单区间 -> 返回 206 Partial Content */
  DM_HTTP_RANGE_MULTI =
      2, /* 含逗号多区间（本层不拼 multipart/byteranges，交由上层裁决 200 或 416） */
  DM_HTTP_RANGE_UNSAT = 3 /* bytes= 语法畸形、越界或 0 字节资源 -> 返回 416 Range Not Satisfiable */
} dm_http_range_status_et;

/* RFC 9110 单字节区间解析结果（闭区间 [u64Start, u64End]，全 64 位支持 >50MiB 及 >4GiB 资源） */
typedef struct dm_http_range
{
  dm_http_range_status_et eStatus; /* 解析状态 */
  uint64 u64Start;                 /* 起始字节偏移（含） */
  uint64 u64End;                   /* 结束字节偏移（含，按 u64MaxChunkBytes 截顶） */
  uint64 u64Length;                /* 本次分片长度（u64End - u64Start + 1；非 OK 为 0） */
  uint64 u64Total;                 /* 资源总字节数（回显入参） */
} dm_http_range_st;

/* 仅头响应（HEAD）描述包（2 参数满足 T-RULE-11，支持 64 位 Content-Length 与自定义响应头，0
 * 字节响应体） */
typedef struct dm_http_head_resp
{
  int iStatus;               /* HTTP 状态码（100..599，通常 200） */
  const char *pcContentType; /* Content-Type 头值（NULL/空串默认 octet-stream） */
  const dm_http_hdr_kv_st
      *pastExtraHdrs;      /* 可选额外响应头数组（如 Accept-Ranges/Content-Disposition/CSP/CORS） */
  uint32 u32ExtraHdrCount; /* 额外响应头数量（pastExtraHdrs==NULL 时须为 0） */
  uint64 u64ContentLength; /* 64 位 Content-Length 声明值（实际不发送响应体字节） */
  bool_t bForceClose; /* DM_TRUE=发完带 Connection: close 并优雅关连接；DM_FALSE=沿用 Keep-Alive */
} dm_http_head_resp_st;

/* 设置 HTTP/WS 限额与安全策略（NULL 恢复默认） */
int dm_http_config_set(dm_in const dm_http_opt_st *pstOpt);

/* 注册 HTTP(6) / WS(7) 扩展协议插件到 dm_link（幂等），随后即可 dm_link_listen */
int dm_ext_http_register(void);

/* 重置 HTTP/WS 已注册路由与空闲态（仅在无活跃监听与连接时生效，忙碌返 DM_BUSY） */
int dm_ext_http_reset(void);

/* 查询最近一次 dm_link_listen(DM_LINK_PROTO_HTTP, ..., 0) 实际绑定的操作系统临时端口 */
uint16 dm_http_last_bound_port(void);

/* 按前缀匹配注册 HTTP 路由（最长前缀优先，重复返回 DM_EXISTS） */
int dm_http_route(dm_in const char *pcPathPrefix, dm_in dm_http_handler_cb pfCb,
                  dm_io void *pvUser);

/* 按前缀注册流式大请求体路由（绕过整包缓冲，适合大文件上传直落盘；2 参数过 T-RULE-11） */
int dm_http_stream_route(dm_in const char *pcPathPrefix, dm_in const dm_http_stream_opt_st *pstOpt);

/* 大小写无关查找自定义扩展请求头值（未命中返 NULL） */
const char *dm_http_req_header_get(dm_in const dm_http_req_st *pstReq, dm_in const char *pcName);

/* 解析 RFC 9110 §14.1.2 单字节 Range 请求头（支持 bytes=A-B / bytes=A- / bytes=-N；
 * u64MaxChunkBytes > 0 时将返回区间截顶至 <= u64MaxChunkBytes；纯无状态任意线程安全） */
int dm_http_range_parse(dm_in const char *pcRangeHdr, dm_in uint64 u64TotalBytes,
                        dm_in uint64 u64MaxChunkBytes, dm_out dm_http_range_st *pstOut);

/* 回复完整 HTTP 响应（自动补 Content-Length / Connection 头） */
int dm_http_reply(dm_in dm_conn_id_t u64ConnID, dm_in int iStatus, dm_in const char *pcContentType,
                  dm_in const void *pvBody, dm_in uint32 u32Len);

/* 回复完整 HTTP 响应（支持自定义响应头；校验 RFC 7230 头名/禁 CRLF/禁冲突保留头） */
int dm_http_reply_ex(dm_in dm_conn_id_t u64ConnID, dm_in const dm_http_resp_st *pstResp);

/* 回复仅头响应（HEAD，0 字节响应体，支持 64 位 Content-Length 与 RFC 7230 校验的自定义响应头） */
int dm_http_reply_head_ex(dm_in dm_conn_id_t u64ConnID, dm_in const dm_http_head_resp_st *pstHead);

/* 查询连接 TCP 待发剩余队列字节数（uv_stream_t.write_queue_size；受 libuv 部分写递减影响，
 * 不等同于底层在途堆分配；u64ConnID == DM_CONN_ID_INVALID 汇总全部活跃连接；未找到/关闭中返 0） */
size_t dm_http_tx_queued_bytes(dm_in dm_conn_id_t u64ConnID);

/* 查询 HTTP 传输层真实在途未释放写缓冲堆字节数（含 dm__http_write_st 头+HTTP 响应头+正文；
 * 仅在 dm_write 成功入队时增加、在 dm__http_on_write_done 释放时扣减，不受部分写提前递减影响；
 * u64ConnID == DM_CONN_ID_INVALID 返回全局含关闭中连接在内的全部在途未释放字节；未找到返 0） */
size_t dm_http_tx_inflight_bytes(dm_in dm_conn_id_t u64ConnID);

/* 将 HTTP 连接切换为 SSE 流式通道（写 200 text/event-stream + Cache-Control: no-cache） */
int dm_http_sse_begin(dm_in dm_conn_id_t u64ConnID);

/* 发送一条 SSE 事件（pcEvent 可 NULL；队列背压满返 DM_BUSY） */
int dm_http_sse_send(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcEvent,
                     dm_in const char *pcData);

/* 向 SSE 连接发送标准注释行（": <text>\n\n"），常用于保活心跳；pcComment 可 NULL/空串（发
 * ":\n\n"），内部将 \r/\n 清洗为空格；队列或传输层在途字节达高水位返 DM_BUSY；非
 * SSE/已关闭/排空关闭中返 DM_LINK_ERR_STATE */
int dm_http_sse_comment(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcComment);

/* 优雅结束 SSE 流（单轨统一接口）：
 * - pcEvent == NULL && pcData == NULL：纯排空关闭（0
 * 分配、不受高水位阻塞；无在途写立即优雅关闭，否则待在途写排空后自动关闭）；
 * - pcData != NULL：校验 pcEvent 不含 \r/\n 且高水位未满后，发送最后一个 SSE 事件并按 FIFO
 * 排空后优雅关闭；若同步分配或写提交失败，由传输层主动强关连接防悬空并返回对应错误码（DM_ALLOC /
 * DM_IO 等）；
 * - pcEvent != NULL && pcData == NULL：返 DM_INVALID（不关闭连接）。 */
int dm_http_sse_end(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcEvent,
                    dm_in const char *pcData);

/* 注册 WebSocket 升级路由（收到合法 Upgrade: websocket 自动完成 RFC 6455 握手） */
int dm_ws_route(dm_in const char *pcPath, dm_in dm_ws_msg_cb pfOnMsg,
                dm_in dm_ws_close_cb pfOnClose, dm_io void *pvUser);

/* 发送 WebSocket 文本或二进制帧（若对端需关闭发送 Close 帧后调 dm_link_close） */
int dm_ws_send(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bBinary, dm_in const void *pvData,
               dm_in uint32 u32Len);

/* 发送带 0x04 敏感语义的 WebSocket 帧（发送完成写回调内自动擦零发送缓冲） */
int dm_ws_send_sensitive(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bBinary,
                         dm_in const void *pvData, dm_in uint32 u32Len);

#ifdef __cplusplus
}
#endif

#endif /* DM_LINK_HTTP_H */
