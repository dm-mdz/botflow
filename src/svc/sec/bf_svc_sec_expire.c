/**
 ******************************************************************************
 * @file    bf_svc_sec_expire.c
 * @brief   M4 待办过期 DB 批量扫描子模块（含重启恢复与未入缓存 pending 行兜底）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sec"

#include "bf_svc_sec_priv.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/mem.h>

#include <string.h>

#define BF_SEC_ID_CAP 65u
#define BF_SEC_DB_EXPIRE_BATCH_MAX 32u

typedef struct sec_expire_batch_item
{
  char acTodoID[BF_SEC_ID_CAP];
  char acKind[32];
  char acTitle[128];
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
} sec_expire_batch_item_st;

typedef struct sec_expire_batch_job
{
  int64 i64NowMs;
  uint32 u32Count;
  sec_expire_batch_item_st astItems[BF_SEC_DB_EXPIRE_BATCH_MAX];
} sec_expire_batch_job_st;

static bool_t g_bExpireDbBusy = DM_FALSE;

void sec__expire_reset(void)
{
  g_bExpireDbBusy = DM_FALSE;
}

static int sec__todo_expire_batch_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sec_expire_batch_job_st *pstJ = (sec_expire_batch_job_st *)pvUser;
  dm_stmt_st *pstSel = NULL;
  int64 i64SecCut = pstJ->i64NowMs - BF_SEC_TICKET_TTL_MS;
  int64 i64GenCut = pstJ->i64NowMs - BF_SEC_GENERAL_TODO_TTL_MS;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "SELECT todo_id, kind, proj_id, conv_id, bot_id, title FROM sec_gate_pending "
                   "WHERE status='pending' AND ((kind='secure_input' AND created_ms<=?1) "
                   "OR (kind!='secure_input' AND created_ms<=?2)) LIMIT 32;",
                   &pstSel);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstSel, 1, i64SecCut);
  (void)dm_db_bind_int64(pstSel, 2, i64GenCut);
  while ((DM_DB_ROW == dm_db_step(pstSel)) && (pstJ->u32Count < BF_SEC_DB_EXPIRE_BATCH_MAX))
  {
    sec_expire_batch_item_st *pstIt = &pstJ->astItems[pstJ->u32Count++];
    bf_str_copy(pstIt->acTodoID, sizeof(pstIt->acTodoID), dm_db_col_text(pstSel, 0));
    bf_str_copy(pstIt->acKind, sizeof(pstIt->acKind), dm_db_col_text(pstSel, 1));
    pstIt->i64ProjID = dm_db_col_int64(pstSel, 2);
    pstIt->i64ConvID = dm_db_col_int64(pstSel, 3);
    pstIt->i64BotID = dm_db_col_int64(pstSel, 4);
    bf_str_copy(pstIt->acTitle, sizeof(pstIt->acTitle), dm_db_col_text(pstSel, 5));
  }
  dm_db_finalize(pstSel);
  if (0u == pstJ->u32Count)
  {
    return DM_OK;
  }
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstJ->u32Count); u32I++)
  {
    dm_stmt_st *pstUpd = NULL;
    iRc = dm_db_prep(pstDb,
                     "UPDATE sec_gate_pending SET status='expired', version=version+1, "
                     "updated_ms=?1 WHERE todo_id=?2 AND status='pending';",
                     &pstUpd);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstUpd, 1, pstJ->i64NowMs);
      (void)dm_db_bind_text(pstUpd, 2, pstJ->astItems[u32I].acTodoID, -1);
      iRc = dm_db_step(pstUpd);
      dm_db_finalize(pstUpd);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void sec__todo_expire_batch_db_done(dm_in int iRc, dm_io void *pvUser)
{
  sec_expire_batch_job_st *pstJ = (sec_expire_batch_job_st *)pvUser;
  const bf_svc_sec_hooks_st *pstHooks = sec__hooks_get();
  uint32 u32I = 0u;

  g_bExpireDbBusy = DM_FALSE;
  if ((DM_OK == iRc) && (NULL != pstJ))
  {
    for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
    {
      const sec_expire_batch_item_st *pstIt = &pstJ->astItems[u32I];
      uint32 u32ReplyLink = sec__mark_slot_expired_by_id(pstIt->acTodoID);
      sec__emit_todo_push("todo_expired", pstIt->acTodoID, pstIt->acKind, "expired",
                          pstIt->i64ProjID, pstIt->i64ConvID, pstIt->i64BotID, pstIt->acTitle,
                          "expired");
      if ((0 == strcmp(pstIt->acKind, "vault_grant_card")) ||
          (BF_SEC_REPLY_LINK_MCP_VAULT_CARD == u32ReplyLink))
      {
        gate_vault_card_on_answered(pstIt->acTodoID, "expired");
      }
      if ((NULL != pstHooks) && (NULL != pstHooks->pfTodoReply))
      {
        pstHooks->pfTodoReply(u32ReplyLink, pstIt->acTodoID, "expired", "{}", pstHooks->pvUser);
      }
    }
  }
  dm_free_tag(pstJ);
}

void sec__submit_expire_batch_db(dm_in int64 i64NowMs)
{
  sec_expire_batch_job_st *pstB = NULL;

  if ((DM_TRUE != sec__is_inited()) || (DM_TRUE == g_bExpireDbBusy))
  {
    return;
  }
  pstB = (sec_expire_batch_job_st *)dm_calloc_tag(1u, sizeof(*pstB), DM_MEM_TAG_SCENARIO);
  if (NULL == pstB)
  {
    return;
  }
  pstB->i64NowMs = i64NowMs;
  g_bExpireDbBusy = DM_TRUE;
  if (DM_OK != dm_db_submit(sec__todo_expire_batch_db_job, sec__todo_expire_batch_db_done, pstB))
  {
    g_bExpireDbBusy = DM_FALSE;
    dm_free_tag(pstB);
  }
}

/* ======================== 按轮次 / Bot 原子清理僵尸 pending 待办（BF-371）
 * ======================== */

typedef struct sec_cancel_turn_job
{
  int64 i64TurnID;
  int64 i64BotID;
  int64 i64NowMs;
  char acNote[128];
  uint32 u32Count;
  sec_expire_batch_item_st astItems[BF_SEC_DB_EXPIRE_BATCH_MAX];
} sec_cancel_turn_job_st;

static int sec__todo_cancel_turn_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sec_cancel_turn_job_st *pstJ = (sec_cancel_turn_job_st *)pvUser;
  dm_stmt_st *pstSel = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (pstJ->i64TurnID > 0)
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT todo_id, kind, proj_id, conv_id, bot_id, title FROM sec_gate_pending "
                     "WHERE status='pending' AND turn_id=?1 LIMIT 32;",
                     &pstSel);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstSel, 1, pstJ->i64TurnID);
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT todo_id, kind, proj_id, conv_id, bot_id, title FROM sec_gate_pending "
                     "WHERE status='pending' AND bot_id=?1 LIMIT 32;",
                     &pstSel);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstSel, 1, pstJ->i64BotID);
    }
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((DM_DB_ROW == dm_db_step(pstSel)) && (pstJ->u32Count < BF_SEC_DB_EXPIRE_BATCH_MAX))
  {
    sec_expire_batch_item_st *pstIt = &pstJ->astItems[pstJ->u32Count++];
    bf_str_copy(pstIt->acTodoID, sizeof(pstIt->acTodoID), dm_db_col_text(pstSel, 0));
    bf_str_copy(pstIt->acKind, sizeof(pstIt->acKind), dm_db_col_text(pstSel, 1));
    pstIt->i64ProjID = dm_db_col_int64(pstSel, 2);
    pstIt->i64ConvID = dm_db_col_int64(pstSel, 3);
    pstIt->i64BotID = dm_db_col_int64(pstSel, 4);
    bf_str_copy(pstIt->acTitle, sizeof(pstIt->acTitle), dm_db_col_text(pstSel, 5));
  }
  dm_db_finalize(pstSel);
  if (0u == pstJ->u32Count)
  {
    return DM_OK;
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstJ->u32Count); u32I++)
  {
    dm_stmt_st *pstUpd = NULL;
    iRc = dm_db_prep(pstDb,
                     "UPDATE sec_gate_pending SET status='cancelled', action='cancel', note=?1, "
                     "version=version+1, updated_ms=?2 "
                     "WHERE todo_id=?3 AND status='pending';",
                     &pstUpd);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstUpd, 1, pstJ->acNote, -1);
      (void)dm_db_bind_int64(pstUpd, 2, pstJ->i64NowMs);
      (void)dm_db_bind_text(pstUpd, 3, pstJ->astItems[u32I].acTodoID, -1);
      iRc = dm_db_step(pstUpd);
      dm_db_finalize(pstUpd);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void sec__todo_cancel_turn_db_done(dm_in int iRc, dm_io void *pvUser)
{
  sec_cancel_turn_job_st *pstJ = (sec_cancel_turn_job_st *)pvUser;
  const bf_svc_sec_hooks_st *pstHooks = sec__hooks_get();
  uint32 u32I = 0u;

  if ((DM_OK == iRc) && (NULL != pstJ))
  {
    for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
    {
      const sec_expire_batch_item_st *pstIt = &pstJ->astItems[u32I];
      uint32 u32ReplyLink = sec__mark_slot_cancelled_by_id(pstIt->acTodoID);
      sec__emit_todo_push("todo_answered", pstIt->acTodoID, pstIt->acKind, "cancelled",
                          pstIt->i64ProjID, pstIt->i64ConvID, pstIt->i64BotID, pstIt->acTitle,
                          "cancel");
      if ((0 == strcmp(pstIt->acKind, "vault_grant_card")) ||
          (BF_SEC_REPLY_LINK_MCP_VAULT_CARD == u32ReplyLink))
      {
        gate_vault_card_on_answered(pstIt->acTodoID, "cancel");
      }
      if ((NULL != pstHooks) && (NULL != pstHooks->pfTodoReply))
      {
        pstHooks->pfTodoReply(u32ReplyLink, pstIt->acTodoID, "cancel", "{}", pstHooks->pvUser);
      }
      if ((NULL != pstHooks) && (NULL != pstHooks->pfSyncNotify))
      {
        (void)pstHooks->pfSyncNotify("sec_gate_pending", pstIt->acTodoID, NULL, pstHooks->pvUser);
      }
    }
  }
  dm_free_tag(pstJ);
}

uint32 gate_todo_cancel_by_turn(dm_in int64 i64TurnID, dm_in int64 i64BotID,
                                dm_in const char *pcNote)
{
  bf_sec_todo_item_st *pastList = NULL;
  sec_cancel_turn_job_st *pstJ = NULL;
  const char *pcUseNote = ((NULL != pcNote) && ('\0' != pcNote[0])) ? pcNote : "turn_cancelled";
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  uint32 u32Cancelled = 0u;

  if ((DM_TRUE != sec__is_inited()) || ((i64TurnID <= 0) && (i64BotID <= 0)))
  {
    return 0u;
  }
  pastList =
      (bf_sec_todo_item_st *)dm_calloc_tag(BF_SEC_TODO_MAX, sizeof(*pastList), DM_MEM_TAG_SCENARIO);
  if (NULL != pastList)
  {
    if (DM_OK == gate_todo_list(0, "pending", pastList, BF_SEC_TODO_MAX, &u32Cnt))
    {
      for (u32I = 0u; u32I < u32Cnt; u32I++)
      {
        bool_t bHit = DM_FALSE;
        if ((i64TurnID > 0) && (pastList[u32I].i64TurnID == i64TurnID))
        {
          bHit = DM_TRUE;
        }
        else if ((i64TurnID <= 0) && (i64BotID > 0) && (pastList[u32I].i64BotID == i64BotID))
        {
          bHit = DM_TRUE;
        }
        if ((DM_TRUE == bHit) && (DM_OK == gate_todo_cancel(pastList[u32I].acTodoID, pcUseNote)))
        {
          u32Cancelled++;
        }
      }
    }
    dm_free_tag(pastList);
  }

  pstJ = (sec_cancel_turn_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL != pstJ)
  {
    pstJ->i64TurnID = i64TurnID;
    pstJ->i64BotID = i64BotID;
    pstJ->i64NowMs = bf_now_utc_ms();
    bf_str_copy(pstJ->acNote, sizeof(pstJ->acNote), pcUseNote);
    if (DM_OK != dm_db_submit(sec__todo_cancel_turn_db_job, sec__todo_cancel_turn_db_done, pstJ))
    {
      dm_free_tag(pstJ);
    }
  }
  return u32Cancelled;
}
