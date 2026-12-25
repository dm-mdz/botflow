/**
 ******************************************************************************
 * @file    bf_biz_chat_stream_msg.h
 * @brief   BF-623 S-1 & ANOM-15 预建永久 msg_id(status='streaming') 单源流式消息、
 *          周期 Checkpoint、优雅停机冲刷、原地转正、异步开轮与崩溃恢复契约。
 ******************************************************************************
 */
#ifndef BF_BIZ_CHAT_STREAM_MSG_H
#define BF_BIZ_CHAT_STREAM_MSG_H

#include "biz/chat/bf_biz_chat.h"

#include <dm/db.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct bf_chat_turn_draft_in
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  const char *pcReplyText;
  const char *pcThinkingText;
  int64 i64ThinkingMs;
  const char *pcBlocksJson;
} bf_chat_turn_draft_in_st;

typedef struct bf_chat_stream_msg_precreate_in
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64ReplyToMsgID;
  bool_t bIsSegment; /* Steer 分段第 2+ 段置 DM_TRUE */
  const char *pcLocalDeviceID;
} bf_chat_stream_msg_precreate_in_st;

typedef struct bf_chat_stream_msg_precreate_out
{
  int64 i64MsgID;
  int64 i64ConvSeq;
  char acMsgUID[BF_CHAT_UID_CAP];
} bf_chat_stream_msg_precreate_out_st;

typedef void (*bf_chat_precreate_cb)(dm_in int iRc,
                                     dm_in const bf_chat_stream_msg_precreate_out_st *pstOut,
                                     dm_io void *pvUser);

typedef struct bf_chat_msg_promote_in
{
  int64 i64MsgID; /* 可选：>0 时精确按预建 msg_id 原位更新，0 时回退 turn_id+streaming */
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64ReplyToMsgID;
  int64 i64ThinkingMs;
  int64 i64NowMs;
  const char *pcMsgKind;
  const char *pcReplyText;
  const char *pcThinkingText;
  const char *pcBlocksJson;
  const char *pcCardJson;
  const char *pcStatus;
  const char *pcLocalDeviceID;
} bf_chat_msg_promote_in_st;

/* 公开接口（供 L4 api/agent_acp 调用） */
int bf_chat_turn_precreate_msg(dm_in const bf_chat_stream_msg_precreate_in_st *pstIn,
                               dm_in bf_chat_precreate_cb pfDone, dm_io void *pvUser);
int bf_chat_turn_stream_checkpoint(dm_in int64 i64MsgID,
                                   dm_in const bf_chat_turn_draft_in_st *pstIn,
                                   dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);
int bf_chat_turn_shutdown_flush(dm_in int64 i64MsgID, dm_in const bf_chat_turn_draft_in_st *pstIn);
int bf_chat_turn_discard_streaming_msg(dm_in int64 i64TurnID, dm_in int64 i64ConvID,
                                       dm_in int64 i64BotID, dm_in int64 i64MsgIDOpt,
                                       dm_in bool_t bEmitSegmentReset);
int bf_chat_msg_append_tail_text(dm_in int64 i64MsgID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                 dm_in int64 i64TurnID, dm_in const char *pcTailText);

/* B2 内部 DB 事务辅助（供 bf_biz_chat_history.c / bf_biz_chat_steer.c 调用） */
bool_t bf_chat__stream_has_payload(dm_in const char *pcReply, dm_in const char *pcThink,
                                   dm_in const char *pcBlocks);
int bf_chat__db_promote_or_insert_msg(dm_in dm_db_st *pstDb,
                                      dm_in const bf_chat_msg_promote_in_st *pstIn,
                                      dm_out int64 *pi64MsgIDOut, dm_out int64 *pi64SeqOut,
                                      dm_out char *pcUidOut, dm_in size_t uUidCap,
                                      dm_out int64 *pi64ReplacedMsgIDOut);
void bf_chat__db_delete_turn_streaming_msg(dm_in dm_db_st *pstDb, dm_in int64 i64TurnID,
                                           dm_out int64 *pi64DeletedMsgIDOut);
void bf_chat__db_recover_streaming_on_boot(dm_in dm_db_st *pstDb, dm_in const char *pcDev,
                                           dm_in int64 i64NowMs);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_CHAT_STREAM_MSG_H */
