/**
 ******************************************************************************
 * @file    bf_biz_chat_export.c
 * @brief   B2 对话数据全库导出实现（P0-6 & P1-3）：
 *          严格遵循 BF-ARCH-02 表写隔离（仅读 biz/chat 独占表与 chat_proj.proj_uid），
 *          在 DB 线程事务内导出 chat_role/chat_group/chat_bot/chat_conv/chat_msg/chat_mem，
 *          严禁导出任何敏感凭据。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.export"

#include "bf_biz_chat_priv.h"

#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

static int bf_cio__sb_jstr(dm_io bf_chat_strbuf_st *pstSb, dm_in const char *pcStr)
{
  int iRc = bf_chat__sb_append_cstr(pstSb, "\"");
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_json_escaped(pstSb, (NULL != pcStr) ? pcStr : "");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_cstr(pstSb, "\"");
  }
  return iRc;
}

static int bf_cio__sb_kv_str(dm_io bf_chat_strbuf_st *pstSb, dm_in const char *pcPrefix,
                             dm_in const char *pcVal)
{
  int iRc = bf_chat__sb_append_cstr(pstSb, pcPrefix);
  if (DM_OK == iRc)
  {
    iRc = bf_cio__sb_jstr(pstSb, pcVal);
  }
  return iRc;
}

static const char *bf_cio__proj_where_clause(dm_in bool_t bIncludeArchived, dm_in int64 i64ProjID)
{
  if (i64ProjID > 0)
  {
    return (DM_TRUE == bIncludeArchived) ? " WHERE p.id = ?1 "
                                         : " WHERE p.id = ?1 AND p.archived = 0 ";
  }
  return (DM_TRUE == bIncludeArchived) ? "" : " WHERE p.archived = 0 ";
}

static int bf_cio__db_export_roles(dm_in dm_db_st *pstDb, dm_in const char *pcArchFilter,
                                   dm_in int64 i64ProjID, dm_io bf_chat_strbuf_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[1024];
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  (void)snprintf(acSql, sizeof(acSql),
                 "SELECT r.role_uid, COALESCE(p.proj_uid, ''), r.name, r.role_prompt "
                 "FROM chat_role r LEFT JOIN chat_proj p ON p.id = r.proj_id%s ORDER BY r.id ASC;",
                 pcArchFilter);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (i64ProjID > 0)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  }
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    if (u32Cnt > 0u)
    {
      iRc = bf_chat__sb_append_cstr(pstSb, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, "{\"role_uid\":", dm_db_col_text(pstStmt, 0));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"proj_uid\":", dm_db_col_text(pstStmt, 1));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"name\":", dm_db_col_text(pstStmt, 2));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"role_prompt\":", dm_db_col_text(pstStmt, 3));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_chat__sb_append_cstr(pstSb, "}");
    }
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  return iRc;
}

static int bf_cio__db_export_groups(dm_in dm_db_st *pstDb, dm_in const char *pcArchFilter,
                                    dm_in int64 i64ProjID, dm_io bf_chat_strbuf_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[1024];
  uint32 u32Cnt = 0u;
  int iRc = bf_chat__sb_append_cstr(pstSb, "],\"groups\":[");

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(acSql, sizeof(acSql),
                 "SELECT g.group_uid, COALESCE(p.proj_uid, ''), g.name, g.sort_order, g.collapsed "
                 "FROM chat_group g LEFT JOIN chat_proj p ON p.id = g.proj_id%s ORDER BY g.id ASC;",
                 pcArchFilter);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (i64ProjID > 0)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  }
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    char acNum[64];
    if (u32Cnt > 0u)
    {
      iRc = bf_chat__sb_append_cstr(pstSb, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, "{\"group_uid\":", dm_db_col_text(pstStmt, 0));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"proj_uid\":", dm_db_col_text(pstStmt, 1));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"name\":", dm_db_col_text(pstStmt, 2));
    }
    (void)snprintf(acNum, sizeof(acNum), ",\"sort_order\":%d,\"collapsed\":%d}",
                   dm_db_col_int(pstStmt, 3), (0 != dm_db_col_int(pstStmt, 4)) ? 1 : 0);
    if (DM_OK == iRc)
    {
      iRc = bf_chat__sb_append_cstr(pstSb, acNum);
    }
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  return iRc;
}

static int bf_cio__db_export_bots(dm_in dm_db_st *pstDb, dm_in const char *pcArchFilter,
                                  dm_in int64 i64ProjID, dm_io bf_chat_strbuf_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[1024];
  uint32 u32Cnt = 0u;
  int iRc = bf_chat__sb_append_cstr(pstSb, "],\"bots\":[");

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(
      acSql, sizeof(acSql),
      "SELECT b.bot_uid, COALESCE(p.proj_uid, ''), COALESCE(r.role_uid, ''), "
      "COALESCE(g.group_uid, ''), b.name, COALESCE(d.vendor, 'agy'), COALESCE(d.model, ''), "
      "COALESCE(d.effort, 'medium'), COALESCE(m.content, ''), b.role_name, "
      "COALESCE(b.avatar_json, '{}'), b.pinned, b.hidden, b.sort_order, b.handoff_summary, "
      "b.parent_bot_uid, b.ephemeral, b.retired_ms, COALESCE(b.org_role, 'worker') "
      "FROM chat_bot b "
      "LEFT JOIN chat_proj p ON p.id = b.proj_id "
      "LEFT JOIN chat_role r ON r.id = b.role_id "
      "LEFT JOIN chat_group g ON g.id = b.group_id "
      "LEFT JOIN chat_bot_device_binding d ON d.bot_id = b.id AND d.device_id = b.exec_device_id "
      "LEFT JOIN chat_mem_bot m ON m.bot_id = b.id%s ORDER BY b.id ASC;",
      pcArchFilter);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (i64ProjID > 0)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  }
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    char acMeta[192];
    if (u32Cnt > 0u)
    {
      iRc = bf_chat__sb_append_cstr(pstSb, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, "{\"bot_uid\":", dm_db_col_text(pstStmt, 0));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"proj_uid\":", dm_db_col_text(pstStmt, 1));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"role_legacy_id\":", dm_db_col_text(pstStmt, 2));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"group_legacy_id\":", dm_db_col_text(pstStmt, 3));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"name\":", dm_db_col_text(pstStmt, 4));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"role_name\":", dm_db_col_text(pstStmt, 9));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"vendor\":", dm_db_col_text(pstStmt, 5));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"model\":", dm_db_col_text(pstStmt, 6));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"effort\":", dm_db_col_text(pstStmt, 7));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"memory\":", dm_db_col_text(pstStmt, 8));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(
          pstSb, ",\"avatar_json\":", bf_chat__normalize_avatar_json(dm_db_col_text(pstStmt, 10)));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"parent_bot_uid\":", dm_db_col_text(pstStmt, 15));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(
          pstSb, ",\"org_role\":", bf_chat__normalize_org_role(dm_db_col_text(pstStmt, 18)));
    }
    if (DM_OK == iRc)
    {
      (void)snprintf(
          acMeta, sizeof(acMeta),
          ",\"pinned\":%d,\"hidden\":%d,\"sort_order\":%d,\"handoff_summary\":%d,"
          "\"ephemeral\":%d,\"retired_ms\":%lld}",
          (0 != dm_db_col_int(pstStmt, 11)) ? 1 : 0, (0 != dm_db_col_int(pstStmt, 12)) ? 1 : 0,
          dm_db_col_int(pstStmt, 13), (0 != dm_db_col_int(pstStmt, 14)) ? 1 : 0,
          (0 != dm_db_col_int(pstStmt, 16)) ? 1 : 0, (long long)dm_db_col_int64(pstStmt, 17));
      iRc = bf_chat__sb_append_cstr(pstSb, acMeta);
    }
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  return iRc;
}

static int bf_cio__db_export_conv_members(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                          dm_io bf_chat_strbuf_st *pstSb)
{
  dm_stmt_st *pstMb = NULL;
  uint32 u32M = 0u;
  int iRc = DM_OK;

  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT b.bot_uid FROM chat_conv_member m "
                          "JOIN chat_bot b ON b.id = m.bot_id WHERE m.conv_id=?1 "
                          "ORDER BY m.bot_id ASC;",
                          &pstMb))
  {
    return DM_OK;
  }
  (void)dm_db_bind_int64(pstMb, 1, i64ConvID);
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstMb)))
  {
    if (u32M > 0u)
    {
      iRc = bf_chat__sb_append_cstr(pstSb, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_jstr(pstSb, dm_db_col_text(pstMb, 0));
    }
    u32M++;
  }
  dm_db_finalize(pstMb);
  return iRc;
}

static int bf_cio__db_export_convs(dm_in dm_db_st *pstDb, dm_in const char *pcArchFilter,
                                   dm_in int64 i64ProjID, dm_io bf_chat_strbuf_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[1024];
  uint32 u32Cnt = 0u;
  int iRc = bf_chat__sb_append_cstr(pstSb, "],\"convs\":[");

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(
      acSql, sizeof(acSql),
      "SELECT c.id, c.conv_uid, COALESCE(p.proj_uid, ''), COALESCE(g.group_uid, ''), "
      "c.kind, c.title, c.pinned, c.dissolved, c.last_msg_ms, c.created_ms, c.updated_ms "
      "FROM chat_conv c "
      "LEFT JOIN chat_proj p ON p.id = c.proj_id "
      "LEFT JOIN chat_group g ON g.id = c.group_id%s ORDER BY c.id ASC;",
      pcArchFilter);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (i64ProjID > 0)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  }
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    int64 i64Cid = dm_db_col_int64(pstStmt, 0);
    char acMeta[192];
    if (u32Cnt > 0u)
    {
      iRc = bf_chat__sb_append_cstr(pstSb, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, "{\"conv_uid\":", dm_db_col_text(pstStmt, 1));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"proj_uid\":", dm_db_col_text(pstStmt, 2));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"group_legacy_id\":", dm_db_col_text(pstStmt, 3));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"kind\":", dm_db_col_text(pstStmt, 4));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"title\":", dm_db_col_text(pstStmt, 5));
    }
    if (DM_OK == iRc)
    {
      (void)snprintf(acMeta, sizeof(acMeta),
                     ",\"pinned\":%d,\"dissolved\":%d,\"last_msg_ms\":%lld,\"created_ms\":%lld,"
                     "\"updated_ms\":%lld,\"member_bot_legacy_ids\":[",
                     (0 != dm_db_col_int(pstStmt, 6)) ? 1 : 0,
                     (0 != dm_db_col_int(pstStmt, 7)) ? 1 : 0,
                     (long long)dm_db_col_int64(pstStmt, 8), (long long)dm_db_col_int64(pstStmt, 9),
                     (long long)dm_db_col_int64(pstStmt, 10));
      iRc = bf_chat__sb_append_cstr(pstSb, acMeta);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__db_export_conv_members(pstDb, i64Cid, pstSb);
    }
    if (DM_OK == iRc)
    {
      iRc = bf_chat__sb_append_cstr(pstSb, "]}");
    }
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  return iRc;
}

static int bf_cio__export_msg_ext_cols(dm_in dm_stmt_st *pstStmt, dm_io bf_chat_strbuf_st *pstSb)
{
  char acTs[160];
  int iRc = bf_cio__sb_kv_str(pstSb, ",\"card_json\":", dm_db_col_text(pstStmt, 8));
  if (DM_OK == iRc)
  {
    iRc = bf_cio__sb_kv_str(pstSb, ",\"thinking_text\":", dm_db_col_text(pstStmt, 9));
  }
  if (DM_OK == iRc)
  {
    iRc = bf_cio__sb_kv_str(pstSb, ",\"blocks_json\":", dm_db_col_text(pstStmt, 11));
  }
  if (DM_OK == iRc)
  {
    (void)snprintf(acTs, sizeof(acTs),
                   ",\"created_ms\":%lld,\"thinking_ms\":%lld,\"conv_seq\":%lld,"
                   "\"finished_at_ms\":%lld}",
                   (long long)dm_db_col_int64(pstStmt, 7), (long long)dm_db_col_int64(pstStmt, 10),
                   (long long)dm_db_col_int64(pstStmt, 12),
                   (long long)dm_db_col_int64(pstStmt, 13));
    iRc = bf_chat__sb_append_cstr(pstSb, acTs);
  }
  return iRc;
}

static int bf_cio__db_export_msgs(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                                  dm_in int64 i64ProjID, dm_in bool_t bIncludeMessages,
                                  dm_io bf_chat_strbuf_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[1024];
  uint32 u32Cnt = 0u;
  const char *pcMsgFilter = "";
  int iRc = bf_chat__sb_append_cstr(pstSb, "],\"msgs\":[");

  if ((DM_OK != iRc) || (DM_FALSE == bIncludeMessages))
  {
    return iRc;
  }
  if (i64ProjID > 0)
  {
    pcMsgFilter = (DM_TRUE == bIncludeArchived) ? " AND p.id = ?1"
                                                : " AND p.id = ?1 AND COALESCE(p.archived, 0) = 0";
  }
  else
  {
    pcMsgFilter = (DM_TRUE == bIncludeArchived) ? "" : " AND COALESCE(p.archived, 0) = 0";
  }
  (void)snprintf(
      acSql, sizeof(acSql),
      "SELECT m.msg_uid, COALESCE(c.conv_uid, ''), m.sender_type, COALESCE(b.bot_uid, ''), "
      "m.msg_kind, m.body_text, m.attachments_json, m.created_ms, m.card_json, "
      "m.thinking_text, m.thinking_ms, m.blocks_json, m.conv_seq, m.finished_at_ms "
      "FROM chat_msg m "
      "JOIN chat_conv c ON c.id = m.conv_id "
      "LEFT JOIN chat_proj p ON p.id = c.proj_id "
      "LEFT JOIN chat_bot b ON b.id = m.sender_bot_id "
      "WHERE m.queue_state != 'WITHDRAWN'%s ORDER BY m.conv_id ASC, m.conv_seq ASC;",
      pcMsgFilter);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (i64ProjID > 0)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  }
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    if (u32Cnt > 0u)
    {
      iRc = bf_chat__sb_append_cstr(pstSb, ",");
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, "{\"msg_uid\":", dm_db_col_text(pstStmt, 0));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"conv_uid\":", dm_db_col_text(pstStmt, 1));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"sender_type\":", dm_db_col_text(pstStmt, 2));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"sender_bot_legacy_id\":", dm_db_col_text(pstStmt, 3));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"msg_kind\":", dm_db_col_text(pstStmt, 4));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"body_text\":", dm_db_col_text(pstStmt, 5));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__sb_kv_str(pstSb, ",\"attachments_json\":", dm_db_col_text(pstStmt, 6));
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__export_msg_ext_cols(pstStmt, pstSb);
    }
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  return iRc;
}

static int bf_cio__db_export_global_mem(dm_in dm_db_st *pstDb, dm_io bf_chat_strbuf_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  const char *pcGm = "";
  int iRc = bf_chat__sb_append_cstr(pstSb, "],\"global_memory\":");

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT content FROM chat_mem_global WHERE id=1;", &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcT = dm_db_col_text(pstStmt, 0);
      if (NULL != pcT)
      {
        pcGm = pcT;
      }
    }
    iRc = bf_cio__sb_jstr(pstSb, pcGm);
    dm_db_finalize(pstStmt);
  }
  else
  {
    iRc = bf_cio__sb_jstr(pstSb, "");
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_cstr(pstSb, "}");
  }
  return iRc;
}

int bf_chat_export_extra_filtered_db(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                                     dm_in int64 i64ProjID, dm_in bool_t bIncludeMessages,
                                     dm_out char **ppcExtraJsonOut,
                                     dm_out char **ppcRedactedJsonOut)
{
  bf_chat_strbuf_st stSb;
  const char *pcArchFilter = bf_cio__proj_where_clause(bIncludeArchived, i64ProjID);
  int iRc = DM_OK;
  char *pcRedacted = NULL;

  if ((NULL == pstDb) || (NULL == ppcExtraJsonOut))
  {
    return DM_INVALID;
  }
  *ppcExtraJsonOut = NULL;
  if (NULL != ppcRedactedJsonOut)
  {
    *ppcRedactedJsonOut = NULL;
  }

  memset(&stSb, 0, sizeof(stSb));
  stSb.uMaxCap = BF_CHAT_EXPORT_MAX_BYTES;
  iRc = bf_chat__sb_append_cstr(&stSb, "{\"roles\":[");
  if (DM_OK == iRc)
  {
    iRc = bf_cio__db_export_roles(pstDb, pcArchFilter, i64ProjID, &stSb);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_cio__db_export_groups(pstDb, pcArchFilter, i64ProjID, &stSb);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_cio__db_export_bots(pstDb, pcArchFilter, i64ProjID, &stSb);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_cio__db_export_convs(pstDb, pcArchFilter, i64ProjID, &stSb);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_cio__db_export_msgs(pstDb, bIncludeArchived, i64ProjID, bIncludeMessages, &stSb);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_cio__db_export_global_mem(pstDb, &stSb);
  }
  if (DM_OK != iRc)
  {
    bf_chat__sb_free(&stSb);
    return iRc;
  }

  if (NULL != ppcRedactedJsonOut)
  {
    pcRedacted = (char *)dm_malloc_tag(3u, DM_MEM_TAG_SCENARIO);
    if (NULL == pcRedacted)
    {
      bf_chat__sb_free(&stSb);
      return DM_ALLOC;
    }
    memcpy(pcRedacted, "[]", 3u);
    *ppcRedactedJsonOut = pcRedacted;
  }
  *ppcExtraJsonOut = stSb.pcBuf;
  return DM_OK;
}

int bf_chat_export_extra_db(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                            dm_out char **ppcExtraJsonOut, dm_out char **ppcRedactedJsonOut)
{
  return bf_chat_export_extra_filtered_db(pstDb, bIncludeArchived, 0, DM_TRUE, ppcExtraJsonOut,
                                          ppcRedactedJsonOut);
}
