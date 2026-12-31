/**
 ******************************************************************************
 * @file    bf_biz_chat_ext.h
 * @brief   B2 对话扩展公开契约：BF-696 不可变动作幂等会话/压缩接口与
 *          BF-711/BF-714 成员/范围只读数据库查询助手。
 ******************************************************************************
 */
#ifndef BF_BIZ_CHAT_EXT_H
#define BF_BIZ_CHAT_EXT_H

/* 本头文件由 bf_biz_chat.h 末尾引入（已处于 extern "C" 块内且已含全部基础类型） */

/* BF-696: 带不可变 action_id/event_id 幂等键的压缩与新会话入口（0 依赖可变 last_seq） */
int bf_chat_session_new_ex(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in bool_t bWriteHandoff,
                           dm_in const char *pcActionIdOpt, dm_in bf_chat_rc_cb pfDone,
                           dm_io void *pvUser);
int bf_chat_handoff_persist_ex(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                               dm_in uint64 u64UsedTokens, dm_in uint64 u64ContextWindow,
                               dm_in const char *pcSummaryOpt, dm_in const char *pcActionIdOpt,
                               dm_in bf_chat_id_cb pfDone, dm_io void *pvUser);
int bf_chat_slash_exec_ex(dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                          dm_in const char *pcCmd, dm_in const char *pcArgs,
                          dm_in const char *pcActionIdOpt, dm_in bf_chat_slash_exec_cb pfDone,
                          dm_io void *pvUser);

/* BF-714 / BF-711: 会话成员归属与作用域内 Bot 清单只读 DB 查询（L4 通过 L3 查表，0 跨层 SQL） */
int bf_chat_conv_check_member_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                 dm_out int64 *pi64ProjIDOut, dm_out bool_t *pbIsMemberOut);
int bf_chat_list_scope_bots_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID, dm_in int64 i64ConvID,
                               dm_out int64 *pi64BotIDsOut,
                               dm_out char (*paacBotUidsOut)[BF_CHAT_UID_CAP], dm_in uint32 u32Cap,
                               dm_out uint32 *pu32CountOut);

/* BF-849: 调用 Bot 本机活跃原生会话只读 DB 查询（L4 通过 L3 查表，0 跨层 SQL） */
#define BF_CHAT_NATIVE_SESS_ID_MAX 127u

typedef struct bf_chat_active_sess_item
{
  char acVendor[BF_CHAT_SHORT_CAP];
  char acNativeSessID[BF_CHAT_NATIVE_SESS_ID_MAX + 1u];
  bool_t bSessIdOverlong;
} bf_chat_active_sess_item_st;

int bf_chat_list_active_local_sessions_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                          dm_in const char *pcLocalDeviceID,
                                          dm_out bf_chat_active_sess_item_st *pastOut,
                                          dm_in uint32 u32Cap, dm_out uint32 *pu32CountOut);

/* T4-ISS-07: 角色声明式 MCP 绑定严格校验与异步落盘（复用 chat_role.mcp_bindings_json） */
int bf_chat_role_mcp_bindings_validate(dm_in const char *pcJson, dm_out char *pcNormOut,
                                       dm_in size_t uNormCap, dm_out char *pcErrOut,
                                       dm_in size_t uErrCap);
int bf_chat_role_mcp_bindings_set(dm_in int64 i64ProjID, dm_in int64 i64RoleID,
                                  dm_in const char *pcBindingsJson, dm_in bf_chat_rc_cb pfDone,
                                  dm_io void *pvUser);

#endif /* BF_BIZ_CHAT_EXT_H */
