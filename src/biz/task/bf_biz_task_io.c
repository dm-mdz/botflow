/**
 ******************************************************************************
 * @file    bf_biz_task_io.c
 * @brief   B3 任务、并行批次、决策、定时日程与暂停态的全库导出与幂等导入实现。
 *          严格遵循 BF-ARCH-02（仅写 task_* 独占 5 表，不写 chat_legacy_map）
 *          与 BF-ARCH-05（DB 函数名含 _db）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.task.io"

#include "bf_biz_task_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"

#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_TASK_IO_MAX_ITEMS 4096u

typedef struct bf_tio_sb
{
  char *pcBuf;
  size_t uLen;
  size_t uCap;
} bf_tio_sb_st;

static void bf_tio__sb_free(dm_io bf_tio_sb_st *pstSb)
{
  if (NULL != pstSb->pcBuf)
  {
    dm_free_tag(pstSb->pcBuf);
    pstSb->pcBuf = NULL;
  }
  pstSb->uLen = 0u;
  pstSb->uCap = 0u;
}

static int bf_tio__sb_grow(dm_io bf_tio_sb_st *pstSb, dm_in size_t uAdd)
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

static int bf_tio__sb_app(dm_io bf_tio_sb_st *pstSb, dm_in const char *pcStr)
{
  size_t uLen = 0u;
  int iRc = DM_OK;

  if (NULL == pcStr)
  {
    return DM_OK;
  }
  uLen = strlen(pcStr);
  iRc = bf_tio__sb_grow(pstSb, uLen);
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

static int bf_tio__sb_jstr(dm_io bf_tio_sb_st *pstSb, dm_in const char *pcStr)
{
  const unsigned char *pu8P = (const unsigned char *)((NULL != pcStr) ? pcStr : "");
  size_t uLen = strlen((const char *)pu8P);
  size_t uPos = 0u;
  int iRc = bf_tio__sb_app(pstSb, "\"");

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
        iRc = bf_tio__sb_app(pstSb, acEsc);
        uPos += uSeq;
      }
      else
      {
        iRc = bf_tio__sb_app(pstSb, "\xEF\xBF\xBD");
        uPos += 1u;
      }
      continue;
    }
    uPos++;
    if ('"' == u8C)
    {
      iRc = bf_tio__sb_app(pstSb, "\\\"");
    }
    else if ('\\' == u8C)
    {
      iRc = bf_tio__sb_app(pstSb, "\\\\");
    }
    else if ('\b' == u8C)
    {
      iRc = bf_tio__sb_app(pstSb, "\\b");
    }
    else if ('\f' == u8C)
    {
      iRc = bf_tio__sb_app(pstSb, "\\f");
    }
    else if ('\n' == u8C)
    {
      iRc = bf_tio__sb_app(pstSb, "\\n");
    }
    else if ('\r' == u8C)
    {
      iRc = bf_tio__sb_app(pstSb, "\\r");
    }
    else if ('\t' == u8C)
    {
      iRc = bf_tio__sb_app(pstSb, "\\t");
    }
    else if (u8C < 0x20u)
    {
      (void)snprintf(acEsc, sizeof(acEsc), "\\u%04x", (unsigned)u8C);
      iRc = bf_tio__sb_app(pstSb, acEsc);
    }
    else
    {
      acEsc[0] = (char)u8C;
      acEsc[1] = '\0';
      iRc = bf_tio__sb_app(pstSb, acEsc);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_tio__sb_app(pstSb, "\"");
  }
  return iRc;
}

static bool_t bf_tio__has_table_db(dm_in dm_db_st *pstDb, dm_in const char *pcName)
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

static int64 bf_tio__find_id_by_text_db(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                        dm_in const char *pcKey)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64ID = 0;

  if ((NULL == pcKey) || ('\0' == pcKey[0]))
  {
    return 0;
  }
  if (DM_OK != dm_db_prep(pstDb, pcSql, &pstStmt))
  {
    return 0;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcKey, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i64ID = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  return i64ID;
}

static int64 bf_tio__resolve_proj_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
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
  i64ID = bf_tio__find_id_by_text_db(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", pcRef);
  if (i64ID > 0)
  {
    return i64ID;
  }
  (void)snprintf(acSynth, sizeof(acSynth), "leg_%s_%s", pcTag, pcRef);
  return bf_tio__find_id_by_text_db(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", acSynth);
}

static int64 bf_tio__resolve_bot_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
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

static int64 bf_tio__resolve_conv_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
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

static const char *bf_tio__pick_base(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcArrKey,
                                     dm_in const char *pcProbeField)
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

/* ======================== 导出分节实现 ======================== */

static int bf_tio__exp_batches_db(dm_in dm_db_st *pstDb, dm_in const char *pcArch,
                                  dm_io bf_tio_sb_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[512];
  uint32 u32Cnt = 0u;
  int iRc = bf_tio__sb_app(pstSb, "\"task_batches\":[");

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(acSql, sizeof(acSql),
                 "SELECT b.batch_uid, COALESCE(p.proj_uid, ''), b.title, b.mode, "
                 "b.quorum_cnt, b.total_cnt, b.done_cnt, COALESCE(w.bot_uid, ''), "
                 "b.timeout_ms, b.status, b.created_ms, b.updated_ms "
                 "FROM task_batch b "
                 "LEFT JOIN chat_proj p ON p.id = b.proj_id "
                 "LEFT JOIN chat_bot w ON w.id = b.wakeup_bot_id%s ORDER BY b.id ASC;",
                 pcArch);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    char acNum[160];
    if (u32Cnt > 0u)
      iRc = bf_tio__sb_app(pstSb, ",");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, "{\"batch_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 0));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"proj_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 1));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"title\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 2));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"mode\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 3));
    (void)snprintf(acNum, sizeof(acNum),
                   ",\"quorum_cnt\":%d,\"total_cnt\":%d,\"done_cnt\":%d,\"wakeup_bot_uid\":",
                   dm_db_col_int(pstStmt, 4), dm_db_col_int(pstStmt, 5), dm_db_col_int(pstStmt, 6));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, acNum);
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 7));
    (void)snprintf(acNum, sizeof(acNum),
                   ",\"timeout_ms\":%lld,\"status\":", (long long)dm_db_col_int64(pstStmt, 8));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, acNum);
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 9));
    (void)snprintf(acNum, sizeof(acNum), ",\"created_ms\":%lld,\"updated_ms\":%lld}",
                   (long long)dm_db_col_int64(pstStmt, 10),
                   (long long)dm_db_col_int64(pstStmt, 11));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, acNum);
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
    iRc = bf_tio__sb_app(pstSb, "]");
  return iRc;
}

static int bf_tio__exp_tasks_db(dm_in dm_db_st *pstDb, dm_in const char *pcArch,
                                dm_io bf_tio_sb_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[640];
  uint32 u32Cnt = 0u;
  int iRc = bf_tio__sb_app(pstSb, ",\"tasks\":[");

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(acSql, sizeof(acSql),
                 "SELECT t.task_uid, COALESCE(p.proj_uid, ''), COALESCE(b.batch_uid, ''), "
                 "COALESCE(u.task_uid, ''), COALESCE(a.bot_uid, ''), t.stage, t.title, "
                 "t.description, t.accept_criteria, t.status, t.progress_pct, t.submit_note, "
                 "t.reject_reason, t.reject_count, t.created_ms, t.updated_ms "
                 "FROM task_item t "
                 "LEFT JOIN chat_proj p ON p.id = t.proj_id "
                 "LEFT JOIN task_batch b ON b.id = t.batch_id "
                 "LEFT JOIN task_item u ON u.id = t.upstream_id "
                 "LEFT JOIN chat_bot a ON a.id = t.assignee_bot_id%s ORDER BY t.id ASC;",
                 pcArch);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    char acNum[160];
    if (u32Cnt > 0u)
      iRc = bf_tio__sb_app(pstSb, ",");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, "{\"task_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 0));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"proj_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 1));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"batch_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 2));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"upstream_task_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 3));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"assignee_bot_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 4));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"stage\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 5));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"title\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 6));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"description\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 7));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"accept_criteria\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 8));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"status\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 9));
    (void)snprintf(acNum, sizeof(acNum),
                   ",\"progress_pct\":%d,\"submit_note\":", dm_db_col_int(pstStmt, 10));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, acNum);
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 11));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"reject_reason\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 12));
    (void)snprintf(acNum, sizeof(acNum),
                   ",\"reject_count\":%d,\"created_ms\":%lld,\"updated_ms\":%lld}",
                   dm_db_col_int(pstStmt, 13), (long long)dm_db_col_int64(pstStmt, 14),
                   (long long)dm_db_col_int64(pstStmt, 15));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, acNum);
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
    iRc = bf_tio__sb_app(pstSb, "]");
  return iRc;
}

static int bf_tio__exp_decisions_db(dm_in dm_db_st *pstDb, dm_in const char *pcArch,
                                    dm_io bf_tio_sb_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[640];
  uint32 u32Cnt = 0u;
  int iRc = bf_tio__sb_app(pstSb, ",\"task_decisions\":[");

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(acSql, sizeof(acSql),
                 "SELECT d.decision_uid, COALESCE(p.proj_uid, ''), COALESCE(c.conv_uid, ''), "
                 "COALESCE(b.bot_uid, ''), d.title, d.context_text, d.options_json, d.required, "
                 "d.status, d.answer_opt, d.answer_note, d.expire_ms, d.created_ms, d.updated_ms "
                 "FROM task_decision d "
                 "LEFT JOIN chat_proj p ON p.id = d.proj_id "
                 "LEFT JOIN chat_conv c ON c.id = d.conv_id "
                 "LEFT JOIN chat_bot b ON b.id = d.bot_id%s ORDER BY d.id ASC;",
                 pcArch);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    char acNum[160];
    if (u32Cnt > 0u)
      iRc = bf_tio__sb_app(pstSb, ",");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, "{\"decision_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 0));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"proj_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 1));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"conv_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 2));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"bot_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 3));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"title\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 4));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"context_text\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 5));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"options_json\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 6));
    (void)snprintf(acNum, sizeof(acNum), ",\"required\":%d,\"status\":", dm_db_col_int(pstStmt, 7));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, acNum);
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 8));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"answer_opt\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 9));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"answer_note\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 10));
    (void)snprintf(acNum, sizeof(acNum),
                   ",\"expire_ms\":%lld,\"created_ms\":%lld,\"updated_ms\":%lld}",
                   (long long)dm_db_col_int64(pstStmt, 11), (long long)dm_db_col_int64(pstStmt, 12),
                   (long long)dm_db_col_int64(pstStmt, 13));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, acNum);
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
    iRc = bf_tio__sb_app(pstSb, "]");
  return iRc;
}

static int bf_tio__exp_schedules_db(dm_in dm_db_st *pstDb, dm_in const char *pcArch,
                                    dm_io bf_tio_sb_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[512];
  uint32 u32Cnt = 0u;
  int iRc = bf_tio__sb_app(pstSb, ",\"schedules\":[");

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(acSql, sizeof(acSql),
                 "SELECT s.sched_uid, COALESCE(p.proj_uid, ''), COALESCE(b.bot_uid, ''), "
                 "s.expr, s.prompt, s.enabled, s.last_run_ms, s.next_run_ms, "
                 "s.created_ms, s.updated_ms "
                 "FROM task_schedule s "
                 "LEFT JOIN chat_proj p ON p.id = s.proj_id "
                 "LEFT JOIN chat_bot b ON b.id = s.bot_id%s ORDER BY s.id ASC;",
                 pcArch);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    char acNum[192];
    if (u32Cnt > 0u)
      iRc = bf_tio__sb_app(pstSb, ",");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, "{\"sched_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 0));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"proj_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 1));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"bot_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 2));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"expr\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 3));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"prompt\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 4));
    (void)snprintf(acNum, sizeof(acNum),
                   ",\"enabled\":%d,\"last_run_ms\":%lld,\"next_run_ms\":%lld,"
                   "\"created_ms\":%lld,\"updated_ms\":%lld}",
                   dm_db_col_int(pstStmt, 5), (long long)dm_db_col_int64(pstStmt, 6),
                   (long long)dm_db_col_int64(pstStmt, 7), (long long)dm_db_col_int64(pstStmt, 8),
                   (long long)dm_db_col_int64(pstStmt, 9));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, acNum);
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
    iRc = bf_tio__sb_app(pstSb, "]");
  return iRc;
}

static void bf_tio__resolve_pause_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcType,
                                         dm_in const char *pcScopeID, dm_in const char *pcProjUid,
                                         dm_out char *pcUidOut, dm_in size_t uCap)
{
  int64 i64Num = 0;
  dm_stmt_st *pstS = NULL;

  pcUidOut[0] = '\0';
  if ((NULL == pcType) || (NULL == pcScopeID))
  {
    return;
  }
  i64Num = (int64)strtoll(pcScopeID, NULL, 10);
  if (0 == strcmp(pcType, "proj"))
  {
    task__copy_str(pcUidOut, uCap, (NULL != pcProjUid) ? pcProjUid : pcScopeID);
  }
  else if ((0 == strcmp(pcType, "bot")) && (i64Num > 0))
  {
    if (DM_OK != bf_chat_bot_get_uid_db(pstDb, i64Num, pcUidOut, uCap))
    {
      task__copy_str(pcUidOut, uCap, pcScopeID);
    }
  }
  else if ((0 == strcmp(pcType, "task")) && (i64Num > 0))
  {
    if (DM_OK == dm_db_prep(pstDb, "SELECT task_uid FROM task_item WHERE id=?1;", &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64Num);
      if (DM_DB_ROW == dm_db_step(pstS))
      {
        task__copy_str(pcUidOut, uCap, dm_db_col_text(pstS, 0));
      }
      dm_db_finalize(pstS);
    }
    if ('\0' == pcUidOut[0])
    {
      task__copy_str(pcUidOut, uCap, pcScopeID);
    }
  }
  else
  {
    task__copy_str(pcUidOut, uCap, pcScopeID);
  }
}

static int bf_tio__exp_pauses_db(dm_in dm_db_st *pstDb, dm_in const char *pcArch,
                                 dm_io bf_tio_sb_st *pstSb)
{
  dm_stmt_st *pstStmt = NULL;
  char acSql[384];
  uint32 u32Cnt = 0u;
  int iRc = bf_tio__sb_app(pstSb, ",\"task_pauses\":[");

  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(acSql, sizeof(acSql),
                 "SELECT tp.scope_type, tp.scope_id, COALESCE(p.proj_uid, ''), tp.reason, "
                 "tp.paused_ms FROM task_pause tp "
                 "LEFT JOIN chat_proj p ON p.id = tp.proj_id%s "
                 "ORDER BY tp.scope_type ASC, tp.scope_id ASC;",
                 pcArch);
  iRc = dm_db_prep(pstDb, acSql, &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((DM_OK == iRc) && (DM_DB_ROW == dm_db_step(pstStmt)))
  {
    char acScopeUid[128];
    char acNum[64];
    const char *pcType = dm_db_col_text(pstStmt, 0);
    const char *pcSid = dm_db_col_text(pstStmt, 1);
    const char *pcPuid = dm_db_col_text(pstStmt, 2);

    bf_tio__resolve_pause_uid_db(pstDb, pcType, pcSid, pcPuid, acScopeUid, sizeof(acScopeUid));
    if (u32Cnt > 0u)
      iRc = bf_tio__sb_app(pstSb, ",");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, "{\"scope_type\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, pcType);
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"scope_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, acScopeUid);
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"proj_uid\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, pcPuid);
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, ",\"reason\":");
    if (DM_OK == iRc)
      iRc = bf_tio__sb_jstr(pstSb, dm_db_col_text(pstStmt, 3));
    (void)snprintf(acNum, sizeof(acNum), ",\"paused_ms\":%lld}",
                   (long long)dm_db_col_int64(pstStmt, 4));
    if (DM_OK == iRc)
      iRc = bf_tio__sb_app(pstSb, acNum);
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
    iRc = bf_tio__sb_app(pstSb, "]");
  return iRc;
}

int bf_task_export_extra_db(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                            dm_out char **ppcJsonFragOut)
{
  bf_tio_sb_st stSb;
  const char *pcArch = (DM_TRUE == bIncludeArchived) ? "" : " WHERE COALESCE(p.archived, 0) = 0 ";
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == ppcJsonFragOut))
  {
    return DM_INVALID;
  }
  *ppcJsonFragOut = NULL;
  memset(&stSb, 0, sizeof(stSb));

  if (DM_FALSE == bf_tio__has_table_db(pstDb, "task_item"))
  {
    iRc = bf_tio__sb_app(&stSb, "\"task_batches\":[],\"tasks\":[],\"task_decisions\":[],"
                                "\"schedules\":[],\"task_pauses\":[]");
    if (DM_OK == iRc)
    {
      *ppcJsonFragOut = stSb.pcBuf;
    }
    else
    {
      bf_tio__sb_free(&stSb);
    }
    return iRc;
  }

  iRc = bf_tio__exp_batches_db(pstDb, pcArch, &stSb);
  if (DM_OK == iRc)
    iRc = bf_tio__exp_tasks_db(pstDb, pcArch, &stSb);
  if (DM_OK == iRc)
    iRc = bf_tio__exp_decisions_db(pstDb, pcArch, &stSb);
  if (DM_OK == iRc)
    iRc = bf_tio__exp_schedules_db(pstDb, pcArch, &stSb);
  if (DM_OK == iRc)
    iRc = bf_tio__exp_pauses_db(pstDb, pcArch, &stSb);

  if (DM_OK != iRc)
  {
    bf_tio__sb_free(&stSb);
    return iRc;
  }
  *ppcJsonFragOut = stSb.pcBuf;
  return DM_OK;
}

/* ======================== 导入分节实现 ======================== */

static int bf_tio__imp_batches_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                  dm_in const dm_json_val_t *pstRoot, dm_in int64 i64Now,
                                  dm_io bf_task_import_counts_st *pstCnt)
{
  const char *pcBase = bf_tio__pick_base(pstRoot, "task_batches", "batch_uid");
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (NULL == pcBase)
  {
    return DM_OK;
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_TASK_IO_MAX_ITEMS); u32I++)
  {
    char acPtr[96];
    const char *pcUid = NULL;
    const char *pcProj = NULL;
    const char *pcTitle = NULL;
    const char *pcWake = NULL;
    int64 i64ProjID = 0;
    int64 i64WakeID = 0;
    int64 i64Cre = 0;
    int64 i64Upd = 0;
    dm_stmt_st *pstStmt = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_batches/%u/batch_uid", pcBase, (unsigned)u32I);
    pcUid = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcUid)
      break;
    if ('\0' == pcUid[0])
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    if (bf_tio__find_id_by_text_db(pstDb, "SELECT id FROM task_batch WHERE batch_uid=?1;", pcUid) >
        0)
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_batches/%u/proj_uid", pcBase, (unsigned)u32I);
    pcProj = dm_json_str(pstRoot, acPtr, "");
    i64ProjID = bf_tio__resolve_proj_db(pstDb, pcTag, pcProj);
    if (i64ProjID <= 0)
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_batches/%u/title", pcBase, (unsigned)u32I);
    pcTitle = dm_json_str(pstRoot, acPtr, "");
    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_batches/%u/wakeup_bot_uid", pcBase,
                   (unsigned)u32I);
    pcWake = dm_json_str(pstRoot, acPtr, "");
    i64WakeID = bf_tio__resolve_bot_db(pstDb, pcTag, pcWake);
    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_batches/%u/created_ms", pcBase, (unsigned)u32I);
    i64Cre = dm_json_int(pstRoot, acPtr, i64Now);
    if (i64Cre <= 0)
      i64Cre = i64Now;
    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_batches/%u/updated_ms", pcBase, (unsigned)u32I);
    i64Upd = dm_json_int(pstRoot, acPtr, i64Cre);
    if (i64Upd <= 0)
      i64Upd = i64Cre;

    iRc = dm_db_prep(pstDb,
                     "INSERT INTO task_batch(batch_uid, proj_id, title, mode, quorum_cnt, "
                     "total_cnt, done_cnt, wakeup_bot_id, timeout_ms, status, created_ms, "
                     "updated_ms) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
      (void)dm_db_bind_text(pstStmt, 3, pcTitle, -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_batches/%u/mode", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 4, dm_json_str(pstRoot, acPtr, "ALL"), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_batches/%u/quorum_cnt", pcBase, (unsigned)u32I);
      (void)dm_db_bind_int(pstStmt, 5, (int)dm_json_int(pstRoot, acPtr, 0));
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_batches/%u/total_cnt", pcBase, (unsigned)u32I);
      (void)dm_db_bind_int(pstStmt, 6, (int)dm_json_int(pstRoot, acPtr, 0));
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_batches/%u/done_cnt", pcBase, (unsigned)u32I);
      (void)dm_db_bind_int(pstStmt, 7, (int)dm_json_int(pstRoot, acPtr, 0));
      (void)dm_db_bind_int64(pstStmt, 8, i64WakeID);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_batches/%u/timeout_ms", pcBase, (unsigned)u32I);
      (void)dm_db_bind_int64(pstStmt, 9, dm_json_int(pstRoot, acPtr, 0));
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_batches/%u/status", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 10, dm_json_str(pstRoot, acPtr, "OPEN"), -1);
      (void)dm_db_bind_int64(pstStmt, 11, i64Cre);
      (void)dm_db_bind_int64(pstStmt, 12, i64Upd);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if (DM_OK == iRc)
        pstCnt->u32TaskBatches++;
    }
  }
  return iRc;
}

static int bf_tio__imp_tasks_pass1_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                      dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                                      dm_in int64 i64Now, dm_io bf_task_import_counts_st *pstCnt)
{
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_TASK_IO_MAX_ITEMS); u32I++)
  {
    char acPtr[96];
    const char *pcUid = NULL;
    int64 i64ProjID = 0;
    int64 i64BatchID = 0;
    int64 i64BotID = 0;
    int64 i64Cre = 0;
    int64 i64Upd = 0;
    dm_stmt_st *pstStmt = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/task_uid", pcBase, (unsigned)u32I);
    pcUid = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcUid)
      break;
    if ('\0' == pcUid[0])
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    if (bf_tio__find_id_by_text_db(pstDb, "SELECT id FROM task_item WHERE task_uid=?1;", pcUid) > 0)
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/proj_uid", pcBase, (unsigned)u32I);
    i64ProjID = bf_tio__resolve_proj_db(pstDb, pcTag, dm_json_str(pstRoot, acPtr, ""));
    if (i64ProjID <= 0)
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/batch_uid", pcBase, (unsigned)u32I);
    i64BatchID = bf_tio__find_id_by_text_db(pstDb, "SELECT id FROM task_batch WHERE batch_uid=?1;",
                                            dm_json_str(pstRoot, acPtr, ""));
    (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/assignee_bot_uid", pcBase, (unsigned)u32I);
    i64BotID = bf_tio__resolve_bot_db(pstDb, pcTag, dm_json_str(pstRoot, acPtr, ""));
    (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/created_ms", pcBase, (unsigned)u32I);
    i64Cre = dm_json_int(pstRoot, acPtr, i64Now);
    if (i64Cre <= 0)
      i64Cre = i64Now;
    (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/updated_ms", pcBase, (unsigned)u32I);
    i64Upd = dm_json_int(pstRoot, acPtr, i64Cre);
    if (i64Upd <= 0)
      i64Upd = i64Cre;

    iRc = dm_db_prep(pstDb,
                     "INSERT INTO task_item(task_uid, proj_id, batch_id, upstream_id, "
                     "assignee_bot_id, stage, title, description, accept_criteria, status, "
                     "progress_pct, submit_note, reject_reason, reject_count, created_ms, "
                     "updated_ms) VALUES(?1,?2,?3,0,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
      (void)dm_db_bind_int64(pstStmt, 3, i64BatchID);
      (void)dm_db_bind_int64(pstStmt, 4, i64BotID);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/stage", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 5, dm_json_str(pstRoot, acPtr, "制作"), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/title", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 6, dm_json_str(pstRoot, acPtr, ""), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/description", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 7, dm_json_str(pstRoot, acPtr, ""), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/accept_criteria", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 8, dm_json_str(pstRoot, acPtr, ""), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/status", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 9, dm_json_str(pstRoot, acPtr, "TODO"), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/progress_pct", pcBase, (unsigned)u32I);
      (void)dm_db_bind_int(pstStmt, 10, (int)dm_json_int(pstRoot, acPtr, 0));
      (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/submit_note", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 11, dm_json_str(pstRoot, acPtr, ""), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/reject_reason", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 12, dm_json_str(pstRoot, acPtr, ""), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/reject_count", pcBase, (unsigned)u32I);
      (void)dm_db_bind_int(pstStmt, 13, (int)dm_json_int(pstRoot, acPtr, 0));
      (void)dm_db_bind_int64(pstStmt, 14, i64Cre);
      (void)dm_db_bind_int64(pstStmt, 15, i64Upd);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if (DM_OK == iRc)
        pstCnt->u32Tasks++;
    }
  }
  return iRc;
}

static int bf_tio__imp_tasks_pass2_db(dm_in dm_db_st *pstDb, dm_in const dm_json_val_t *pstRoot,
                                      dm_in const char *pcBase)
{
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_TASK_IO_MAX_ITEMS); u32I++)
  {
    char acPtr[96];
    const char *pcUid = NULL;
    const char *pcUpUid = NULL;
    int64 i64TaskID = 0;
    int64 i64UpID = 0;
    dm_stmt_st *pstStmt = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/task_uid", pcBase, (unsigned)u32I);
    pcUid = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcUid)
      break;
    (void)snprintf(acPtr, sizeof(acPtr), "%s/tasks/%u/upstream_task_uid", pcBase, (unsigned)u32I);
    pcUpUid = dm_json_str(pstRoot, acPtr, "");
    if ('\0' == pcUpUid[0])
      continue;
    i64TaskID =
        bf_tio__find_id_by_text_db(pstDb, "SELECT id FROM task_item WHERE task_uid=?1;", pcUid);
    i64UpID =
        bf_tio__find_id_by_text_db(pstDb, "SELECT id FROM task_item WHERE task_uid=?1;", pcUpUid);
    if ((i64TaskID > 0) && (i64UpID > 0) && (i64TaskID != i64UpID))
    {
      iRc = dm_db_prep(pstDb, "UPDATE task_item SET upstream_id=?1 WHERE id=?2 AND upstream_id=0;",
                       &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstStmt, 1, i64UpID);
        (void)dm_db_bind_int64(pstStmt, 2, i64TaskID);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
      }
    }
  }
  return iRc;
}

static int bf_tio__imp_decisions_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                    dm_in const dm_json_val_t *pstRoot, dm_in int64 i64Now,
                                    dm_io bf_task_import_counts_st *pstCnt)
{
  const char *pcBase = bf_tio__pick_base(pstRoot, "task_decisions", "decision_uid");
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (NULL == pcBase)
    return DM_OK;
  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_TASK_IO_MAX_ITEMS); u32I++)
  {
    char acPtr[96];
    const char *pcUid = NULL;
    int64 i64ProjID = 0;
    int64 i64ConvID = 0;
    int64 i64BotID = 0;
    int64 i64Cre = 0;
    int64 i64Upd = 0;
    dm_stmt_st *pstStmt = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/decision_uid", pcBase,
                   (unsigned)u32I);
    pcUid = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcUid)
      break;
    if (('\0' == pcUid[0]) ||
        (bf_tio__find_id_by_text_db(pstDb, "SELECT id FROM task_decision WHERE decision_uid=?1;",
                                    pcUid) > 0))
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/proj_uid", pcBase, (unsigned)u32I);
    i64ProjID = bf_tio__resolve_proj_db(pstDb, pcTag, dm_json_str(pstRoot, acPtr, ""));
    if (i64ProjID <= 0)
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/conv_uid", pcBase, (unsigned)u32I);
    i64ConvID = bf_tio__resolve_conv_db(pstDb, pcTag, dm_json_str(pstRoot, acPtr, ""));
    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/bot_uid", pcBase, (unsigned)u32I);
    i64BotID = bf_tio__resolve_bot_db(pstDb, pcTag, dm_json_str(pstRoot, acPtr, ""));
    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/created_ms", pcBase, (unsigned)u32I);
    i64Cre = dm_json_int(pstRoot, acPtr, i64Now);
    if (i64Cre <= 0)
      i64Cre = i64Now;
    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/updated_ms", pcBase, (unsigned)u32I);
    i64Upd = dm_json_int(pstRoot, acPtr, i64Cre);
    if (i64Upd <= 0)
      i64Upd = i64Cre;

    iRc = dm_db_prep(pstDb,
                     "INSERT INTO task_decision(decision_uid, proj_id, conv_id, bot_id, title, "
                     "context_text, options_json, required, status, answer_opt, answer_note, "
                     "m4_todo_id, expire_ms, created_ms, updated_ms) "
                     "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,'',?12,?13,?14);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
      (void)dm_db_bind_int64(pstStmt, 3, i64ConvID);
      (void)dm_db_bind_int64(pstStmt, 4, i64BotID);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/title", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 5, dm_json_str(pstRoot, acPtr, ""), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/context_text", pcBase,
                     (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 6, dm_json_str(pstRoot, acPtr, ""), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/options_json", pcBase,
                     (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 7, dm_json_str(pstRoot, acPtr, "[]"), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/required", pcBase, (unsigned)u32I);
      (void)dm_db_bind_int(pstStmt, 8, (int)dm_json_int(pstRoot, acPtr, 1));
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/status", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 9, dm_json_str(pstRoot, acPtr, "OPEN"), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/answer_opt", pcBase,
                     (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 10, dm_json_str(pstRoot, acPtr, ""), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/answer_note", pcBase,
                     (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 11, dm_json_str(pstRoot, acPtr, ""), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_decisions/%u/expire_ms", pcBase,
                     (unsigned)u32I);
      (void)dm_db_bind_int64(pstStmt, 12, dm_json_int(pstRoot, acPtr, 0));
      (void)dm_db_bind_int64(pstStmt, 13, i64Cre);
      (void)dm_db_bind_int64(pstStmt, 14, i64Upd);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if (DM_OK == iRc)
        pstCnt->u32TaskDecisions++;
    }
  }
  return iRc;
}

static int bf_tio__imp_schedules_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                    dm_in const dm_json_val_t *pstRoot, dm_in int64 i64Now,
                                    dm_io bf_task_import_counts_st *pstCnt)
{
  const char *pcBase = bf_tio__pick_base(pstRoot, "schedules", "sched_uid");
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (NULL == pcBase)
    return DM_OK;
  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_TASK_IO_MAX_ITEMS); u32I++)
  {
    char acPtr[96];
    const char *pcUid = NULL;
    int64 i64ProjID = 0;
    int64 i64BotID = 0;
    int64 i64Cre = 0;
    int64 i64Upd = 0;
    dm_stmt_st *pstStmt = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "%s/schedules/%u/sched_uid", pcBase, (unsigned)u32I);
    pcUid = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcUid)
      break;
    if (('\0' == pcUid[0]) ||
        (bf_tio__find_id_by_text_db(pstDb, "SELECT id FROM task_schedule WHERE sched_uid=?1;",
                                    pcUid) > 0))
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/schedules/%u/proj_uid", pcBase, (unsigned)u32I);
    i64ProjID = bf_tio__resolve_proj_db(pstDb, pcTag, dm_json_str(pstRoot, acPtr, ""));
    (void)snprintf(acPtr, sizeof(acPtr), "%s/schedules/%u/bot_uid", pcBase, (unsigned)u32I);
    i64BotID = bf_tio__resolve_bot_db(pstDb, pcTag, dm_json_str(pstRoot, acPtr, ""));
    if ((i64ProjID <= 0) || (i64BotID <= 0))
    {
      pstCnt->u32SkippedDups++;
      continue;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "%s/schedules/%u/created_ms", pcBase, (unsigned)u32I);
    i64Cre = dm_json_int(pstRoot, acPtr, i64Now);
    if (i64Cre <= 0)
      i64Cre = i64Now;
    (void)snprintf(acPtr, sizeof(acPtr), "%s/schedules/%u/updated_ms", pcBase, (unsigned)u32I);
    i64Upd = dm_json_int(pstRoot, acPtr, i64Cre);
    if (i64Upd <= 0)
      i64Upd = i64Cre;

    iRc = dm_db_prep(pstDb,
                     "INSERT INTO task_schedule(sched_uid, proj_id, bot_id, expr, prompt, enabled, "
                     "last_run_ms, next_run_ms, created_ms, updated_ms) "
                     "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
      (void)dm_db_bind_int64(pstStmt, 3, i64BotID);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/schedules/%u/expr", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 4, dm_json_str(pstRoot, acPtr, "every:3600s"), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/schedules/%u/prompt", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 5, dm_json_str(pstRoot, acPtr, ""), -1);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/schedules/%u/enabled", pcBase, (unsigned)u32I);
      (void)dm_db_bind_int(pstStmt, 6, (int)dm_json_int(pstRoot, acPtr, 1));
      (void)snprintf(acPtr, sizeof(acPtr), "%s/schedules/%u/last_run_ms", pcBase, (unsigned)u32I);
      (void)dm_db_bind_int64(pstStmt, 7, dm_json_int(pstRoot, acPtr, 0));
      (void)snprintf(acPtr, sizeof(acPtr), "%s/schedules/%u/next_run_ms", pcBase, (unsigned)u32I);
      (void)dm_db_bind_int64(pstStmt, 8, dm_json_int(pstRoot, acPtr, 0));
      (void)dm_db_bind_int64(pstStmt, 9, i64Cre);
      (void)dm_db_bind_int64(pstStmt, 10, i64Upd);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if (DM_OK == iRc)
        pstCnt->u32Schedules++;
    }
  }
  return iRc;
}

static int bf_tio__imp_pauses_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                 dm_in const dm_json_val_t *pstRoot, dm_in int64 i64Now,
                                 dm_io bf_task_import_counts_st *pstCnt)
{
  const char *pcBase = bf_tio__pick_base(pstRoot, "task_pauses", "scope_type");
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (NULL == pcBase)
    return DM_OK;
  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_TASK_IO_MAX_ITEMS); u32I++)
  {
    char acPtr[96];
    char acScopeID[128];
    const char *pcType = NULL;
    const char *pcUid = NULL;
    int64 i64ProjID = 0;
    int64 i64ScopeNum = 0;
    int64 i64PausedMs = 0;
    dm_stmt_st *pstStmt = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_pauses/%u/scope_type", pcBase, (unsigned)u32I);
    pcType = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcType)
      break;
    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_pauses/%u/scope_uid", pcBase, (unsigned)u32I);
    pcUid = dm_json_str(pstRoot, acPtr, "");
    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_pauses/%u/proj_uid", pcBase, (unsigned)u32I);
    i64ProjID = bf_tio__resolve_proj_db(pstDb, pcTag, dm_json_str(pstRoot, acPtr, ""));
    if (i64ProjID <= 0)
    {
      pstCnt->u32SkippedDups++;
      continue;
    }

    acScopeID[0] = '\0';
    if (0 == strcmp(pcType, "proj"))
    {
      (void)snprintf(acScopeID, sizeof(acScopeID), "%lld", (long long)i64ProjID);
    }
    else if (0 == strcmp(pcType, "bot"))
    {
      i64ScopeNum = bf_tio__resolve_bot_db(pstDb, pcTag, pcUid);
      if (i64ScopeNum <= 0)
      {
        pstCnt->u32SkippedDups++;
        continue;
      }
      (void)snprintf(acScopeID, sizeof(acScopeID), "%lld", (long long)i64ScopeNum);
    }
    else if (0 == strcmp(pcType, "task"))
    {
      i64ScopeNum =
          bf_tio__find_id_by_text_db(pstDb, "SELECT id FROM task_item WHERE task_uid=?1;", pcUid);
      if (i64ScopeNum <= 0)
      {
        pstCnt->u32SkippedDups++;
        continue;
      }
      (void)snprintf(acScopeID, sizeof(acScopeID), "%lld", (long long)i64ScopeNum);
    }
    else
    {
      task__copy_str(acScopeID, sizeof(acScopeID), pcUid);
    }
    if ('\0' == acScopeID[0])
    {
      pstCnt->u32SkippedDups++;
      continue;
    }

    (void)snprintf(acPtr, sizeof(acPtr), "%s/task_pauses/%u/paused_ms", pcBase, (unsigned)u32I);
    i64PausedMs = dm_json_int(pstRoot, acPtr, i64Now);
    if (i64PausedMs <= 0)
      i64PausedMs = i64Now;

    iRc = dm_db_prep(pstDb,
                     "INSERT OR IGNORE INTO task_pause(scope_type, scope_id, proj_id, reason, "
                     "paused_ms) VALUES(?1,?2,?3,?4,?5);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pcType, -1);
      (void)dm_db_bind_text(pstStmt, 2, acScopeID, -1);
      (void)dm_db_bind_int64(pstStmt, 3, i64ProjID);
      (void)snprintf(acPtr, sizeof(acPtr), "%s/task_pauses/%u/reason", pcBase, (unsigned)u32I);
      (void)dm_db_bind_text(pstStmt, 4, dm_json_str(pstRoot, acPtr, ""), -1);
      (void)dm_db_bind_int64(pstStmt, 5, i64PausedMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if (DM_OK == iRc)
      {
        if (dm_db_changes(pstDb) > 0)
        {
          pstCnt->u32TaskPauses++;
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

int bf_task_import_extra_db(dm_in dm_db_st *pstDb, dm_in const char *pcSourceTag,
                            dm_in const char *pcPayloadJson, dm_in size_t uPayloadLen,
                            dm_out bf_task_import_counts_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcTasksBase = NULL;
  bf_task_import_counts_st stCnt;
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
  if (DM_FALSE == bf_tio__has_table_db(pstDb, "task_item"))
  {
    return DM_OK;
  }

  pstDoc = dm_json_read(pcPayloadJson, uPayloadLen, BF_IMPORT_FILE_MAX_BYTES, &iJsonErr);
  if (NULL == pstDoc)
  {
    return (DM_OVERFLOW == iJsonErr) ? DM_OVERFLOW : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  iRc = bf_tio__imp_batches_db(pstDb, pcSourceTag, pstRoot, i64Now, &stCnt);
  if (DM_OK == iRc)
  {
    pcTasksBase = bf_tio__pick_base(pstRoot, "tasks", "task_uid");
    if (NULL != pcTasksBase)
    {
      iRc = bf_tio__imp_tasks_pass1_db(pstDb, pcSourceTag, pstRoot, pcTasksBase, i64Now, &stCnt);
      if (DM_OK == iRc)
      {
        iRc = bf_tio__imp_tasks_pass2_db(pstDb, pstRoot, pcTasksBase);
      }
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_tio__imp_decisions_db(pstDb, pcSourceTag, pstRoot, i64Now, &stCnt);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_tio__imp_schedules_db(pstDb, pcSourceTag, pstRoot, i64Now, &stCnt);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_tio__imp_pauses_db(pstDb, pcSourceTag, pstRoot, i64Now, &stCnt);
  }

  dm_json_doc_free(pstDoc);
  if ((DM_OK == iRc) && (NULL != pstOut))
  {
    *pstOut = stCnt;
  }
  return iRc;
}
