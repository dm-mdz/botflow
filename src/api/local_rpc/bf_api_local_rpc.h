/**
 ******************************************************************************
 * @file    bf_api_local_rpc.h
 * @brief   BotFlow 三期 L4 本地 RPC 统一总线公开接口（支持 DM IPC/TCP/HTTP/WS 帧收发、
 *          同进程直调、179 项 RPC 角色/体积/0x04 敏感帧强校验及 P4-B/P4-C 回调挂接）。
 ******************************************************************************
 */
#ifndef BF_API_LOCAL_RPC_H
#define BF_API_LOCAL_RPC_H

#include <dm/errno.h>
#include <dm/frame.h>
#include <dm/link.h>
#include <dm/type.h>
#include "api/local_rpc/bf_rpc_gen.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* 统一响应结果对象（同步调度使用，须调用 bf_api_local_rpc_resp_free 释放） */
typedef struct bf_api_rpc_resp
{
  int iCode;
  char *pcJson;
  size_t uLen;
} bf_api_rpc_resp_st;

/* RPC 元数据只读描述符（100% 对齐 schema/rpc_api.json） */
typedef struct bf_rpc_meta
{
  uint32 u32LinkID;
  const char *pcName;
  uint16 u16ModID;
  uint32 u32RolesMask;
  uint32 u32IfaceFlags;
  bool_t bPrimaryOnly;
  uint32 u32MaxReqBytes;
} bf_rpc_meta_st;

/* 异步 RPC 完成回调（主事件循环线程触发） */
typedef void (*bf_api_rpc_done_cb)(dm_in int iRc, dm_in const char *pcRespJson,
                                   dm_in size_t uRespLen, dm_io void *pvUser);

/* 外部 L4 同级模块扩展分发回调（供 P4-B agent/mcp、P4-C proxy 零耦合挂载） */
typedef int (*bf_api_rpc_ext_fn)(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                                 dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                                 dm_io void *pvExtUser);

typedef void (*bf_api_rpc_shutdown_fn)(dm_io void *pvUser);

/* 跨设备/本地轮次取消通知钩子（用于 dev.turn.cancel 同步取消 L4 ACP 槽位） */
typedef int (*bf_api_rpc_turn_cancel_fn)(dm_in int64 i64TurnID, dm_in int64 i64BotID,
                                         dm_io void *pvUser);
typedef int (*bf_api_rpc_remote_turn_cancel_fn)(dm_in const char *pcOriginDeviceID,
                                                dm_in int64 i64OriginTurnID,
                                                dm_in const char *pcBotUid, dm_io void *pvUser);
typedef int (*bf_api_rpc_remote_turn_steer_fn)(dm_in const char *pcOriginDeviceID,
                                               dm_in const char *pcTurnUID,
                                               dm_in int64 i64OriginTurnID,
                                               dm_in const char *pcBotUid,
                                               dm_in const char *pcPrompt,
                                               dm_in const char *pcAttachJson, dm_io void *pvUser);
typedef void (*bf_api_rpc_remote_turn_fn)(dm_in const char *pcOriginDeviceID, dm_in int64 i64TurnID,
                                          dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                          dm_in const char *pcBotUid, dm_in const char *pcConvUid,
                                          dm_in const char *pcPrompt,
                                          dm_in const char *pcAttachJson, dm_io void *pvUser);
typedef int (*bf_api_rpc_remote_turn_epoch_fn)(dm_in const char *pcOriginDeviceID,
                                               dm_in int64 i64TurnID, dm_in int64 i64ConvID,
                                               dm_in int64 i64BotID, dm_in int64 i64BindEpoch,
                                               dm_in const char *pcBotUid,
                                               dm_in const char *pcConvUid,
                                               dm_in const char *pcPrompt,
                                               dm_in const char *pcAttachJson, dm_io void *pvUser);

/* 出站代理持久化读写钩子（桥接至 api/proxy 独占 proxy_config 表，满足 BF-ARCH-01/02） */
typedef int (*bf_api_rpc_proxy_get_fn)(dm_out bool_t *pbConfigured, dm_out char *pcUrl,
                                       dm_in size_t uUrlCap, dm_out char *pcUser,
                                       dm_in size_t uUserCap, dm_out char *pcSecretRef,
                                       dm_in size_t uRefCap, dm_out bool_t *pbHasPass,
                                       dm_out char *pcNoProxy, dm_in size_t uNoProxyCap,
                                       dm_io void *pvUser);
typedef int (*bf_api_rpc_proxy_set_fn)(dm_in const char *pcUrl, dm_in const char *pcUser,
                                       dm_in const char *pcSecretRef, dm_in bool_t bHasPass,
                                       dm_in const char *pcNoProxy, dm_io void *pvUser);

/* BF-497: 查询 ACP 活跃流式快照（i64ConvID > 0 返单条对象 JSON；<= 0 返全部活跃流 JSON 数组） */
typedef int (*bf_api_rpc_active_stream_fn)(dm_in int64 i64ConvID, dm_in int64 i64BotIDOpt,
                                           dm_out char **ppcJsonOut, dm_out size_t *puLenOut,
                                           dm_io void *pvUser);
typedef void (*bf_api_rpc_remote_stream_fn)(dm_in int64 i64TurnID, dm_in int64 i64ConvID,
                                            dm_in int64 i64BotID, dm_in const char *pcTagOpt,
                                            dm_in const char *pcPayloadOpt,
                                            dm_in size_t uPayloadLen, dm_io void *pvUser);
typedef void (*bf_api_rpc_model_reprobe_fn)(dm_in bool_t bForce, dm_in const char *pcVendorOpt,
                                            dm_io void *pvUser);

typedef struct bf_api_local_rpc_opt
{
  const char *pcLocalHost;     /* HTTP/WS 监听地址，默认 "127.0.0.1" */
  uint16 u16HttpPort;          /* >0 时自动启用 DM HTTP/WS 监听，0 表示不启 HTTP */
  const char *pcTcpHost;       /* DM Frame TCP 监听地址（可选） */
  uint16 u16TcpPort;           /* >0 时启用 DM Frame TCP 监听 */
  const char *pcIpcPath;       /* 非空时启用 DM Frame IPC（UDS / Named Pipe）监听 */
  const char *pcLocalDeviceID; /* 本机设备 ID，默认 "dev_local" */
  const char *pcAuthToken;     /* 本地鉴权令牌（可选，非空时校验 Authorization / hello token） */
  const char *pcLogFilePath;   /* 核心日志文件路径（供 dm.log.recent 覆盖全模块 DM_LOG_*） */
  const char *pcDataDir;       /* 核心数据目录（供 biz/voice 等本地配置落盘与惰性初始化） */
  const char *
      pcRootDataDir; /* 多账号根数据目录（accounts_registry.json 所在根目录，缺省回退 pcDataDir） */
  bf_api_rpc_ext_fn pfProxyDispatch; /* P4-C proxy.* (6913..6918) */
  void *pvProxyUser;
  bf_api_rpc_ext_fn pfAcpDispatch; /* P4-B agent.* (5377..5381) */
  void *pvAcpUser;
  bf_api_rpc_ext_fn pfMcpDispatch; /* P4-B mcp.* (5124) */
  void *pvMcpUser;
  bf_api_rpc_shutdown_fn pfOnShutdown;
  void *pvShutdownUser;
  bf_api_rpc_turn_cancel_fn pfOnTurnCancel;
  void *pvTurnCancelUser;
  bf_api_rpc_remote_turn_cancel_fn pfOnRemoteTurnCancel;
  void *pvRemoteTurnCancelUser;
  bf_api_rpc_remote_turn_steer_fn pfOnRemoteTurnSteer;
  void *pvRemoteTurnSteerUser;
  bf_api_rpc_remote_turn_fn pfOnRemoteTurnDispatch;
  bf_api_rpc_remote_turn_epoch_fn pfOnRemoteTurnDispatchEpoch;
  void *pvRemoteTurnUser;
  bf_api_rpc_proxy_get_fn pfOutboundProxyGet;
  bf_api_rpc_proxy_set_fn pfOutboundProxySet;
  void *pvOutboundProxyUser;
  bf_api_rpc_active_stream_fn pfGetActiveStream;
  void *pvActiveStreamUser;
  bf_api_rpc_remote_stream_fn pfOnRemoteStreamEv;
  void *pvRemoteStreamEvUser;
  bf_api_rpc_model_reprobe_fn pfOnModelReprobe;
  void *pvModelReprobeUser;
  void (*pfOnConnClose)(dm_in dm_conn_id_t u64ConnID);
} bf_api_local_rpc_opt_st;

/* 生命周期 */
int bf_api_local_rpc_init(dm_in const bf_api_local_rpc_opt_st *pstOpt);
void bf_api_local_rpc_fini(void);

/* 运行期为 P4-B / P4-C 动态挂接模块级处理器（按 BF_MOD_ID_*） */

/* 异步分发（原生事件循环非阻塞；适用于 dm_link / dm_http / dm_ws 回调内） */
int bf_api_local_rpc_dispatch_async(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                    dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                    dm_in size_t uReqLen, dm_in bf_api_rpc_done_cb pfDone,
                                    dm_io void *pvUser);

/* 可写缓冲异步分发（敏感 RPC 缺 0x04 或分发完成后立即对 pu8ReqJson 执行 dm_crypto_zero） */

/* 同步分发（主线程顶层调用或单元测试用，异步 DB 任务自动泵 dm_default_loop 至完成） */

/* MCP -> 本地 Shell 浏览器零明文自动填表桥接入口（含 tail pvUser 以直挂 bf_api_mcp_opt_st） */
int bf_api_local_rpc_browser_autofill(dm_in int64 i64ProjID, dm_in const char *pcExpOrigin,
                                      dm_in const char *pcTargetUrlOpt,
                                      dm_in const char *pcSelectorOpt, dm_in const char *pcRefID,
                                      dm_in uint32 u32TimeoutMs, dm_in bf_api_rpc_done_cb pfDone,
                                      dm_io void *pvDoneUser, dm_io void *pvUser);

/* BF-487 / BF-756 / BF-762: MCP -> 浏览器 CDP / Act 真实桥接入口（含 tail pvUser） */
int bf_api_local_rpc_browser_cdp(dm_in int64 i64ProjID, dm_in const char *pcMethod,
                                 dm_in const char *pcUrlOpt, dm_in const char *pcParamsJsonOpt,
                                 dm_in uint32 u32TimeoutMs, dm_in bf_api_rpc_done_cb pfDone,
                                 dm_io void *pvDoneUser, dm_io void *pvUser);
int bf_api_local_rpc_browser_cdp_ex(dm_in int64 i64ProjID, dm_in int64 i64BotIdOpt,
                                    dm_in const char *pcMethod, dm_in const char *pcUrlOpt,
                                    dm_in const char *pcPeerIdOpt, dm_in const char *pcTabIdOpt,
                                    dm_in const char *pcParamsJsonOpt, dm_in uint32 u32TimeoutMs,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                                    dm_io void *pvUser);
int bf_api_local_rpc_browser_act(dm_in int64 i64ProjID, dm_in int64 i64BotIdOpt,
                                 dm_in const char *pcAction, dm_in const char *pcUrlOpt,
                                 dm_in const char *pcPeerIdOpt, dm_in const char *pcTabIdOpt,
                                 dm_in const char *pcParamsJsonOpt, dm_in uint32 u32TimeoutMs,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                                 dm_io void *pvUser);

/* 跨设备 Channel 2 入站 RPC 统一入口（供同步传输层回调，自动路由至本地 RPC 总线） */
void bf_api_local_rpc_on_peer_req(dm_in const char *pcSrcPeerID, dm_in uint32 u32ReqID,
                                  dm_in uint32 u32LinkID, dm_in uint8 u8FrameFlags,
                                  dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                  dm_io void *pvUser);

/* 元数据查表 */
const bf_rpc_meta_st *bf_api_local_rpc_find(dm_in uint32 u32LinkID);
const bf_rpc_meta_st *bf_api_local_rpc_find_by_name(dm_in const char *pcName);
uint32 bf_api_local_rpc_count(void);
const bf_rpc_meta_st *bf_api_local_rpc_at(dm_in uint32 u32Idx);
const char *bf_api_local_rpc_boot_id(void);
void bf_rpc_session_set_rebind_supported(dm_in bool_t bSupported);
bool_t bf_rpc_session_take_rebind_req(void);
bool_t bf_rpc_session_take_sup_exit42(void);
void bf_rpc_session_set_switch_state(dm_in bool_t bSwitching);

#ifdef __cplusplus
}
#endif

#endif /* BF_API_LOCAL_RPC_H */
