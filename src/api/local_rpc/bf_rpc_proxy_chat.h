/**
 ******************************************************************************
 * @file    bf_rpc_proxy_chat.h
 * @brief   BF-638/BF-639 W1-A 独立聊天代理头（5910 chat.msg.send / 5913 chat.msg.continue
 *          Follower->Primary Channel 2 透明转发与 5911 turn_uid/fed_turn_uid 序列化）。
 ******************************************************************************
 */
#ifndef BF_RPC_PROXY_CHAT_H
#define BF_RPC_PROXY_CHAT_H

#include "bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_uid.h"

#ifdef __cplusplus
extern "C"
{
#endif

bool_t bf__rpc_try_proxy_chat_msg_send(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                       dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                       dm_out int *piRcOut);

bool_t bf__rpc_try_proxy_chat_continue(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                       dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                       dm_out int *piRcOut);

int bf__rpc_proxy_chat_parse_send_in(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                     dm_out bf_chat_msg_send_in_st *pstIn,
                                     dm_out int64 *pi64IdxConvOut, dm_out int64 *pi64IdxBotOut);

int bf__rpc_proxy_chat_resolve_continue(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                                        dm_out int64 *pi64ConvOut, dm_out int64 *pi64BotOut,
                                        dm_out const char **ppcTargetTurnUidOut);

void bf__rpc_proxy_chat_emit_history_ex(dm_in const bf_chat_msg_st *pastMsgs, dm_in uint32 u32Count,
                                        dm_in bool_t bHasMore,
                                        dm_in const bf_chat_conv_telemetry_st *pstTelOpt,
                                        dm_io bf__rpc_async_wrap_st *pstW);

#ifdef __cplusplus
}
#endif

#endif /* BF_RPC_PROXY_CHAT_H */
