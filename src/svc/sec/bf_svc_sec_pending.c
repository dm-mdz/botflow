/**
 ******************************************************************************
 * @file    bf_svc_sec_pending.c
 * @brief   M4 审批待办查询、来源查询、跨机同步落内存、取消与超时清扫实现。
 *          从 bf_svc_sec.c 按聚合边界拆出，严守 BF-ARCH-01/02/05。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sec.pending"

#include "bf_svc_sec_priv.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/mem.h>

#include <string.h>

bool_t gate_todo_origin_get(dm_in const char *pcTodoID, dm_out char *pcOriginOut, dm_in size_t uCap)
{
  bf_sec_todo_slot_st *pstSlot = NULL;
  if ((NULL == pcTodoID) || ('\0' == pcTodoID[0]) || (NULL == pcOriginOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcOriginOut[0] = '\0';
  pstSlot = sec__todo_find(pcTodoID);
  if ((NULL == pstSlot) || ('\0' == pstSlot->acOriginDeviceID[0]))
  {
    return DM_FALSE;
  }
  bf_str_copy(pcOriginOut, uCap, pstSlot->acOriginDeviceID);
  return DM_TRUE;
}

static bf_sec_todo_slot_st *sec__sync_alloc_slot(dm_in const bf_sec_todo_sync_ev_st *pstEv)
{
  bf_sec_todo_slot_st *pstSlot = NULL;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_SEC_TODO_MAX; u32I++)
  {
    if (BF_SEC_TODO_ST_EMPTY == g_stSecMgr.astTodos[u32I].eState)
    {
      pstSlot = &g_stSecMgr.astTodos[u32I];
      break;
    }
  }
  if (NULL == pstSlot)
  {
    for (u32I = 0u; u32I < BF_SEC_TODO_MAX; u32I++)
    {
      if (BF_SEC_TODO_ST_PENDING != g_stSecMgr.astTodos[u32I].eState)
      {
        pstSlot = &g_stSecMgr.astTodos[u32I];
        break;
      }
    }
  }
  if (NULL == pstSlot)
  {
    return NULL;
  }
  sec__free_str(&pstSlot->pcDetailHeap);
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->eState = BF_SEC_TODO_ST_PENDING;
  pstSlot->eKind = sec__todo_kind_parse(pstEv->acKind);
  bf_str_copy(pstSlot->acKind, sizeof(pstSlot->acKind),
              ('\0' != pstEv->acKind[0]) ? pstEv->acKind : "acp_perm");
  pstSlot->i64ProjID = pstEv->i64ProjID;
  pstSlot->i64ConvID = pstEv->i64ConvID;
  pstSlot->i64BotID = pstEv->i64BotID;
  pstSlot->i64TurnID = pstEv->i64TurnID;
  bf_str_copy(pstSlot->acTurnUID, sizeof(pstSlot->acTurnUID), pstEv->acTurnUID);
  pstSlot->i64CreatedMs = (pstEv->i64CreatedMs > 0) ? pstEv->i64CreatedMs : bf_now_utc_ms();
  pstSlot->i64ExpireMs = (BF_SEC_TODO_SECURE_INPUT == pstSlot->eKind)
                             ? (pstSlot->i64CreatedMs + BF_SEC_TICKET_TTL_MS)
                             : ((BF_SEC_TODO_VAULT_GRANT == pstSlot->eKind)
                                    ? (pstSlot->i64CreatedMs + (int64)BF_VAULT_APPROVAL_TIMEOUT_MS)
                                    : (pstSlot->i64CreatedMs + BF_SEC_GENERAL_TODO_TTL_MS));
  bf_str_copy(pstSlot->acTodoID, sizeof(pstSlot->acTodoID), pstEv->acTodoID);
  bf_str_copy(pstSlot->acTitle, sizeof(pstSlot->acTitle), pstEv->acTitle);
  sec__slot_detail_set(&pstSlot->pcDetailHeap, pstSlot->acDetailInline,
                       sizeof(pstSlot->acDetailInline), pstEv->pcOptionsJson);
  bf_str_copy(pstSlot->acScopeRaw, sizeof(pstSlot->acScopeRaw), pstEv->acScopeRaw);
  bf_str_copy(pstSlot->acOriginDeviceID, sizeof(pstSlot->acOriginDeviceID),
              pstEv->acOriginDeviceID);
  if ('\0' != pstEv->acScopeRaw[0])
  {
    (void)gate_scope_normalize(pstEv->acScopeRaw, &pstSlot->stNorm);
  }
  return pstSlot;
}

void sec__todo_apply_synced_mem(dm_in const bf_sec_todo_sync_ev_st *pstEv)
{
  bf_sec_todo_slot_st *pstSlot = NULL;
  bf_sec_todo_st_et ePrev = BF_SEC_TODO_ST_EMPTY;
  bf_sec_todo_st_et eNext = BF_SEC_TODO_ST_PENDING;
  uint32 u32ReplyLinkID = 0u;

  if ((DM_TRUE != g_stSecMgr.bInited) || (NULL == pstEv) || ('\0' == pstEv->acTodoID[0]))
  {
    return;
  }
  if (0 == strcmp(pstEv->acStatus, "answered"))
  {
    eNext = BF_SEC_TODO_ST_ANSWERED;
  }
  else if (0 == strcmp(pstEv->acStatus, "cancelled"))
  {
    eNext = BF_SEC_TODO_ST_CANCELLED;
  }
  else if (0 == strcmp(pstEv->acStatus, "expired"))
  {
    eNext = BF_SEC_TODO_ST_EXPIRED;
  }

  pstSlot = sec__todo_find(pstEv->acTodoID);
  if (NULL != pstSlot)
  {
    ePrev = pstSlot->eState;
    u32ReplyLinkID = pstSlot->u32ReplyLinkID;
  }
  else if (BF_SEC_TODO_ST_PENDING == eNext)
  {
    pstSlot = sec__sync_alloc_slot(pstEv);
  }

  if (NULL != pstSlot)
  {
    bool_t bIdsHealed = DM_FALSE;
    if ((BF_SEC_TODO_ST_PENDING == ePrev) && (BF_SEC_TODO_ST_PENDING == eNext) &&
        ((pstSlot->i64ProjID != pstEv->i64ProjID) || (pstSlot->i64ConvID != pstEv->i64ConvID) ||
         (pstSlot->i64BotID != pstEv->i64BotID)))
    {
      pstSlot->i64ProjID = pstEv->i64ProjID;
      pstSlot->i64ConvID = pstEv->i64ConvID;
      pstSlot->i64BotID = pstEv->i64BotID;
      bIdsHealed = DM_TRUE;
    }
    if (('\0' == pstSlot->acTurnUID[0]) && ('\0' != pstEv->acTurnUID[0]))
    {
      bf_str_copy(pstSlot->acTurnUID, sizeof(pstSlot->acTurnUID), pstEv->acTurnUID);
    }
    pstSlot->eState = eNext;
    if ((('\0' == pstSlot->acOriginDeviceID[0]) ||
         (0 == strcmp(pstSlot->acOriginDeviceID, "local"))) &&
        ('\0' != pstEv->acOriginDeviceID[0]) && (0 != strcmp(pstEv->acOriginDeviceID, "local")))
    {
      bf_str_copy(pstSlot->acOriginDeviceID, sizeof(pstSlot->acOriginDeviceID),
                  pstEv->acOriginDeviceID);
    }
    if (DM_TRUE == bIdsHealed)
    {
      sec__emit_todo_push_ex("todo_opened", pstEv->acTodoID, pstEv->acKind, "pending",
                             pstSlot->i64ProjID, pstSlot->i64ConvID, pstSlot->i64BotID,
                             pstEv->acTitle, "", DM_TRUE);
    }
  }
  if ((BF_SEC_TODO_ST_EMPTY == ePrev) && (BF_SEC_TODO_ST_PENDING == eNext))
  {
    sec__emit_todo_push_ex("todo_opened", pstEv->acTodoID, pstEv->acKind, "pending",
                           pstEv->i64ProjID, pstEv->i64ConvID, pstEv->i64BotID, pstEv->acTitle, "",
                           DM_TRUE);
  }
  else if ((BF_SEC_TODO_ST_PENDING != eNext) && (ePrev != eNext))
  {
    int64 i64PushProj = (NULL != pstSlot) ? pstSlot->i64ProjID : pstEv->i64ProjID;
    int64 i64PushConv = (NULL != pstSlot) ? pstSlot->i64ConvID : pstEv->i64ConvID;
    int64 i64PushBot = (NULL != pstSlot) ? pstSlot->i64BotID : pstEv->i64BotID;
    if ((BF_SEC_TODO_ST_ANSWERED == eNext) && (0 == strcmp(pstEv->acAction, "allow_always")) &&
        (i64PushProj > 0))
    {
      bf_sec_scope_norm_st stNorm;
      const char *pcRaw = ((NULL != pstSlot) && ('\0' != pstSlot->acScopeRaw[0]))
                              ? pstSlot->acScopeRaw
                              : pstEv->acScopeRaw;
      memset(&stNorm, 0, sizeof(stNorm));
      if (('\0' != pcRaw[0]) && (DM_TRUE == gate_scope_normalize(pcRaw, &stNorm)) &&
          (DM_FALSE == stNorm.bDangerous) && ('\0' != stNorm.acTool[0]))
      {
        sec__grant_cache_upsert(i64PushProj, i64PushBot, stNorm.acTool, stNorm.acPattern);
      }
    }
    sec__emit_todo_push_ex("todo_answered", pstEv->acTodoID, pstEv->acKind, pstEv->acStatus,
                           i64PushProj, i64PushConv, i64PushBot, pstEv->acTitle, pstEv->acAction,
                           DM_TRUE);
    if ((BF_SEC_TODO_ST_PENDING == ePrev) && ((0 == strcmp(pstEv->acKind, "vault_grant_card")) ||
                                              (BF_SEC_REPLY_LINK_MCP_VAULT_CARD == u32ReplyLinkID)))
    {
      gate_vault_card_on_answered(pstEv->acTodoID, pstEv->acAction);
    }
    if ((BF_SEC_TODO_ST_PENDING == ePrev) && (NULL != g_stSecMgr.stHooks.pfTodoReply))
    {
      g_stSecMgr.stHooks.pfTodoReply(u32ReplyLinkID, pstEv->acTodoID, pstEv->acAction,
                                     (NULL != pstEv->pcAnswerJson) ? pstEv->pcAnswerJson : "",
                                     g_stSecMgr.stHooks.pvUser);
    }
  }
}

int gate_todo_cancel(dm_in const char *pcTodoID, dm_in const char *pcNote)
{
  return sec__todo_cancel_cas(pcTodoID, pcNote);
}

typedef struct sec_cancel_all_job
{
  int64 i64NowMs;
} sec_cancel_all_job_st;

static int sec__todo_cancel_all_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sec_cancel_all_job_st *pstJ = (sec_cancel_all_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJ))
  {
    return DM_INVALID;
  }
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE sec_gate_pending SET status='cancelled', version=version+1, "
                   "updated_ms=?1 WHERE status='pending';",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64NowMs);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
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

static void sec__todo_cancel_all_db_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  dm_free_tag(pvUser);
}

uint32 gate_todo_cancel_all(dm_in const char *pcNote)
{
  const char *pcWhy = ((NULL != pcNote) && ('\0' != pcNote[0])) ? pcNote : "account_switch";
  uint32 u32I = 0u;
  uint32 u32Cancelled = 0u;
  sec_cancel_all_job_st *pstJ = NULL;

  if (DM_FALSE == g_stSecMgr.bInited)
  {
    return 0u;
  }
  for (u32I = 0u; u32I < BF_SEC_TODO_MAX; u32I++)
  {
    bf_sec_todo_slot_st *pstT = &g_stSecMgr.astTodos[u32I];
    const char *pcKind = NULL;

    if (BF_SEC_TODO_ST_PENDING != pstT->eState)
    {
      continue;
    }
    pstT->eState = BF_SEC_TODO_ST_CANCELLED;
    u32Cancelled++;
    pcKind = sec__slot_kind_str(pstT);
    sec__emit_todo_push("todo_cancelled", pstT->acTodoID, pcKind, "cancelled", pstT->i64ProjID,
                        pstT->i64ConvID, pstT->i64BotID, pstT->acTitle, pcWhy);
    if ((0 == strcmp(pcKind, "vault_grant_card")) ||
        (BF_SEC_REPLY_LINK_MCP_VAULT_CARD == pstT->u32ReplyLinkID))
    {
      gate_vault_card_on_answered(pstT->acTodoID, "cancelled");
    }
    if (NULL != g_stSecMgr.stHooks.pfTodoReply)
    {
      g_stSecMgr.stHooks.pfTodoReply(pstT->u32ReplyLinkID, pstT->acTodoID, "cancelled", "{}",
                                     g_stSecMgr.stHooks.pvUser);
    }
  }
  gate_vault_card_cancel_all();

  pstJ = (sec_cancel_all_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL != pstJ)
  {
    pstJ->i64NowMs = bf_now_utc_ms();
    if (DM_OK != dm_db_submit(sec__todo_cancel_all_db_job, sec__todo_cancel_all_db_done, pstJ))
    {
      dm_free_tag(pstJ);
    }
  }
  return u32Cancelled;
}

typedef struct sec_expire_job
{
  char acTodoID[BF_SEC_ID_CAP];
  char acKind[32];
  char acTitle[192];
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  uint32 u32ReplyLinkID;
  int64 i64NowMs;
} sec_expire_job_st;

static int sec__todo_expire_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sec_expire_job_st *pstJ = (sec_expire_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE sec_gate_pending SET status='expired', version=version+1, updated_ms=?1 "
                   "WHERE todo_id=?2 AND status='pending';",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64NowMs);
    (void)dm_db_bind_text(pstStmt, 2, pstJ->acTodoID, -1);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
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

static void sec__todo_expire_db_done(dm_in int iRc, dm_io void *pvUser)
{
  sec_expire_job_st *pstJ = (sec_expire_job_st *)pvUser;

  if ((DM_OK == iRc) && (NULL != pstJ))
  {
    sec__emit_todo_push("todo_expired", pstJ->acTodoID, pstJ->acKind, "expired", pstJ->i64ProjID,
                        pstJ->i64ConvID, pstJ->i64BotID, pstJ->acTitle, "expired");
    if ((0 == strcmp(pstJ->acKind, "vault_grant_card")) ||
        (BF_SEC_REPLY_LINK_MCP_VAULT_CARD == pstJ->u32ReplyLinkID))
    {
      gate_vault_card_on_answered(pstJ->acTodoID, "expired");
    }
    if (NULL != g_stSecMgr.stHooks.pfTodoReply)
    {
      g_stSecMgr.stHooks.pfTodoReply(pstJ->u32ReplyLinkID, pstJ->acTodoID, "expired", "{}",
                                     g_stSecMgr.stHooks.pvUser);
    }
  }
  dm_free_tag(pstJ);
}

uint32 sec__mark_slot_expired_by_id(dm_in const char *pcTodoID)
{
  bf_sec_todo_slot_st *pstSlot = sec__todo_find(pcTodoID);
  uint32 u32ReplyLink = 0u;

  if (NULL != pstSlot)
  {
    u32ReplyLink = pstSlot->u32ReplyLinkID;
    pstSlot->eState = BF_SEC_TODO_ST_EXPIRED;
  }
  return u32ReplyLink;
}

uint32 sec__mark_slot_cancelled_by_id(dm_in const char *pcTodoID)
{
  bf_sec_todo_slot_st *pstSlot = sec__todo_find(pcTodoID);
  uint32 u32ReplyLink = 0u;

  if (NULL != pstSlot)
  {
    u32ReplyLink = pstSlot->u32ReplyLinkID;
    pstSlot->eState = BF_SEC_TODO_ST_CANCELLED;
  }
  return u32ReplyLink;
}

uint32 gate_todo_expire_sweep(dm_in int64 i64NowMs)
{
  uint32 u32I = 0u;
  uint32 u32Expired = 0u;

  for (u32I = 0u; u32I < BF_SEC_TODO_MAX; u32I++)
  {
    bf_sec_todo_slot_st *pstT = &g_stSecMgr.astTodos[u32I];
    sec_expire_job_st *pstJ = NULL;

    if ((BF_SEC_TODO_ST_PENDING != pstT->eState) || (pstT->i64ExpireMs <= 0) ||
        (i64NowMs <= pstT->i64ExpireMs))
    {
      continue;
    }
    pstT->eState = BF_SEC_TODO_ST_EXPIRED;
    u32Expired++;
    pstJ = (sec_expire_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
    if (NULL == pstJ)
    {
      continue;
    }
    bf_str_copy(pstJ->acTodoID, sizeof(pstJ->acTodoID), pstT->acTodoID);
    bf_str_copy(pstJ->acKind, sizeof(pstJ->acKind), sec__slot_kind_str(pstT));
    bf_str_copy(pstJ->acTitle, sizeof(pstJ->acTitle), pstT->acTitle);
    pstJ->i64ProjID = pstT->i64ProjID;
    pstJ->i64ConvID = pstT->i64ConvID;
    pstJ->i64BotID = pstT->i64BotID;
    pstJ->u32ReplyLinkID = pstT->u32ReplyLinkID;
    pstJ->i64NowMs = i64NowMs;
    if (DM_OK != dm_db_submit(sec__todo_expire_db_job, sec__todo_expire_db_done, pstJ))
    {
      sec__emit_todo_push("todo_expired", pstJ->acTodoID, pstJ->acKind, "expired", pstJ->i64ProjID,
                          pstJ->i64ConvID, pstJ->i64BotID, pstJ->acTitle, "expired");
      if ((0 == strcmp(pstJ->acKind, "vault_grant_card")) ||
          (BF_SEC_REPLY_LINK_MCP_VAULT_CARD == pstJ->u32ReplyLinkID))
      {
        gate_vault_card_on_answered(pstJ->acTodoID, "expired");
      }
      if (NULL != g_stSecMgr.stHooks.pfTodoReply)
      {
        g_stSecMgr.stHooks.pfTodoReply(pstJ->u32ReplyLinkID, pstJ->acTodoID, "expired", "{}",
                                       g_stSecMgr.stHooks.pvUser);
      }
      dm_free_tag(pstJ);
    }
  }
  u32Expired += gate_vault_card_sweep_timeouts(i64NowMs);
  sec__submit_expire_batch_db(i64NowMs);
  return u32Expired;
}

int gate_todo_list(dm_in int64 i64ProjIDOpt, dm_in const char *pcStatusOpt,
                   dm_out bf_sec_todo_item_st *pastOut, dm_in uint32 u32Cap,
                   dm_out uint32 *pu32CountOut)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  bool_t bFilterStatus = DM_FALSE;

  if (NULL != pu32CountOut)
  {
    *pu32CountOut = 0u;
  }
  if ((NULL == pastOut) || (0u == u32Cap) || (NULL == pu32CountOut))
  {
    return DM_INVALID;
  }
  if ((NULL != pcStatusOpt) && ('\0' != pcStatusOpt[0]) && (0 != strcmp(pcStatusOpt, "all")))
  {
    bFilterStatus = DM_TRUE;
  }
  for (u32I = 0u; (u32I < BF_SEC_TODO_MAX) && (u32Cnt < u32Cap); u32I++)
  {
    const bf_sec_todo_slot_st *pstT = &g_stSecMgr.astTodos[u32I];
    const char *pcSt = NULL;
    bf_sec_todo_item_st *pstO = NULL;

    if (BF_SEC_TODO_ST_EMPTY == pstT->eState)
    {
      continue;
    }
    if ((i64ProjIDOpt > 0) && (pstT->i64ProjID != i64ProjIDOpt))
    {
      continue;
    }
    pcSt = sec__todo_state_str(pstT->eState);
    if ((DM_TRUE == bFilterStatus) && (0 != strcmp(pcSt, pcStatusOpt)))
    {
      continue;
    }
    pstO = &pastOut[u32Cnt++];
    memset(pstO, 0, sizeof(*pstO));
    bf_str_copy(pstO->acTodoID, sizeof(pstO->acTodoID), pstT->acTodoID);
    bf_str_copy(pstO->acKind, sizeof(pstO->acKind), sec__slot_kind_str(pstT));
    pstO->i64ProjID = pstT->i64ProjID;
    pstO->i64BotID = pstT->i64BotID;
    pstO->i64ConvID = pstT->i64ConvID;
    pstO->i64TurnID = pstT->i64TurnID;
    bf_str_copy(pstO->acTurnUID, sizeof(pstO->acTurnUID), pstT->acTurnUID);
    bf_str_copy(pstO->acTitle, sizeof(pstO->acTitle), pstT->acTitle);
    bf_str_copy(pstO->acDetailJson, sizeof(pstO->acDetailJson),
                sec__slot_detail_get(pstT->pcDetailHeap, pstT->acDetailInline));
    bf_str_copy(pstO->acStatus, sizeof(pstO->acStatus), pcSt);
    pstO->i64CreatedMs = pstT->i64CreatedMs;
    pstO->i64ExpireMs = pstT->i64ExpireMs;
  }
  *pu32CountOut = u32Cnt;
  return DM_OK;
}
