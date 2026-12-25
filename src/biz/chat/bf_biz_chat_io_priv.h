/**
 ******************************************************************************
 * @file    bf_biz_chat_io_priv.h
 * @brief   B2 对话数据导入模块内部共享助手（仅供 bf_biz_chat_io*.c 内部包含）。
 ******************************************************************************
 */
#ifndef BF_BIZ_CHAT_IO_PRIV_H
#define BF_BIZ_CHAT_IO_PRIV_H

#include "bf_biz_chat_priv.h"

#include <dm/json.h>

#define BF_CHAT_IO_MAX_ITEMS 16384u
#define BF_CHAT_IO_MAX_MSGS 262144u
#define BF_CHAT_IO_MAX_MEM_BYTES (64u * 1024u)

bool_t bf_cio__pick_key3(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                         dm_in const char *pcArr, dm_in uint32 u32I, dm_in const char *pcK1,
                         dm_in const char *pcK2, dm_in const char *pcK3, dm_out char *pcOut,
                         dm_in size_t uCap);
bool_t bf_cio__pick_obj_key3(dm_in const dm_json_val_t *pstObj, dm_in const char *pcP1,
                             dm_in const char *pcP2, dm_in const char *pcP3, dm_out char *pcOut,
                             dm_in size_t uCap);
const char *bf_cio__pick_obj_str4(dm_in const dm_json_val_t *pstObj, dm_in const char *pcP1,
                                  dm_in const char *pcP2, dm_in const char *pcP3,
                                  dm_in const char *pcP4);
const char *bf_cio__normalize_msg_sender(dm_in const dm_json_val_t *pstMsg,
                                         dm_in int64 i64SenderBotID);
int bf_cio__db_dedup_or_alloc_uid(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                  dm_in const char *pcType, dm_in const char *pcPrefix,
                                  dm_in const char *pcKey, dm_in const char *pcSrcUid,
                                  dm_in const char *pcUidSql, dm_in int64 i64NowMs,
                                  dm_io bf_chat_import_counts_st *pstCnt, dm_out char *pcUidOut,
                                  dm_in size_t uUidCap);
int64 bf_cio__db_resolve_entity(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                dm_in const char *pcType, dm_in const char *pcRef,
                                dm_in const char *pcUidSql);
int bf_cio__db_map_put_alias(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                             dm_in const char *pcType, dm_in const char *pcKey,
                             dm_in const char *pcUidOpt, dm_in int64 i64ID, dm_in int64 i64NowMs);
int bf_cio__db_upsert_bot_mem(dm_in dm_db_st *pstDb, dm_in int64 i64BotID, dm_in const char *pcMem,
                              dm_in int64 i64NowMs, dm_io bf_chat_import_counts_st *pstCnt);

int bf_cio__db_import_msgs_stream(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                  dm_in const char *pcPayloadJson, dm_in size_t uPayloadLen,
                                  dm_in const char *pcBase, dm_in int64 i64NowMs,
                                  dm_io bf_chat_import_counts_st *pstCnt);
int bf_cio__db_import_mems(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                           dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                           dm_in int64 i64NowMs, dm_io bf_chat_import_counts_st *pstCnt);

#endif /* BF_BIZ_CHAT_IO_PRIV_H */
