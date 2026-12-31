/**
 ******************************************************************************
 * @file    bf_svc_sec.c
 * @brief   M4 审批与安全服务主入口（5 张 sec_* 独占表迁移、重启待办恢复、
 *          多端并发 CAS 单赢者抢答与 DB 侧越权兜底复核）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sec"

#include "bf_svc_sec_priv.h"
#include "../push/bf_svc_push.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/json.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

bf_sec_mgr_st g_stSecMgr;

#define BF_SEC_TOPIC_TODO 8u

void sec__emit_todo_push_ex(dm_in const char *pcEvent, dm_in const char *pcTodoID,
                            dm_in const char *pcKind, dm_in const char *pcStatus,
                            dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                            dm_in const char *pcTitle, dm_in const char *pcAction,
                            dm_in bool_t bRemoteOrigin)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstRoot = NULL;
  char *pcJson = NULL;
  size_t uLen = 0u;

  if (NULL == pstDoc)
  {
    return;
  }
  pstRoot = dm_json_mut_obj(pstDoc);
  if (NULL != pstRoot)
  {
    dm_json_mut_set_root(pstDoc, pstRoot);
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "event", (NULL != pcEvent) ? pcEvent : "");
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "todo_id", (NULL != pcTodoID) ? pcTodoID : "");
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "kind", (NULL != pcKind) ? pcKind : "");
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "status", (NULL != pcStatus) ? pcStatus : "");
    (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "proj_id", i64ProjID);
    (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "conv_id", i64ConvID);
    (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "bot_id", i64BotID);
    (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "title", (NULL != pcTitle) ? pcTitle : "");
    if ((NULL != pcStatus) && (0 == strcmp(pcStatus, "pending")) && (NULL != pcTodoID))
    {
      const bf_sec_todo_slot_st *pstT = sec__todo_find(pcTodoID);
      if ((NULL != pstT) && (BF_SEC_TODO_SECURE_INPUT != pstT->eKind))
      {
        const char *pcDet = sec__slot_detail_get(pstT->pcDetailHeap, pstT->acDetailInline);
        if ('\0' != pcDet[0])
        {
          (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "detail_json", pcDet);
        }
      }
    }
    if ((NULL != pcAction) && ('\0' != pcAction[0]))
    {
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "action", pcAction);
    }
    pcJson = dm_json_write(pstDoc, &uLen);
    if ((NULL != pcJson) && (uLen > 0u))
    {
      if (DM_TRUE == bRemoteOrigin)
      {
        (void)push_emit_remote(BF_SEC_TOPIC_TODO, pcEvent, pcJson, (uint32)uLen);
      }
      else
      {
        (void)push_emit(BF_SEC_TOPIC_TODO, pcEvent, pcJson, (uint32)uLen);
      }
      dm_json_free(pcJson);
    }
  }
  dm_json_mut_free(pstDoc);
}

void sec__emit_todo_push(dm_in const char *pcEvent, dm_in const char *pcTodoID,
                         dm_in const char *pcKind, dm_in const char *pcStatus,
                         dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                         dm_in const char *pcTitle, dm_in const char *pcAction)
{
  sec__emit_todo_push_ex(pcEvent, pcTodoID, pcKind, pcStatus, i64ProjID, i64ConvID, i64BotID,
                         pcTitle, pcAction, DM_FALSE);
}

#include "bf_svc_sec_ddl_inc.h"

/* ======================== 通用基础工具 ======================== */

const bf_svc_sec_hooks_st *sec__hooks_get(void)
{
  return &g_stSecMgr.stHooks;
}

bool_t sec__is_inited(void)
{
  return g_stSecMgr.bInited;
}

const char *sec__local_device_id(void)
{
  return ('\0' != g_stSecMgr.acLocalDeviceID[0]) ? g_stSecMgr.acLocalDeviceID : "local";
}

void bf_svc_sec_set_local_device_id(dm_in const char *pcLocalDeviceID)
{
  if ((NULL != pcLocalDeviceID) && ('\0' != pcLocalDeviceID[0]))
  {
    bf_str_copy(g_stSecMgr.acLocalDeviceID, sizeof(g_stSecMgr.acLocalDeviceID), pcLocalDeviceID);
  }
  else
  {
    g_stSecMgr.acLocalDeviceID[0] = '\0';
  }
}

static const char *sec__todo_kind_str(dm_in bf_sec_todo_kind_et eKind)
{
  switch (eKind)
  {
  case BF_SEC_TODO_ACP_PERM:
    return "acp_perm";
  case BF_SEC_TODO_MCP_TOOL:
    return "mcp_tool";
  case BF_SEC_TODO_ELICITATION:
    return "elicitation";
  case BF_SEC_TODO_TAKEOVER:
    return "takeover";
  case BF_SEC_TODO_SECURE_INPUT:
    return "secure_input";
  case BF_SEC_TODO_TASK_DECISION:
    return "task_decision";
  case BF_SEC_TODO_VAULT_GRANT:
    return "vault_grant_card";
  default:
    return "acp_perm";
  }
}

const char *sec__slot_kind_str(dm_in const bf_sec_todo_slot_st *pstT)
{
  if ((NULL != pstT) && ('\0' != pstT->acKind[0]))
    return pstT->acKind;
  return (NULL != pstT) ? sec__todo_kind_str(pstT->eKind) : "acp_perm";
}

bf_sec_todo_kind_et sec__todo_kind_parse(dm_in const char *pcKind)
{
  if ((NULL == pcKind) || ('\0' == pcKind[0]) || (0 == strcmp(pcKind, "acp_perm")))
    return BF_SEC_TODO_ACP_PERM;
  if (0 == strcmp(pcKind, "mcp_tool"))
    return BF_SEC_TODO_MCP_TOOL;
  if (0 == strcmp(pcKind, "elicitation"))
    return BF_SEC_TODO_ELICITATION;
  if (0 == strcmp(pcKind, "takeover"))
    return BF_SEC_TODO_TAKEOVER;
  if (0 == strcmp(pcKind, "secure_input"))
    return BF_SEC_TODO_SECURE_INPUT;
  if (0 == strcmp(pcKind, "task_decision"))
    return BF_SEC_TODO_TASK_DECISION;
  if (0 == strcmp(pcKind, "vault_grant_card"))
    return BF_SEC_TODO_VAULT_GRANT;
  return BF_SEC_TODO_ELICITATION;
}

const char *sec__todo_state_str(dm_in bf_sec_todo_st_et eState)
{
  switch (eState)
  {
  case BF_SEC_TODO_ST_PENDING:
    return "pending";
  case BF_SEC_TODO_ST_ANSWERED:
    return "answered";
  case BF_SEC_TODO_ST_CANCELLED:
    return "cancelled";
  case BF_SEC_TODO_ST_EXPIRED:
    return "expired";
  default:
    return "";
  }
}

bf_sec_todo_slot_st *sec__todo_find(dm_in const char *pcTodoID)
{
  uint32 u32I = 0u;

  if ((NULL == pcTodoID) || ('\0' == pcTodoID[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_SEC_TODO_MAX; u32I++)
  {
    bf_sec_todo_slot_st *pstT = &g_stSecMgr.astTodos[u32I];
    if ((BF_SEC_TODO_ST_EMPTY != pstT->eState) && (0 == strcmp(pstT->acTodoID, pcTodoID)))
    {
      return pstT;
    }
  }
  return NULL;
}

/* 启动恢复全部 sec_grant、sec_delegate_rule 与 pending 待办并重算 stNorm（P0-3） */
static int sec__load_caches_db(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Loaded = 0u;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb, "SELECT proj_id, bot_id, tool_or_cmd, pattern FROM sec_grant;", &pstStmt);
  if (DM_OK == iRc)
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
    {
      sec__grant_cache_upsert(dm_db_col_int64(pstStmt, 0), dm_db_col_int64(pstStmt, 1),
                              dm_db_col_text(pstStmt, 2), dm_db_col_text(pstStmt, 3));
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  iRc = dm_db_prep(pstDb, "SELECT proj_id, bot_id, scope_mask, enabled FROM sec_delegate_rule;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    while (DM_DB_ROW == dm_db_step(pstStmt))
    {
      sec__delegate_cache_upsert(dm_db_col_int64(pstStmt, 0), dm_db_col_int64(pstStmt, 1),
                                 (uint32)dm_db_col_int(pstStmt, 2),
                                 (0 != dm_db_col_int(pstStmt, 3)) ? DM_TRUE : DM_FALSE);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  iRc = dm_db_prep(
      pstDb,
      "SELECT todo_id, kind, proj_id, conv_id, bot_id, turn_id, scope_pattern, created_ms, "
      "title, options_json, origin_device_id, turn_uid "
      "FROM sec_gate_pending WHERE status='pending' ORDER BY created_ms ASC;",
      &pstStmt);
  if (DM_OK == iRc)
  {
    while ((u32Loaded < BF_SEC_TODO_MAX) && (DM_DB_ROW == dm_db_step(pstStmt)))
    {
      bf_sec_todo_slot_st *pstSlot = &g_stSecMgr.astTodos[u32Loaded++];
      const char *pcId = dm_db_col_text(pstStmt, 0);
      const char *pcKind = dm_db_col_text(pstStmt, 1);
      const char *pcRaw = dm_db_col_text(pstStmt, 6);
      const char *pcTitle = dm_db_col_text(pstStmt, 8);
      const char *pcOpts = dm_db_col_text(pstStmt, 9);
      const char *pcOrig = dm_db_col_text(pstStmt, 10);
      const char *pcTurnUid = dm_db_col_text(pstStmt, 11);

      memset(pstSlot, 0, sizeof(*pstSlot));
      pstSlot->eState = BF_SEC_TODO_ST_PENDING;
      pstSlot->eKind = sec__todo_kind_parse(pcKind);
      bf_str_copy(pstSlot->acKind, sizeof(pstSlot->acKind),
                  ((NULL != pcKind) && ('\0' != pcKind[0])) ? pcKind : "acp_perm");
      pstSlot->i64ProjID = dm_db_col_int64(pstStmt, 2);
      pstSlot->i64ConvID = dm_db_col_int64(pstStmt, 3);
      pstSlot->i64BotID = dm_db_col_int64(pstStmt, 4);
      pstSlot->i64TurnID = dm_db_col_int64(pstStmt, 5);
      bf_str_copy(pstSlot->acTurnUID, sizeof(pstSlot->acTurnUID),
                  (NULL != pcTurnUid) ? pcTurnUid : "");
      pstSlot->i64CreatedMs = dm_db_col_int64(pstStmt, 7);
      pstSlot->i64ExpireMs =
          (BF_SEC_TODO_SECURE_INPUT == pstSlot->eKind)
              ? (pstSlot->i64CreatedMs + BF_SEC_TICKET_TTL_MS)
              : ((BF_SEC_TODO_VAULT_GRANT == pstSlot->eKind)
                     ? (pstSlot->i64CreatedMs + (int64)BF_VAULT_APPROVAL_TIMEOUT_MS)
                     : (pstSlot->i64CreatedMs + BF_SEC_GENERAL_TODO_TTL_MS));
      bf_str_copy(pstSlot->acTodoID, sizeof(pstSlot->acTodoID), pcId);
      bf_str_copy(pstSlot->acTitle, sizeof(pstSlot->acTitle), pcTitle);
      sec__slot_detail_set(&pstSlot->pcDetailHeap, pstSlot->acDetailInline,
                           sizeof(pstSlot->acDetailInline), pcOpts);
      bf_str_copy(pstSlot->acScopeRaw, sizeof(pstSlot->acScopeRaw), pcRaw);
      bf_str_copy(pstSlot->acOriginDeviceID, sizeof(pstSlot->acOriginDeviceID),
                  ((NULL != pcOrig) && ('\0' != pcOrig[0])) ? pcOrig : "local");
      if ((NULL != pcRaw) && ('\0' != pcRaw[0]))
      {
        (void)gate_scope_normalize(pcRaw, &pstSlot->stNorm);
      }
    }
    dm_db_finalize(pstStmt);
  }
  return DM_OK;
}

/* ======================== 生命周期管理 ======================== */

int bf_svc_sec_init(dm_in const bf_svc_sec_hooks_st *pstHooks)
{
  dm_db_st *pstDb = NULL;
  bool_t bIsolated = DM_FALSE;
  char acEnv[32];
  size_t uEnvLen = sizeof(acEnv);
  int iRc = DM_OK;

  if (DM_TRUE == g_stSecMgr.bInited)
  {
    return DM_OK;
  }
  for (uint32 u32I = 0u; u32I < BF_SEC_TODO_MAX; u32I++)
  {
    sec__free_str(&g_stSecMgr.astTodos[u32I].pcDetailHeap);
  }
  memset(&g_stSecMgr, 0, sizeof(g_stSecMgr));
  sec__expire_reset();
  sec__policy_init();

  if (NULL != pstHooks)
  {
    g_stSecMgr.stHooks = *pstHooks;
    if (NULL != pstHooks->pcDataDir)
    {
      bf_str_copy(g_stSecMgr.acDataDir, sizeof(g_stSecMgr.acDataDir), pstHooks->pcDataDir);
      g_stSecMgr.stHooks.pcDataDir = g_stSecMgr.acDataDir;
    }
    bIsolated = pstHooks->bIsolatedSecrets;
  }

  memset(acEnv, 0, sizeof(acEnv));
  if ((DM_OK == dm_os_getenv("BOTFLOW_NO_NMH_POINTER", acEnv, &uEnvLen)) &&
      (0 == strcmp(acEnv, "1")))
  {
    bIsolated = DM_TRUE;
  }

  pstDb = dm_db_init_handle();
  if (NULL != pstDb)
  {
    iRc = dm_db_migrate(pstDb, "svc_gate", g_apcSecMigSqls, (uint32)ARRAY_SIZE(g_apcSecMigSqls));
    if (DM_OK != iRc)
    {
      BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "SEC_DB_MIGRATE_FAIL", .i32Rc = iRc}), NULL);
      return iRc;
    }
    sec__sync_prune_orphan_nonpending_db(pstDb);
    (void)sec__load_caches_db(pstDb);
  }

  iRc = sec__vault_init(g_stSecMgr.acDataDir, bIsolated);
  if (DM_OK != iRc)
  {
    bf_svc_sec_fini();
    return iRc;
  }
  (void)gate_vault_run_sweep_orphan_tmp(g_stSecMgr.acDataDir);
  iRc = sec__vault_grant_init(pstDb);
  if (DM_OK != iRc)
  {
    bf_svc_sec_fini();
    return iRc;
  }
  sec__vault_card_init();

  g_stSecMgr.bInited = DM_TRUE;
  sec__sync_register();
  return DM_OK;
}

void bf_svc_sec_fini(void)
{
  uint32 u32I = 0u;

  sec__sync_fini();
  sec__expire_reset();
  sec__vault_card_fini();
  sec__vault_grant_fini();
  sec__vault_fini();
  sec__policy_fini();
  for (u32I = 0u; u32I < BF_SEC_TODO_MAX; u32I++)
  {
    sec__free_str(&g_stSecMgr.astTodos[u32I].pcDetailHeap);
  }
  memset(&g_stSecMgr, 0, sizeof(g_stSecMgr));
}

/* ======================== 审批待办开启与并发 CAS 抢答 ======================== */

typedef struct sec_todo_open_job
{
  char acTodoID[BF_SEC_ID_CAP];
  char acKind[32];
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  char acTitle[256];
  char acScope[128];
  char acScopeRaw[BF_SEC_STR_CAP];
  char acOptionsJson[BF_SEC_OPT_CAP];
  char acOriginDev[64];
  char acTurnUID[128];
  int64 i64NowMs;
} sec_todo_open_job_st;

static int sec__todo_open_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sec_todo_open_job_st *pstJ = (sec_todo_open_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO sec_gate_pending("
      "todo_id, kind, status, proj_id, conv_id, bot_id, turn_id, title, scope, scope_pattern,"
      "options_json, origin_device_id, created_ms, updated_ms, turn_uid) "
      "VALUES(?1, ?2, 'pending', ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?12, ?13);",
      &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->acTodoID, -1);
    (void)dm_db_bind_text(pstStmt, 2, pstJ->acKind, -1);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64BotID);
    (void)dm_db_bind_int64(pstStmt, 6, pstJ->i64TurnID);
    (void)dm_db_bind_text(pstStmt, 7, pstJ->acTitle, -1);
    (void)dm_db_bind_text(pstStmt, 8, pstJ->acScope, -1);
    (void)dm_db_bind_text(pstStmt, 9, pstJ->acScopeRaw, -1);
    (void)dm_db_bind_text(pstStmt, 10, pstJ->acOptionsJson, -1);
    (void)dm_db_bind_text(pstStmt, 11, pstJ->acOriginDev, -1);
    (void)dm_db_bind_int64(pstStmt, 12, pstJ->i64NowMs);
    (void)dm_db_bind_text(pstStmt, 13, pstJ->acTurnUID, -1);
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

static void sec__todo_open_done(dm_in int iRc, dm_io void *pvUser)
{
  sec_todo_open_job_st *pstJ = (sec_todo_open_job_st *)pvUser;

  if (DM_OK != iRc)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "SEC_PENDING_INSERT_FAIL", .i32Rc = iRc}), "todo=%s",
                pstJ->acTodoID);
  }
  else
  {
    sec__emit_todo_push("todo_opened", pstJ->acTodoID, pstJ->acKind, "pending", pstJ->i64ProjID,
                        pstJ->i64ConvID, pstJ->i64BotID, pstJ->acTitle, "");
  }
  dm_free_tag(pstJ);
}

int gate_todo_open(dm_in const bf_sec_todo_req_st *pstReq, dm_out char *pcTodoID, dm_in size_t uCap)
{
  uint32 u32I = 0u;
  int32 i32Slot = -1;
  uint8 au8Rand[8];
  char acRandHex[17];
  bf_sec_todo_slot_st *pstSlot = NULL;
  sec_todo_open_job_st *pstJob = NULL;
  const char *pcEffKind = NULL;
  bf_sec_todo_kind_et eEffKind = BF_SEC_TODO_ACP_PERM;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  if ((NULL == pstReq) || (NULL == pcTodoID) || (uCap < 32u))
    return DM_INVALID;
  if ((NULL != pstReq->pcKindStr) && ('\0' != pstReq->pcKindStr[0]))
  {
    pcEffKind = pstReq->pcKindStr;
    eEffKind = sec__todo_kind_parse(pcEffKind);
  }
  else
  {
    eEffKind = pstReq->eKind;
    pcEffKind = sec__todo_kind_str(eEffKind);
  }
  for (u32I = 0u; u32I < BF_SEC_TODO_MAX; u32I++)
  {
    if (BF_SEC_TODO_ST_EMPTY == g_stSecMgr.astTodos[u32I].eState)
    {
      i32Slot = (int32)u32I;
      break;
    }
  }
  if (i32Slot < 0)
  {
    for (u32I = 0u; u32I < BF_SEC_TODO_MAX; u32I++)
    {
      if (BF_SEC_TODO_ST_PENDING != g_stSecMgr.astTodos[u32I].eState)
      {
        i32Slot = (int32)u32I;
        break;
      }
    }
  }
  if (i32Slot < 0)
  {
    return DM_BUSY;
  }

  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  sec__bytes_to_hex(au8Rand, sizeof(au8Rand), acRandHex);
  g_stSecMgr.u64TodoSeq++;

  pstSlot = &g_stSecMgr.astTodos[i32Slot];
  sec__free_str(&pstSlot->pcDetailHeap);
  memset(pstSlot, 0, sizeof(*pstSlot));
  pstSlot->eState = BF_SEC_TODO_ST_PENDING;
  pstSlot->eKind = eEffKind;
  bf_str_copy(pstSlot->acKind, sizeof(pstSlot->acKind), pcEffKind);
  pstSlot->i64ProjID = pstReq->i64ProjID;
  pstSlot->i64ConvID = pstReq->i64ConvID;
  pstSlot->i64BotID = pstReq->i64BotID;
  pstSlot->i64TurnID = pstReq->i64TurnID;
  if ((NULL != pstReq->pcTurnUID) && ('\0' != pstReq->pcTurnUID[0]))
  {
    bf_str_copy(pstSlot->acTurnUID, sizeof(pstSlot->acTurnUID), pstReq->pcTurnUID);
  }
  pstSlot->u32ReplyLinkID = pstReq->u32ReplyLinkID;
  pstSlot->i64CreatedMs = i64Now;
  if (BF_SEC_TODO_SECURE_INPUT == eEffKind)
  {
    pstSlot->i64ExpireMs = i64Now + BF_SEC_TICKET_TTL_MS;
  }
  else if (BF_SEC_TODO_VAULT_GRANT == eEffKind)
  {
    pstSlot->i64ExpireMs = i64Now + (int64)BF_VAULT_APPROVAL_TIMEOUT_MS;
  }
  else
  {
    pstSlot->i64ExpireMs = i64Now + BF_SEC_GENERAL_TODO_TTL_MS;
  }
  (void)snprintf(pstSlot->acTodoID, sizeof(pstSlot->acTodoID), "todo_%llu_%s",
                 (unsigned long long)g_stSecMgr.u64TodoSeq, acRandHex);
  bf_str_copy(pstSlot->acTitle, sizeof(pstSlot->acTitle), pstReq->pcTitle);
  sec__slot_detail_set(&pstSlot->pcDetailHeap, pstSlot->acDetailInline,
                       sizeof(pstSlot->acDetailInline), pstReq->pcOptionsJson);
  bf_str_copy(pstSlot->acScopeRaw, sizeof(pstSlot->acScopeRaw), pstReq->pcScopePattern);
  {
    const char *pcOrigDev = pstReq->pcOriginDeviceID;
    if ((NULL == pcOrigDev) || ('\0' == pcOrigDev[0]) || (0 == strcmp(pcOrigDev, "local")))
    {
      pcOrigDev = sec__local_device_id();
    }
    bf_str_copy(pstSlot->acOriginDeviceID, sizeof(pstSlot->acOriginDeviceID), pcOrigDev);
  }
  if ((NULL != pstReq->pcScopePattern) && ('\0' != pstReq->pcScopePattern[0]))
  {
    (void)gate_scope_normalize(pstReq->pcScopePattern, &pstSlot->stNorm);
  }
  bf_str_copy(pcTodoID, uCap, pstSlot->acTodoID);

  pstJob = (sec_todo_open_job_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJob)
  {
    sec__free_str(&pstSlot->pcDetailHeap);
    pstSlot->eState = BF_SEC_TODO_ST_EMPTY;
    return DM_ALLOC;
  }
  bf_str_copy(pstJob->acTodoID, sizeof(pstJob->acTodoID), pstSlot->acTodoID);
  bf_str_copy(pstJob->acKind, sizeof(pstJob->acKind), pstSlot->acKind);
  pstJob->i64ProjID = pstReq->i64ProjID;
  pstJob->i64ConvID = pstReq->i64ConvID;
  pstJob->i64BotID = pstReq->i64BotID;
  pstJob->i64TurnID = pstReq->i64TurnID;
  bf_str_copy(pstJob->acTitle, sizeof(pstJob->acTitle), pstReq->pcTitle);
  bf_str_copy(pstJob->acScope, sizeof(pstJob->acScope), pstSlot->stNorm.acTool);
  /* 持久化原始命令串，重启恢复时可精确重算 stNorm 与 bDangerous */
  bf_str_copy(pstJob->acScopeRaw, sizeof(pstJob->acScopeRaw), pstSlot->acScopeRaw);
  bf_str_copy(pstJob->acOptionsJson, sizeof(pstJob->acOptionsJson),
              (NULL != pstReq->pcOptionsJson) ? pstReq->pcOptionsJson : "{}");
  bf_str_copy(pstJob->acOriginDev, sizeof(pstJob->acOriginDev), pstSlot->acOriginDeviceID);
  bf_str_copy(pstJob->acTurnUID, sizeof(pstJob->acTurnUID), pstSlot->acTurnUID);
  pstJob->i64NowMs = i64Now;

  iRc = dm_db_submit(sec__todo_open_job, sec__todo_open_done, pstJob);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJob);
    if (DM_LINK_ERR_STATE != iRc)
    {
      sec__free_str(&pstSlot->pcDetailHeap);
      pstSlot->eState = BF_SEC_TODO_ST_EMPTY;
      return iRc;
    }
    sec__emit_todo_push("todo_opened", pstSlot->acTodoID, pstSlot->acKind, "pending",
                        pstSlot->i64ProjID, pstSlot->i64ConvID, pstSlot->i64BotID, pstSlot->acTitle,
                        "");
  }
  if (NULL != g_stSecMgr.stHooks.pfSyncNotify)
  {
    (void)g_stSecMgr.stHooks.pfSyncNotify("sec_gate_pending", pstSlot->acTodoID, NULL,
                                          g_stSecMgr.stHooks.pvUser);
  }
  return DM_OK;
}

typedef struct sec_cas_job
{
  char acTodoID[BF_SEC_ID_CAP];
  char acStatus[24];
  char acAction[24];
  char acAnswerJson[BF_SEC_OPT_CAP];
  char acRefID[65];
  char acNote[256];
  char acKind[32];
  char acActorType[24];
  char acActorID[32];
  char acTool[128];
  char acPattern[128];
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64TurnID;
  int64 i64ActorBotID;
  uint32 u32ReplyLinkID;
  int64 i64NowMs;
  bool_t bIsHuman;
  bool_t bIsAlways;
  bool_t bInsertGrant;
  bool_t bVerifyInDb;
  bool_t bInternalCancel;
  bf_sec_cas_done_cb pfUserDone;
  void *pvUser;
} sec_cas_job_st;

/* 缺失内存槽时在 DB 事务内复核黑名单与代审批权限（P0-3 严禁绕过） */
static int sec__verify_in_db(dm_in dm_db_st *pstDb, dm_io sec_cas_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  char acDbStatus[24];
  char acDbKind[32];
  char acDbScopeRaw[BF_SEC_STR_CAP];
  bf_sec_todo_kind_et eKind = BF_SEC_TODO_ACP_PERM;
  bf_sec_scope_norm_st stNorm;
  int iRc = DM_OK;

  memset(acDbStatus, 0, sizeof(acDbStatus));
  memset(acDbKind, 0, sizeof(acDbKind));
  memset(acDbScopeRaw, 0, sizeof(acDbScopeRaw));
  memset(&stNorm, 0, sizeof(stNorm));

  iRc = dm_db_prep(pstDb,
                   "SELECT status, kind, proj_id, bot_id, turn_id, scope_pattern "
                   "FROM sec_gate_pending WHERE todo_id=?1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->acTodoID, -1);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    return (DM_OK == iRc) ? BF_SEC_E_TODO_GONE : iRc;
  }
  bf_str_copy(acDbStatus, sizeof(acDbStatus), dm_db_col_text(pstStmt, 0));
  bf_str_copy(acDbKind, sizeof(acDbKind), dm_db_col_text(pstStmt, 1));
  pstJ->i64ProjID = dm_db_col_int64(pstStmt, 2);
  pstJ->i64BotID = dm_db_col_int64(pstStmt, 3);
  pstJ->i64TurnID = dm_db_col_int64(pstStmt, 4);
  bf_str_copy(acDbScopeRaw, sizeof(acDbScopeRaw), dm_db_col_text(pstStmt, 5));
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if (0 == strcmp(acDbStatus, "expired"))
  {
    return BF_SEC_E_TICKET_USED;
  }
  if (0 != strcmp(acDbStatus, "pending"))
  {
    return BF_SEC_E_TODO_GONE;
  }

  bf_str_copy(pstJ->acKind, sizeof(pstJ->acKind), acDbKind);
  eKind = sec__todo_kind_parse(acDbKind);
  if ('\0' != acDbScopeRaw[0])
  {
    (void)gate_scope_normalize(acDbScopeRaw, &stNorm);
  }
  if ((DM_TRUE == pstJ->bIsAlways) && (DM_TRUE == stNorm.bDangerous))
  {
    return BF_SEC_E_DANGEROUS_ALWAYS;
  }
  if ((BF_SEC_TODO_VAULT_GRANT == eKind) && (DM_FALSE == pstJ->bInternalCancel))
  {
    if ((DM_FALSE == pstJ->bIsHuman) || (pstJ->i64ActorBotID > 0))
    {
      return DM_PERM;
    }
    if ((0 != strcmp(pstJ->acAction, "allow_30m")) && (0 != strcmp(pstJ->acAction, "approve")) &&
        (0 != strcmp(pstJ->acAction, "allow_once")) && (0 != strcmp(pstJ->acAction, "allow_bot")) &&
        (0 != strcmp(pstJ->acAction, "deny")))
    {
      return DM_INVALID;
    }
  }
  if (DM_FALSE == pstJ->bIsHuman)
  {
    uint32 u32Mask = 0u;
    bool_t bEn = DM_FALSE;
    int iDelErr = DM_PERM;
    if (0 == strcmp(stNorm.acTool, "admin_op"))
      return DM_PERM;
    iRc = dm_db_prep(
        pstDb, "SELECT scope_mask, enabled FROM sec_delegate_rule WHERE proj_id=?1 AND bot_id=?2;",
        &pstStmt);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ActorBotID);
    iRc = dm_db_step(pstStmt);
    if (DM_DB_ROW == iRc)
    {
      u32Mask = (uint32)dm_db_col_int(pstStmt, 0);
      bEn = (0 != dm_db_col_int(pstStmt, 1)) ? DM_TRUE : DM_FALSE;
    }
    dm_db_finalize(pstStmt);
    if (DM_DB_ROW != iRc)
    {
      return DM_PERM;
    }
    if (DM_FALSE == sec__delegate_check_mask(u32Mask, bEn, eKind, pstJ->bIsAlways, &iDelErr))
    {
      return iDelErr;
    }
  }

  if ((DM_TRUE == pstJ->bIsAlways) && (DM_FALSE == stNorm.bDangerous) && ('\0' != stNorm.acTool[0]))
  {
    pstJ->bInsertGrant = DM_TRUE;
    bf_str_copy(pstJ->acTool, sizeof(pstJ->acTool), stNorm.acTool);
    bf_str_copy(pstJ->acPattern, sizeof(pstJ->acPattern), stNorm.acPattern);
  }
  return DM_OK;
}

static int sec__todo_answer_cas_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sec_cas_job_st *pstJ = (sec_cas_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == pstJ->bVerifyInDb)
  {
    iRc = sec__verify_in_db(pstDb, pstJ);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
  }

  iRc = dm_db_prep(pstDb,
                   "UPDATE sec_gate_pending "
                   "SET status=?1, action=?2, answer_json=?3, ref_id=?4, note=?5, actor_bot_id=?6, "
                   "version=version+1, updated_ms=?7 "
                   "WHERE todo_id=?8 AND status='pending';",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstJ->acStatus, -1);
  (void)dm_db_bind_text(pstStmt, 2, pstJ->acAction, -1);
  (void)dm_db_bind_text(pstStmt, 3, pstJ->acAnswerJson, -1);
  (void)dm_db_bind_text(pstStmt, 4, pstJ->acRefID, -1);
  (void)dm_db_bind_text(pstStmt, 5, pstJ->acNote, -1);
  (void)dm_db_bind_int64(pstStmt, 6, pstJ->i64ActorBotID);
  (void)dm_db_bind_int64(pstStmt, 7, pstJ->i64NowMs);
  (void)dm_db_bind_text(pstStmt, 8, pstJ->acTodoID, -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if ((DM_OK != iRc) || (1 != dm_db_changes(pstDb)))
  {
    dm_db_rollback(pstDb);
    return (DM_OK != iRc) ? iRc : BF_SEC_E_TODO_GONE;
  }

  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO sec_audit_log("
      "proj_id, bot_id, turn_id, kind, action, actor_type, actor_id, summary, note, created_ms) "
      "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10);",
      &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64TurnID);
    (void)dm_db_bind_text(pstStmt, 4, pstJ->acKind, -1);
    (void)dm_db_bind_text(pstStmt, 5, pstJ->acAction, -1);
    (void)dm_db_bind_text(pstStmt, 6, pstJ->acActorType, -1);
    (void)dm_db_bind_text(pstStmt, 7, pstJ->acActorID, -1);
    (void)dm_db_bind_text(pstStmt, 8, pstJ->acTodoID, -1);
    (void)dm_db_bind_text(pstStmt, 9, pstJ->acNote, -1);
    (void)dm_db_bind_int64(pstStmt, 10, pstJ->i64NowMs);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bInsertGrant) && ('\0' != pstJ->acTool[0]))
  {
    iRc = dm_db_prep(
        pstDb,
        "INSERT OR IGNORE INTO sec_grant(proj_id, bot_id, tool_or_cmd, pattern, created_ms) "
        "VALUES(?1, ?2, ?3, ?4, ?5);",
        &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acTool, -1);
      (void)dm_db_bind_text(pstStmt, 4, pstJ->acPattern, -1);
      (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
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

static void sec__todo_answer_cas_done(dm_in int iRc, dm_io void *pvUser)
{
  sec_cas_job_st *pstJ = (sec_cas_job_st *)pvUser;

  /* 仅当 DB CAS 确认 changes()==1 成功提交后才更新内存状态与 sec_grant 缓存（P1-3） */
  if (DM_OK == iRc)
  {
    bf_sec_todo_slot_st *pstSlot = sec__todo_find(pstJ->acTodoID);
    if (NULL != pstSlot)
    {
      pstSlot->eState = (0 == strcmp(pstJ->acStatus, "cancelled")) ? BF_SEC_TODO_ST_CANCELLED
                                                                   : BF_SEC_TODO_ST_ANSWERED;
    }
    if ((DM_TRUE == pstJ->bInsertGrant) && ('\0' != pstJ->acTool[0]))
    {
      sec__grant_cache_upsert(pstJ->i64ProjID, pstJ->i64BotID, pstJ->acTool, pstJ->acPattern);
    }
    sec__emit_todo_push("todo_answered", pstJ->acTodoID, pstJ->acKind, pstJ->acStatus,
                        pstJ->i64ProjID, (NULL != pstSlot) ? pstSlot->i64ConvID : 0, pstJ->i64BotID,
                        (NULL != pstSlot) ? pstSlot->acTitle : "", pstJ->acAction);
    if ((0 == strcmp(pstJ->acKind, "vault_grant_card")) ||
        (BF_SEC_REPLY_LINK_MCP_VAULT_CARD == pstJ->u32ReplyLinkID))
    {
      gate_vault_card_on_answered(pstJ->acTodoID, pstJ->acAction);
    }
    if (NULL != g_stSecMgr.stHooks.pfTodoReply)
    {
      g_stSecMgr.stHooks.pfTodoReply(pstJ->u32ReplyLinkID, pstJ->acTodoID, pstJ->acAction,
                                     pstJ->acAnswerJson, g_stSecMgr.stHooks.pvUser);
    }
    if (NULL != g_stSecMgr.stHooks.pfSyncNotify)
    {
      (void)g_stSecMgr.stHooks.pfSyncNotify("sec_gate_pending", pstJ->acTodoID, NULL,
                                            g_stSecMgr.stHooks.pvUser);
    }
  }
  if (NULL != pstJ->pfUserDone)
  {
    pstJ->pfUserDone(iRc, pstJ->acTodoID, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

static int sec__validate_answer(dm_in const bf_sec_todo_cas_ans_st *pstAns,
                                dm_in const bf_sec_todo_slot_st *pstSlot,
                                dm_out bool_t *pbIsAlwaysOut)
{
  bool_t bIsAlways = DM_FALSE;
  int iDelErr = DM_PERM;

  if ((NULL == pstAns) || (NULL == pstAns->pcTodoID) || ('\0' == pstAns->pcTodoID[0]) ||
      (NULL == pstAns->pcAction) || ('\0' == pstAns->pcAction[0]))
  {
    return DM_INVALID;
  }
  bIsAlways = (0 == strcmp(pstAns->pcAction, "allow_always")) ? DM_TRUE : DM_FALSE;
  if (NULL != pbIsAlwaysOut)
  {
    *pbIsAlwaysOut = bIsAlways;
  }
  if (NULL != pstSlot)
  {
    if (BF_SEC_TODO_ST_EXPIRED == pstSlot->eState)
    {
      return BF_SEC_E_TICKET_USED;
    }
    if ((DM_TRUE == bIsAlways) && (DM_TRUE == pstSlot->stNorm.bDangerous))
    {
      return BF_SEC_E_DANGEROUS_ALWAYS;
    }
    if (BF_SEC_TODO_VAULT_GRANT == pstSlot->eKind)
    {
      if ((DM_FALSE == pstAns->bIsHuman) || (pstAns->i64ActorBotID > 0))
      {
        return DM_PERM;
      }
      if ((0 != strcmp(pstAns->pcAction, "allow_30m")) &&
          (0 != strcmp(pstAns->pcAction, "approve")) &&
          (0 != strcmp(pstAns->pcAction, "allow_once")) &&
          (0 != strcmp(pstAns->pcAction, "allow_bot")) && (0 != strcmp(pstAns->pcAction, "deny")))
      {
        return DM_INVALID;
      }
    }
    if ((DM_FALSE == pstAns->bIsHuman) &&
        ((BF_SEC_REPLY_LINK_MCP_ADMIN_OP == pstSlot->u32ReplyLinkID) ||
         (0 == strcmp(pstSlot->stNorm.acTool, "admin_op")) ||
         (DM_FALSE == sec__delegate_check(pstSlot->i64ProjID, pstAns->i64ActorBotID, pstSlot->eKind,
                                          bIsAlways, &iDelErr))))
    {
      return iDelErr;
    }
  }
  return DM_OK;
}

static sec_cas_job_st *sec__build_cas_job(dm_in const bf_sec_todo_cas_ans_st *pstAns,
                                          dm_in const bf_sec_todo_slot_st *pstSlot,
                                          dm_in bool_t bIsAlways, dm_in bf_sec_cas_done_cb pfDone,
                                          dm_io void *pvUser)
{
  sec_cas_job_st *pstJ = (sec_cas_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);

  if (NULL == pstJ)
  {
    return NULL;
  }
  bf_str_copy(pstJ->acTodoID, sizeof(pstJ->acTodoID), pstAns->pcTodoID);
  bf_str_copy(pstJ->acStatus, sizeof(pstJ->acStatus),
              (0 == strcmp(pstAns->pcAction, "cancel")) ? "cancelled" : "answered");
  bf_str_copy(pstJ->acAction, sizeof(pstJ->acAction), pstAns->pcAction);
  bf_str_copy(pstJ->acAnswerJson, sizeof(pstJ->acAnswerJson), pstAns->pcAnswerJson);
  bf_str_copy(pstJ->acRefID, sizeof(pstJ->acRefID), pstAns->pcRefID);
  bf_str_copy(pstJ->acNote, sizeof(pstJ->acNote), pstAns->pcNote);
  pstJ->bIsHuman = pstAns->bIsHuman;
  pstJ->bIsAlways = bIsAlways;
  pstJ->i64ActorBotID = (DM_TRUE == pstAns->bIsHuman) ? 0 : pstAns->i64ActorBotID;
  pstJ->i64NowMs = bf_now_utc_ms();
  pstJ->pfUserDone = pfDone;
  pstJ->pvUser = pvUser;

  if (DM_TRUE == pstAns->bIsHuman)
  {
    bf_str_copy(pstJ->acActorType, sizeof(pstJ->acActorType), "human");
    bf_str_copy(pstJ->acActorID, sizeof(pstJ->acActorID), "human");
  }
  else if (pstAns->i64ActorBotID > 0)
  {
    bf_str_copy(pstJ->acActorType, sizeof(pstJ->acActorType), "delegate_bot");
    (void)snprintf(pstJ->acActorID, sizeof(pstJ->acActorID), "%lld",
                   (long long)pstAns->i64ActorBotID);
  }
  else
  {
    bf_str_copy(pstJ->acActorType, sizeof(pstJ->acActorType), "system");
    bf_str_copy(pstJ->acActorID, sizeof(pstJ->acActorID), "system");
  }

  if (NULL != pstSlot)
  {
    pstJ->bVerifyInDb = DM_FALSE;
    pstJ->i64ProjID = pstSlot->i64ProjID;
    pstJ->i64BotID = pstSlot->i64BotID;
    pstJ->i64TurnID = pstSlot->i64TurnID;
    pstJ->u32ReplyLinkID = pstSlot->u32ReplyLinkID;
    bf_str_copy(pstJ->acKind, sizeof(pstJ->acKind), sec__slot_kind_str(pstSlot));
    if ((DM_TRUE == bIsAlways) && (DM_FALSE == pstSlot->stNorm.bDangerous))
    {
      pstJ->bInsertGrant = DM_TRUE;
      bf_str_copy(pstJ->acTool, sizeof(pstJ->acTool), pstSlot->stNorm.acTool);
      bf_str_copy(pstJ->acPattern, sizeof(pstJ->acPattern), pstSlot->stNorm.acPattern);
    }
  }
  else
  {
    /* 缺失内存槽强制在 DB 事务内查原行并复核黑名单与代审批权限（P0-3） */
    pstJ->bVerifyInDb = DM_TRUE;
    bf_str_copy(pstJ->acKind, sizeof(pstJ->acKind), "acp_perm");
  }
  return pstJ;
}

int gate_todo_answer_cas_async(dm_in const bf_sec_todo_cas_ans_st *pstAns,
                               dm_in bf_sec_cas_done_cb pfDone, dm_io void *pvUser)
{
  bf_sec_todo_slot_st *pstSlot = NULL;
  sec_cas_job_st *pstJob = NULL;
  bool_t bIsAlways = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstAns) || (NULL == pstAns->pcTodoID))
  {
    return DM_INVALID;
  }
  pstSlot = sec__todo_find(pstAns->pcTodoID);
  iRc = sec__validate_answer(pstAns, pstSlot, &bIsAlways);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  pstJob = sec__build_cas_job(pstAns, pstSlot, bIsAlways, pfDone, pvUser);
  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_submit(sec__todo_answer_cas_job, sec__todo_answer_cas_done, pstJob);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJob);
    return iRc;
  }
  return DM_OK;
}

int sec__todo_cancel_cas(dm_in const char *pcTodoID, dm_in const char *pcNote)
{
  bf_sec_todo_cas_ans_st stAns;
  bf_sec_todo_slot_st *pstSlot = NULL;
  sec_cas_job_st *pstJob = NULL;
  int iRc = DM_OK;

  if ((NULL == pcTodoID) || ('\0' == pcTodoID[0]))
  {
    return DM_INVALID;
  }
  pstSlot = sec__todo_find(pcTodoID);
  if (NULL == pstSlot)
  {
    return BF_SEC_E_TODO_GONE;
  }
  if (BF_SEC_TODO_ST_PENDING != pstSlot->eState)
  {
    return (BF_SEC_TODO_ST_EXPIRED == pstSlot->eState) ? BF_SEC_E_TICKET_USED : BF_SEC_E_TODO_GONE;
  }
  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = pcTodoID;
  stAns.pcAction = "cancel";
  stAns.pcNote = pcNote;
  stAns.bIsHuman = DM_TRUE;

  pstJob = sec__build_cas_job(&stAns, pstSlot, DM_FALSE, NULL, NULL);
  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  pstJob->bInternalCancel = DM_TRUE;
  iRc = dm_db_submit(sec__todo_answer_cas_job, sec__todo_answer_cas_done, pstJob);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJob);
    if (DM_LINK_ERR_STATE == iRc)
    {
      pstSlot->eState = BF_SEC_TODO_ST_CANCELLED;
      sec__emit_todo_push("todo_answered", pstSlot->acTodoID, sec__slot_kind_str(pstSlot),
                          "cancelled", pstSlot->i64ProjID, pstSlot->i64ConvID, pstSlot->i64BotID,
                          pstSlot->acTitle, "cancel");
      return DM_OK;
    }
    return iRc;
  }
  return DM_OK;
}

int gate_todo_answer_cas(dm_in const bf_sec_todo_cas_ans_st *pstAns)
{
  bf_sec_todo_slot_st *pstSlot = NULL;
  sec_cas_job_st *pstJob = NULL;
  bool_t bIsAlways = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstAns) || (NULL == pstAns->pcTodoID))
  {
    return DM_INVALID;
  }
  pstSlot = sec__todo_find(pstAns->pcTodoID);
  if (NULL == pstSlot)
  {
    return BF_SEC_E_TODO_GONE;
  }
  if (BF_SEC_TODO_ST_PENDING != pstSlot->eState)
  {
    return (BF_SEC_TODO_ST_EXPIRED == pstSlot->eState) ? BF_SEC_E_TICKET_USED : BF_SEC_E_TODO_GONE;
  }
  iRc = sec__validate_answer(pstAns, pstSlot, &bIsAlways);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  pstJob = sec__build_cas_job(pstAns, pstSlot, bIsAlways, NULL, NULL);
  if (NULL == pstJob)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_submit(sec__todo_answer_cas_job, sec__todo_answer_cas_done, pstJob);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJob);
    if (DM_LINK_ERR_STATE == iRc)
    {
      /* 仅无 DB 打开的纯内存模式直接落内存态，有 DB 时严格等 CAS 确认 */
      pstSlot->eState = (0 == strcmp(pstAns->pcAction, "cancel")) ? BF_SEC_TODO_ST_CANCELLED
                                                                  : BF_SEC_TODO_ST_ANSWERED;
      if ((DM_TRUE == bIsAlways) && (DM_FALSE == pstSlot->stNorm.bDangerous) &&
          ('\0' != pstSlot->stNorm.acTool[0]))
      {
        sec__grant_cache_upsert(pstSlot->i64ProjID, pstSlot->i64BotID, pstSlot->stNorm.acTool,
                                pstSlot->stNorm.acPattern);
      }
      if ((BF_SEC_TODO_VAULT_GRANT == pstSlot->eKind) ||
          (BF_SEC_REPLY_LINK_MCP_VAULT_CARD == pstSlot->u32ReplyLinkID))
      {
        gate_vault_card_on_answered(pstSlot->acTodoID, pstAns->pcAction);
      }
      return DM_OK;
    }
    return iRc;
  }
  return DM_OK;
}

typedef struct sec_audit_job
{
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64TurnID;
  char acKind[64];
  char acAction[64];
  char acActorType[32];
  char acActorID[64];
  char acSummary[256];
  char acNote[256];
  int64 i64CreatedMs;
} sec_audit_job_st;

static int sec__audit_insert_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sec_audit_job_st *pstJ = (sec_audit_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJ))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO sec_audit_log("
                   "proj_id, bot_id, turn_id, kind, action, actor_type, actor_id, "
                   "summary, note, created_ms) "
                   "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10);",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);
  (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64TurnID);
  (void)dm_db_bind_text(pstStmt, 4, pstJ->acKind, -1);
  (void)dm_db_bind_text(pstStmt, 5, pstJ->acAction, -1);
  (void)dm_db_bind_text(pstStmt, 6, pstJ->acActorType, -1);
  (void)dm_db_bind_text(pstStmt, 7, pstJ->acActorID, -1);
  (void)dm_db_bind_text(pstStmt, 8, pstJ->acSummary, -1);
  (void)dm_db_bind_text(pstStmt, 9, pstJ->acNote, -1);
  (void)dm_db_bind_int64(pstStmt, 10, pstJ->i64CreatedMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

static void sec__audit_insert_done(dm_in int iRc, dm_io void *pvUser)
{
  (void)iRc;
  if (NULL != pvUser)
  {
    dm_free_tag(pvUser);
  }
}

int gate_audit_record_ex(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64TurnID,
                         dm_in const char *pcKind, dm_in const char *pcAction,
                         dm_in const char *pcActorType, dm_in const char *pcActorID,
                         dm_in const char *pcSummary, dm_in const char *pcNote)
{
  sec_audit_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pcKind) || ('\0' == pcKind[0]) || (NULL == pcAction) || ('\0' == pcAction[0]))
  {
    return DM_INVALID;
  }
  pstJ = (sec_audit_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  pstJ->i64TurnID = i64TurnID;
  bf_str_copy(pstJ->acKind, sizeof(pstJ->acKind), pcKind);
  bf_str_copy(pstJ->acAction, sizeof(pstJ->acAction), pcAction);
  bf_str_copy(pstJ->acActorType, sizeof(pstJ->acActorType),
              ((NULL != pcActorType) && ('\0' != pcActorType[0])) ? pcActorType : "system");
  bf_str_copy(pstJ->acActorID, sizeof(pstJ->acActorID), (NULL != pcActorID) ? pcActorID : "");
  bf_str_copy(pstJ->acSummary, sizeof(pstJ->acSummary), (NULL != pcSummary) ? pcSummary : "");
  bf_str_copy(pstJ->acNote, sizeof(pstJ->acNote), (NULL != pcNote) ? pcNote : "");
  pstJ->i64CreatedMs = bf_now_utc_ms();

  iRc = dm_db_submit(sec__audit_insert_db_job, sec__audit_insert_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
    return (DM_LINK_ERR_STATE == iRc) ? DM_OK : iRc;
  }
  return DM_OK;
}
