/**
 ******************************************************************************
 * @file    bf_biz_chat_uid.h
 * @brief   BF-638 W1-A 聊天消息全局 UID 异步查询扩展契约（不改动冻结公开头 bf_biz_chat.h）。
 ******************************************************************************
 */
#ifndef BF_BIZ_CHAT_UID_H
#define BF_BIZ_CHAT_UID_H

#include "biz/chat/bf_biz_chat.h"

#ifdef __cplusplus
extern "C"
{
#endif

/**
 * @brief 异步按本机 chat_msg.id 解析全局 msg_uid（用于 Follower 代理 5910 转换 reply_to_msg_id）。
 *        遵循 DM 异步契约：仅返回 DM_OK 时保证回调 pfDone；非 DM_OK 时绝不回调。
 */
int bf_chat_msg_get_uid_async(dm_in int64 i64MsgID, dm_in bf_chat_id_cb pfDone, dm_io void *pvUser);

/**
 * @brief 续跑指定会话并校验 target_turn_uid（若该轮次已被更新轮次取代则原子返回 DM_BUSY）。
 */
int bf_chat_msg_continue_ex(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                            dm_in const char *pcTargetTurnUidOpt, dm_in bf_chat_dispatch_cb pfDone,
                            dm_io void *pvUser);

/**
 * @brief BF-1135: 续跑指定会话并附带 Follower 对等节点背书的 target_turn_started_ms。
 */
int bf_chat_msg_continue_with_ts(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                 dm_in const char *pcTargetTurnUidOpt,
                                 dm_in int64 i64TargetStartedMs, dm_in bf_chat_dispatch_cb pfDone,
                                 dm_io void *pvUser);

/**
 * @brief BF-1135: 异步按 (conv_id, turn_uid) 查询本机 chat_turn.started_ms（回退
 * chat_msg.created_ms）。 仅返回 DM_OK 时保证回调 pfDone(iRc, i64StartedMs, NULL, pvUser)；缺席时
 * i64StartedMs=0。
 */
int bf_chat_turn_get_started_ms_async(dm_in int64 i64ConvID, dm_in const char *pcTargetTurnUid,
                                      dm_in bf_chat_id_cb pfDone, dm_io void *pvUser);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_CHAT_UID_H */
