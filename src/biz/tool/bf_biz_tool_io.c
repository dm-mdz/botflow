/**
 ******************************************************************************
 * @file    bf_biz_tool_io.c
 * @brief   B4 附件索引、附件保留策略与受管附件目录的全库导出与幂等导入实现。
 *          严格遵循 BF-ARCH-02（仅写 tool_attach_* 表，绝不写 chat_legacy_map）
 *          与 BF-ARCH-05（DB 函数名含 _db）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.io"

#include "bf_biz_tool_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"

#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define BF_TOOL_IO_MAX_ITEMS 4096u

typedef struct bf_tool_io_sb
{
  char *pcBuf;
  size_t uLen;
  size_t uCap;
} bf_tool_io_sb_st;

static void bf_tool_io__sb_free(dm_io bf_tool_io_sb_st *pstSb)
{
  if (NULL != pstSb->pcBuf)
  {
    dm_free_tag(pstSb->pcBuf);
    pstSb->pcBuf = NULL;
  }
  pstSb->uLen = 0u;
  pstSb->uCap = 0u;
}

static int bf_tool_io__sb_grow(dm_io bf_tool_io_sb_st *pstSb, dm_in size_t uAdd)
{
  size_t uNeed = pstSb->uLen + uAdd + 1u;
  size_t uNewCap = 0u;
  char *pcNew = NULL;

  if (uNeed <= pstSb->uCap)
  {
    return DM_OK;
  }
  uNewCap = (0u == pstSb->uCap) ? 512u : pstSb->uCap;
  while (uNewCap < uNeed)
  {
    uNewCap *= 2u;
  }
  if (NULL == pstSb->pcBuf)
  {
    pcNew = (char *)dm_malloc_tag(uNewCap, DM_MEM_TAG_SCENARIO);
  }
  else
  {
    pcNew = (char *)dm_realloc_tag(pstSb->pcBuf, uNewCap);
  }
  if (NULL == pcNew)
  {
    return DM_ALLOC;
  }
  pstSb->pcBuf = pcNew;
  pstSb->uCap = uNewCap;
  return DM_OK;
}

static int bf_tool_io__sb_app(dm_io bf_tool_io_sb_st *pstSb, dm_in const char *pcStr)
{
  size_t uLen = 0u;
  int iRc = DM_OK;

  if (NULL == pcStr)
  {
    return DM_OK;
  }
  uLen = strlen(pcStr);
  iRc = bf_tool_io__sb_grow(pstSb, uLen);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (uLen > 0u)
  {
    memcpy(pstSb->pcBuf + pstSb->uLen, pcStr, uLen);
    pstSb->uLen += uLen;
  }
  pstSb->pcBuf[pstSb->uLen] = '\0';
  return DM_OK;
}

static int bf_tool_io__sb_jstr(dm_io bf_tool_io_sb_st *pstSb, dm_in const char *pcStr)
{
  const unsigned char *pu8P = (const unsigned char *)((NULL != pcStr) ? pcStr : "");
  size_t uLen = strlen((const char *)pu8P);
  size_t uPos = 0u;
  int iRc = bf_tool_io__sb_app(pstSb, "\"");

  while ((DM_OK == iRc) && (uPos < uLen))
  {
    char acEsc[8];
    unsigned char u8C = pu8P[uPos];
    if (u8C >= 0x80u)
    {
      size_t uSeq = bf_utf8_valid_seq_len_n(pu8P + uPos, uLen - uPos);
      if (uSeq > 0u)
      {
        memcpy(acEsc, pu8P + uPos, uSeq);
        acEsc[uSeq] = '\0';
        iRc = bf_tool_io__sb_app(pstSb, acEsc);
        uPos += uSeq;
      }
      else
      {
        iRc = bf_tool_io__sb_app(pstSb, "\xEF\xBF\xBD");
        uPos += 1u;
      }
      continue;
    }
    uPos++;
    if ('"' == u8C)
    {
      iRc = bf_tool_io__sb_app(pstSb, "\\\"");
    }
    else if ('\\' == u8C)
    {
      iRc = bf_tool_io__sb_app(pstSb, "\\\\");
    }
    else if ('\b' == u8C)
    {
      iRc = bf_tool_io__sb_app(pstSb, "\\b");
    }
    else if ('\f' == u8C)
    {
      iRc = bf_tool_io__sb_app(pstSb, "\\f");
    }
    else if ('\n' == u8C)
    {
      iRc = bf_tool_io__sb_app(pstSb, "\\n");
    }
    else if ('\r' == u8C)
    {
      iRc = bf_tool_io__sb_app(pstSb, "\\r");
    }
    else if ('\t' == u8C)
    {
      iRc = bf_tool_io__sb_app(pstSb, "\\t");
    }
    else if (u8C < 0x20u)
    {
      (void)snprintf(acEsc, sizeof(acEsc), "\\u%04x", (unsigned)u8C);
      iRc = bf_tool_io__sb_app(pstSb, acEsc);
    }
    else
    {
      acEsc[0] = (char)u8C;
      acEsc[1] = '\0';
      iRc = bf_tool_io__sb_app(pstSb, acEsc);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_tool_io__sb_app(pstSb, "\"");
  }
  return iRc;
}

static bool_t bf_tool_io__has_table_db(dm_in dm_db_st *pstDb, dm_in const char *pcName)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bFound = DM_FALSE;

  if (DM_OK !=
      dm_db_prep(pstDb, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1;", &pstStmt))
  {
    return DM_FALSE;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcName, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    bFound = DM_TRUE;
  }
  dm_db_finalize(pstStmt);
  return bFound;
}

static int64 bf_tool_io__find_proj_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64ID = 0;

  if ((NULL == pcUid) || ('\0' == pcUid[0]))
  {
    return 0;
  }
  if (DM_OK != dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstStmt))
  {
    return 0;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i64ID = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  return i64ID;
}

static int64 bf_tool_io__resolve_proj_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                         dm_in const char *pcRef)
{
  int64 i64ID = 0;
  char acSynth[256];

  if ((NULL == pcRef) || ('\0' == pcRef[0]))
  {
    return 0;
  }
  i64ID = bf_chat_legacy_map_get_db(pstDb, pcTag, "proj", pcRef);
  if (i64ID > 0)
  {
    return i64ID;
  }
  i64ID = bf_tool_io__find_proj_uid_db(pstDb, pcRef);
  if (i64ID > 0)
  {
    return i64ID;
  }
  (void)snprintf(acSynth, sizeof(acSynth), "leg_%s_%s", pcTag, pcRef);
  return bf_tool_io__find_proj_uid_db(pstDb, acSynth);
}

static int64 bf_tool_io__resolve_bot_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                        dm_in const char *pcRef)
{
  int64 i64ID = 0;

  if ((NULL == pcRef) || ('\0' == pcRef[0]))
  {
    return 0;
  }
  i64ID = bf_chat_legacy_map_get_db(pstDb, pcTag, "bot", pcRef);
  if (i64ID > 0)
  {
    return i64ID;
  }
  return bf_chat_bot_find_id_by_uid_db(pstDb, pcRef);
}

static int64 bf_tool_io__resolve_conv_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                         dm_in const char *pcRef)
{
  int64 i64ID = 0;

  if ((NULL == pcRef) || ('\0' == pcRef[0]))
  {
    return 0;
  }
  i64ID = bf_chat_legacy_map_get_db(pstDb, pcTag, "conv", pcRef);
  if (i64ID > 0)
  {
    return i64ID;
  }
  return bf_chat_conv_find_id_by_uid_db(pstDb, pcRef);
}

static const char *bf_tool_io__pick_base(dm_in const dm_json_val_t *pstRoot,
                                         dm_in const char *pcArrKey, dm_in const char *pcProbeField)
{
  char acPtr[96];

  (void)snprintf(acPtr, sizeof(acPtr), "/extra/%s/0/%s", pcArrKey, pcProbeField);
  if (NULL != dm_json_str(pstRoot, acPtr, NULL))
  {
    return "/extra";
  }
  (void)snprintf(acPtr, sizeof(acPtr), "/%s/0/%s", pcArrKey, pcProbeField);
  if (NULL != dm_json_str(pstRoot, acPtr, NULL))
  {
    return "";
  }
  return NULL;
}

/* ======================== 导出实现 ======================== */

static int bf_tool_io__exp_policy_db(dm_in dm_db_st *pstDb, dm_io bf_tool_io_sb_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  int32 i32Days = BF_ATTACH_RETENTION_DEFAULT;
  char acBuf[96];

  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT retention_days FROM tool_attach_policy WHERE id=1;", &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i32Days = (int32)dm_db_col_int(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  (void)snprintf(acBuf, sizeof(acBuf), "\"attach_policy\":{\"retention_days\":%d}", (int)i32Days);
  return bf_tool_io__sb_app(pstSb, acBuf);
}

static int bf_tool_io__exp_dirs_db(dm_in dm_db_st *pstDb, dm_in const char *pcArch,
                                   dm_io bf_tool_io_sb_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[384];
  uint32 u32Cnt = 0u;
  int iRc = bf_tool_io__sb_app(pstSb, ",\"attach_dirs\":[");

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(acSql, sizeof(acSql),
                 "SELECT d.dir_path, COALESCE(p.proj_uid, ''), d.updated_ms "
                 "FROM tool_attach_dir d "
                 "LEFT JOIN chat_proj p ON p.id = d.proj_id%s ORDER BY d.dir_path ASC;",
                 pcArch);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    char acNum[64];
    if (u32Cnt > 0u)
      iRc = bf_tool_io__sb_app(pstSb, ",");
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_app(pstSb, "{\"dir_path\":");
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_jstr(pstSb, dm_db_col_text(pstStmt, 0));
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_app(pstSb, ",\"proj_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_jstr(pstSb, dm_db_col_text(pstStmt, 1));
    (void)snprintf(acNum, sizeof(acNum), ",\"updated_ms\":%lld}",
                   (long long)dm_db_col_int64(pstStmt, 2));
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_app(pstSb, acNum);
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
    iRc = bf_tool_io__sb_app(pstSb, "]");
  return iRc;
}

static int bf_tool_io__exp_attachs_db(dm_in dm_db_st *pstDb, dm_in const char *pcArch,
                                      dm_io bf_tool_io_sb_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[512];
  uint32 u32Cnt = 0u;
  int iRc = bf_tool_io__sb_app(pstSb, ",\"attachments\":[");

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(acSql, sizeof(acSql),
                 "SELECT COALESCE(p.proj_uid, ''), COALESCE(b.bot_uid, ''), "
                 "COALESCE(c.conv_uid, ''), a.file_path, a.sha256, a.mime_type, "
                 "a.size_bytes, a.storage_mode, a.created_ms "
                 "FROM tool_attach_idx a "
                 "LEFT JOIN chat_proj p ON p.id = a.proj_id "
                 "LEFT JOIN chat_bot b ON b.id = a.bot_id "
                 "LEFT JOIN chat_conv c ON c.id = a.conv_id%s ORDER BY a.id ASC;",
                 pcArch);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    char acNum[128];
    if (u32Cnt > 0u)
      iRc = bf_tool_io__sb_app(pstSb, ",");
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_app(pstSb, "{\"proj_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_jstr(pstSb, dm_db_col_text(pstStmt, 0));
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_app(pstSb, ",\"bot_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_jstr(pstSb, dm_db_col_text(pstStmt, 1));
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_app(pstSb, ",\"conv_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_jstr(pstSb, dm_db_col_text(pstStmt, 2));
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_app(pstSb, ",\"file_path\":");
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_jstr(pstSb, dm_db_col_text(pstStmt, 3));
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_app(pstSb, ",\"sha256\":");
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_jstr(pstSb, dm_db_col_text(pstStmt, 4));
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_app(pstSb, ",\"mime_type\":");
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_jstr(pstSb, dm_db_col_text(pstStmt, 5));
    (void)snprintf(acNum, sizeof(acNum), ",\"size_bytes\":%lld,\"storage_mode\":",
                   (long long)dm_db_col_int64(pstStmt, 6));
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_app(pstSb, acNum);
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_jstr(pstSb, dm_db_col_text(pstStmt, 7));
    (void)snprintf(acNum, sizeof(acNum), ",\"created_ms\":%lld}",
                   (long long)dm_db_col_int64(pstStmt, 8));
    if (DM_OK == iRc)
      iRc = bf_tool_io__sb_app(pstSb, acNum);
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
    iRc = bf_tool_io__sb_app(pstSb, "]");
  return iRc;
}

int bf_tool_export_extra_db(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                            dm_out char **ppcJsonFragOut)
{
  bf_tool_io_sb_st stSb;
  const char *pcArch = (DM_TRUE == bIncludeArchived) ? "" : " WHERE COALESCE(p.archived, 0) = 0 ";
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == ppcJsonFragOut))
  {
    return DM_INVALID;
  }
  *ppcJsonFragOut = NULL;
  memset(&stSb, 0, sizeof(stSb));

  if (DM_FALSE == bf_tool_io__has_table_db(pstDb, "tool_attach_idx"))
  {
    iRc = bf_tool_io__sb_app(&stSb, "\"attach_policy\":{\"retention_days\":30},"
                                    "\"attach_dirs\":[],\"attachments\":[]");
    if (DM_OK == iRc)
    {
      *ppcJsonFragOut = stSb.pcBuf;
    }
    else
    {
      bf_tool_io__sb_free(&stSb);
    }
    return iRc;
  }

  iRc = bf_tool_io__exp_policy_db(pstDb, &stSb);
  if (DM_OK == iRc)
    iRc = bf_tool_io__exp_dirs_db(pstDb, pcArch, &stSb);
  if (DM_OK == iRc)
    iRc = bf_tool_io__exp_attachs_db(pstDb, pcArch, &stSb);

  if (DM_OK != iRc)
  {
    bf_tool_io__sb_free(&stSb);
    return iRc;
  }
  *ppcJsonFragOut = stSb.pcBuf;
  return DM_OK;
}

/* ======================== 导入实现 ======================== */

static int bf_tool_io__imp_policy_db(dm_in dm_db_st *pstDb, dm_in const dm_json_val_t *pstRoot,
                                     dm_in int64 i64Now)
{
  int64 i64Days = dm_json_int(pstRoot, "/extra/attach_policy/retention_days", -1);
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (i64Days < 0)
  {
    i64Days = dm_json_int(pstRoot, "/attach_policy/retention_days", -1);
  }
  if ((i64Days < (int64)BF_ATTACH_RETENTION_MIN) || (i64Days > (int64)BF_ATTACH_RETENTION_MAX))
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE tool_attach_policy SET retention_days=?1, updated_ms=?2 WHERE id=1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int(pstStmt, 1, (int)i64Days);
  (void)dm_db_bind_int64(pstStmt, 2, i64Now);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if ((DM_OK == iRc) && (DM_TRUE == g_stBizTool.bInited))
  {
    dm_mutex_lock(&g_stBizTool.stLock);
    g_stBizTool.i32RetentionDays = (int32)i64Days;
    g_stBizTool.i64PolicyUpdatedMs = i64Now;
    dm_mutex_unlock(&g_stBizTool.stLock);
  }
  return iRc;
}

static int bf_tool_io__imp_dirs_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                   dm_in const dm_json_val_t *pstRoot, dm_in int64 i64Now,
                                   dm_io bf_tool_import_counts_st *pstCnt)
{
  const char *pcBase = bf_tool_io__pick_base(pstRoot, "attach_dirs", "dir_path");
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (NULL == pcBase)
    return DM_OK;
  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_TOOL_IO_MAX_ITEMS); u32I++)
  {
    char acPtr[96];
    const char *pcDir = NULL;
    int64 i64ProjID = 0;
    int64 i64Upd = 0;
    dm_stmt_st *pstStmt = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "%s/attach_dirs/%u/dir_path", pcBase, (unsigned)u32I);
    pcDir = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcDir)
      break;
    if ('\0' == pcDir[0])
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/attach_dirs/%u/proj_uid", pcBase, (unsigned)u32I);
    i64ProjID = bf_tool_io__resolve_proj_db(pstDb, pcTag, dm_json_str(pstRoot, acPtr, ""));
    if (i64ProjID <= 0)
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/attach_dirs/%u/updated_ms", pcBase, (unsigned)u32I);
    i64Upd = dm_json_int(pstRoot, acPtr, i64Now);
    if (i64Upd <= 0)
      i64Upd = i64Now;

    iRc = dm_db_prep(pstDb,
                     "INSERT OR IGNORE INTO tool_attach_dir(dir_path, proj_id, updated_ms) "
                     "VALUES(?1, ?2, ?3);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcDir, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
      (void)dm_db_bind_int64(pstStmt, 3, i64Upd);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if (DM_OK == iRc)
      {
        if (dm_db_changes(pstDb) > 0)
        {
          pstCnt->u32AttachDirs++;
        }
        else
        {
          pstCnt->u32SkippedDups++;
        }
      }
    }
  }
  return iRc;
}

static bool_t bf_tool_io__attach_exists_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                           dm_in const char *pcPath, dm_in const char *pcSha)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bFound = DM_FALSE;

  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT id FROM tool_attach_idx "
                          "WHERE proj_id=?1 AND file_path=?2 AND sha256=?3 LIMIT 1;",
                          &pstStmt))
  {
    return DM_FALSE;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  (void)dm_db_bind_text(pstStmt, 2, pcPath, -1);
  (void)dm_db_bind_text(pstStmt, 3, pcSha, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    bFound = DM_TRUE;
  }
  dm_db_finalize(pstStmt);
  return bFound;
}

static int bf_tool_io__imp_attachs_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                      dm_in const dm_json_val_t *pstRoot, dm_in int64 i64Now,
                                      dm_io bf_tool_import_counts_st *pstCnt)
{
  const char *pcBase = bf_tool_io__pick_base(pstRoot, "attachments", "file_path");
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (NULL == pcBase)
    return DM_OK;
  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_TOOL_IO_MAX_ITEMS); u32I++)
  {
    char acPtr[96];
    const char *pcPath = NULL;
    const char *pcSha = NULL;
    int64 i64ProjID = 0;
    int64 i64BotID = 0;
    int64 i64ConvID = 0;
    int64 i64Cre = 0;
    dm_stmt_st *pstStmt = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "%s/attachments/%u/file_path", pcBase, (unsigned)u32I);
    pcPath = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcPath)
      break;
    if ('\0' == pcPath[0])
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/attachments/%u/proj_uid", pcBase, (unsigned)u32I);
    i64ProjID = bf_tool_io__resolve_proj_db(pstDb, pcTag, dm_json_str(pstRoot, acPtr, ""));
    if (i64ProjID <= 0)
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/attachments/%u/sha256", pcBase, (unsigned)u32I);
    pcSha = dm_json_str(pstRoot, acPtr, "");
    if (DM_TRUE == bf_tool_io__attach_exists_db(pstDb, i64ProjID, pcPath, pcSha))
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/attachments/%u/bot_uid", pcBase, (unsigned)u32I);
    i64BotID = bf_tool_io__resolve_bot_db(pstDb, pcTag, dm_json_str(pstRoot, acPtr, ""));
    (void)snprintf(acPtr, sizeof(acPtr), "%s/attachments/%u/conv_uid", pcBase, (unsigned)u32I);
    i64ConvID = bf_tool_io__resolve_conv_db(pstDb, pcTag, dm_json_str(pstRoot, acPtr, ""));
    (void)snprintf(acPtr, sizeof(acPtr), "%s/attachments/%u/created_ms", pcBase, (unsigned)u32I);
    i64Cre = dm_json_int(pstRoot, acPtr, i64Now);
    if (i64Cre <= 0)
      i64Cre = i64Now;

    iRc = dm_db_prep(pstDb,
                     "INSERT INTO tool_attach_idx(proj_id, bot_id, conv_id, file_path, sha256, "
                     "mime_type, size_bytes, storage_mode, created_ms) "
                     "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
      (void)dm_db_bind_int64(pstStmt, 2, i64BotID);
      (void)dm_db_bind_int64(pstStmt, 3, i64ConvID);
      (void)dm_db_bind_text(pstStmt, 4, pcPath, -1);
      (void)dm_db_bind_text(pstStmt, 5, pcSha, -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/attachments/%u/mime_type", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 6, dm_json_str(pstRoot, acPtr, "application/octet-stream"),
                            -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/attachments/%u/size_bytes", pcBase, (unsigned)u32I);
      (void)dm_db_bind_int64(pstStmt, 7, dm_json_int(pstRoot, acPtr, 0));
      (void)snprintf(acPtr, sizeof(acPtr), "%s/attachments/%u/storage_mode", pcBase,
                     (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 8, dm_json_str(pstRoot, acPtr, "ref"), -1);
      (void)dm_db_bind_int64(pstStmt, 9, i64Cre);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if (DM_OK == iRc)
        pstCnt->u32Attachments++;
    }
  }
  return iRc;
}

int bf_tool_import_extra_db(dm_in dm_db_st *pstDb, dm_in const char *pcSourceTag,
                            dm_in const char *pcPayloadJson, dm_in size_t uPayloadLen,
                            dm_out bf_tool_import_counts_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  bf_tool_import_counts_st stCnt;
  int64 i64Now = bf_now_utc_ms();
  int iJsonErr = DM_OK;
  int iRc = DM_OK;

  memset(&stCnt, 0, sizeof(stCnt));
  if (NULL != pstOut)
  {
    memset(pstOut, 0, sizeof(*pstOut));
  }
  if ((NULL == pstDb) || (NULL == pcSourceTag) || ('\0' == pcSourceTag[0]) ||
      (NULL == pcPayloadJson) || (0u == uPayloadLen))
  {
    return DM_INVALID;
  }
  if (DM_FALSE == bf_tool_io__has_table_db(pstDb, "tool_attach_idx"))
  {
    return DM_OK;
  }

  pstDoc = dm_json_read(pcPayloadJson, uPayloadLen, BF_IMPORT_FILE_MAX_BYTES, &iJsonErr);
  if (NULL == pstDoc)
  {
    return (DM_OVERFLOW == iJsonErr) ? DM_OVERFLOW : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  iRc = bf_tool_io__imp_policy_db(pstDb, pstRoot, i64Now);
  if (DM_OK == iRc)
  {
    iRc = bf_tool_io__imp_dirs_db(pstDb, pcSourceTag, pstRoot, i64Now, &stCnt);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_tool_io__imp_attachs_db(pstDb, pcSourceTag, pstRoot, i64Now, &stCnt);
  }

  dm_json_doc_free(pstDoc);
  if ((DM_OK == iRc) && (NULL != pstOut))
  {
    *pstOut = stCnt;
  }
  return iRc;
}
