/**
 ******************************************************************************
 * @file    bf_biz_chat_attach.h
 * @brief   B2 对话附件索引、元数据落表、前置权限校验与 CAS pin 回滚异步契约
 *          （剥离 L3 file_http 与 mcp_chat_attach 的 dm_db_submit，零改动 bf_biz_chat.h）。
 ******************************************************************************
 */
#ifndef BF_BIZ_CHAT_ATTACH_H
#define BF_BIZ_CHAT_ATTACH_H

#include "biz/chat/bf_biz_chat.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_CHAT_ATTACH_PREFLIGHT_SESS_MAX 4u

typedef struct bf_chat_attach_preflight_out
{
  int64 i64ProjID;
  bool_t bIsMember;
  char acBotUid[BF_CHAT_UID_CAP];
  bf_chat_active_sess_item_st astActiveSess[BF_CHAT_ATTACH_PREFLIGHT_SESS_MAX];
  uint32 u32ActiveSessCount;
} bf_chat_attach_preflight_out_st;

typedef void (*bf_chat_attach_preflight_cb)(dm_in int iRc,
                                            dm_in const bf_chat_attach_preflight_out_st *pstOut,
                                            dm_io void *pvUser);

void bf_biz_chat_attach_meta_submit_async(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                          dm_in int64 i64ConvID, dm_in const char *pcFilePath,
                                          dm_in const char *pcSha256Opt,
                                          dm_in const char *pcMimeOpt, dm_in int64 i64SizeBytes,
                                          dm_in const char *pcLocalDevOpt);

void bf_biz_chat_attach_index_msg_async(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                        dm_in const char *pcAttachmentsJson,
                                        dm_in const char *pcLocalDevOpt);

void bf_biz_chat_attach_rollback_pins_async(dm_in const char (*pacSha)[65],
                                            dm_in const char (*pacCasPath)[512],
                                            dm_in uint32 u32Count);

int bf_biz_chat_attach_preflight_async(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                       dm_in int64 i64ConvID, dm_in bool_t bCheckConvMember,
                                       dm_in const char *pcLocalDev,
                                       dm_in bf_chat_attach_preflight_cb pfDone,
                                       dm_io void *pvUser);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_CHAT_ATTACH_H */
