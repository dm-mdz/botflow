/**
 ******************************************************************************
 * @file    bf_biz_chat_sync_org.c
 * @brief   B2 组织与记忆实体（role/group/bot/mem_global/mem_bot）
 *          M3 跨设备同步注册与 UID 跨机映射实现（严守 BF-ARCH-02 表独占边界）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.sync"

#include "bf_biz_chat_priv.h"
#include "bf_biz_chat_global_rules.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/json.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* BF-613: DB 线程落盘 -> 主线程 after_commit 补停/缓存同步的互斥环形队列 */
#define BF_SYNC_BOT_COMMIT_Q_CAP 64u

typedef struct chat_sync_bot_commit_ent
{
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  int64 i64ProjID;
  char acExecDeviceID[BF_CHAT_DEV_CAP];
  int64 i64BindEpoch;
  char acVendor[BF_CHAT_SHORT_CAP];
  bool_t bEphemeral;
  int64 i64RetiredMs;
  char acOrgRole[BF_CHAT_ORG_ROLE_CAP];
  uint32 u32VaultFillMask;
} chat_sync_bot_commit_ent_st;

typedef struct chat_sync_role_mcp_ent
{
  int64 i64ProjID;
  int64 i64RoleID;
} chat_sync_role_mcp_ent_st;

typedef struct chat_sync_bot_commit_q
{
  dm_mutex_t stMu;
  bool_t bMuInited;
  uint32 u32Head;
  uint32 u32Count;
  chat_sync_bot_commit_ent_st astItems[BF_SYNC_BOT_COMMIT_Q_CAP];
  uint32 u32RoleHead;
  uint32 u32RoleCount;
  chat_sync_role_mcp_ent_st astRoleItems[BF_SYNC_BOT_COMMIT_Q_CAP];
} chat_sync_bot_commit_q_st;

static chat_sync_bot_commit_q_st g_stBotSyncCommitQ;

void bf_chat__sync_bot_init_state(void)
{
  if (DM_FALSE == g_stBotSyncCommitQ.bMuInited)
  {
    memset(&g_stBotSyncCommitQ, 0, sizeof(g_stBotSyncCommitQ));
    if (0 == dm_mutex_init(&g_stBotSyncCommitQ.stMu))
    {
      g_stBotSyncCommitQ.bMuInited = DM_TRUE;
    }
  }
}

void bf_chat__sync_bot_reset_state(void)
{
  if (DM_TRUE == g_stBotSyncCommitQ.bMuInited)
  {
    dm_mutex_destroy(&g_stBotSyncCommitQ.stMu);
  }
  memset(&g_stBotSyncCommitQ, 0, sizeof(g_stBotSyncCommitQ));
}

static void chat_sync__bot_q_push(dm_in const chat_sync_bot_commit_ent_st *pstEnt)
{
  uint32 u32Tail = 0u;
  if (NULL == pstEnt)
  {
    return;
  }
  if (DM_TRUE == g_stBotSyncCommitQ.bMuInited)
  {
    dm_mutex_lock(&g_stBotSyncCommitQ.stMu);
  }
  if (g_stBotSyncCommitQ.u32Count >= BF_SYNC_BOT_COMMIT_Q_CAP)
  {
    g_stBotSyncCommitQ.u32Head = (g_stBotSyncCommitQ.u32Head + 1u) % BF_SYNC_BOT_COMMIT_Q_CAP;
    g_stBotSyncCommitQ.u32Count--;
  }
  u32Tail = (g_stBotSyncCommitQ.u32Head + g_stBotSyncCommitQ.u32Count) % BF_SYNC_BOT_COMMIT_Q_CAP;
  g_stBotSyncCommitQ.astItems[u32Tail] = *pstEnt;
  g_stBotSyncCommitQ.u32Count++;
  if (DM_TRUE == g_stBotSyncCommitQ.bMuInited)
  {
    dm_mutex_unlock(&g_stBotSyncCommitQ.stMu);
  }
}

static bool_t chat_sync__bot_q_pop(dm_out chat_sync_bot_commit_ent_st *pstOut)
{
  bool_t bGot = DM_FALSE;
  if (DM_TRUE == g_stBotSyncCommitQ.bMuInited)
  {
    dm_mutex_lock(&g_stBotSyncCommitQ.stMu);
  }
  if (g_stBotSyncCommitQ.u32Count > 0u)
  {
    *pstOut = g_stBotSyncCommitQ.astItems[g_stBotSyncCommitQ.u32Head];
    g_stBotSyncCommitQ.u32Head = (g_stBotSyncCommitQ.u32Head + 1u) % BF_SYNC_BOT_COMMIT_Q_CAP;
    g_stBotSyncCommitQ.u32Count--;
    bGot = DM_TRUE;
  }
  if (DM_TRUE == g_stBotSyncCommitQ.bMuInited)
  {
    dm_mutex_unlock(&g_stBotSyncCommitQ.stMu);
  }
  return bGot;
}

static void chat_sync__bot_after_commit(dm_in uint32 u32Cnt, dm_io void *pvCtx)
{
  chat_sync_bot_commit_ent_st stEnt;

  while (DM_TRUE == chat_sync__bot_q_pop(&stEnt))
  {
    if ((DM_TRUE == stEnt.bEphemeral) && (stEnt.i64RetiredMs > 0))
    {
      bf_push_presence_st stCur;
      bf_push_presence_set_st stIdle;
      bf_chat__cache_remove(stEnt.i64BotID);
      if (NULL != g_stBfChatMgr.stHooks.pfOnWorkerRetireStop)
      {
        (void)g_stBfChatMgr.stHooks.pfOnWorkerRetireStop(stEnt.i64BotID,
                                                         g_stBfChatMgr.stHooks.pvUser);
      }
      (void)gate_token_revoke_by_bot(stEnt.i64BotID);
      (void)gate_todo_cancel_by_turn(0, stEnt.i64BotID, "worker_retired");
      bf_ws_bot_work_dir_evict_cache(stEnt.acBotUID, NULL);
      memset(&stCur, 0, sizeof(stCur));
      if ((DM_OK == push_presence_get(stEnt.i64BotID, &stCur)) && (BF_BOT_ST_IDLE != stCur.eState))
      {
        memset(&stIdle, 0, sizeof(stIdle));
        stIdle.i64BotID = stEnt.i64BotID;
        stIdle.pcBotUID = stEnt.acBotUID;
        stIdle.eState = BF_BOT_ST_IDLE;
        (void)push_presence_set(&stIdle);
      }
    }
    else
    {
      bf_chat__cache_upsert(stEnt.i64BotID, stEnt.acBotUID, stEnt.i64ProjID, stEnt.acExecDeviceID,
                            stEnt.i64BindEpoch, stEnt.acVendor);
      bf_chat__cache_set_org_role(stEnt.i64BotID, stEnt.acOrgRole);
      bf_chat__cache_set_vault_fill_mask(stEnt.i64BotID, stEnt.u32VaultFillMask);
    }
  }
  bf_chat__sync_after_commit(u32Cnt, pvCtx);
}

static void chat_sync__role_mcp_q_push(dm_in int64 i64ProjID, dm_in int64 i64RoleID)
{
  uint32 u32Tail = 0u;
  if ((i64ProjID <= 0) || (i64RoleID <= 0))
    return;
  if (DM_TRUE == g_stBotSyncCommitQ.bMuInited)
    dm_mutex_lock(&g_stBotSyncCommitQ.stMu);
  if (g_stBotSyncCommitQ.u32RoleCount >= BF_SYNC_BOT_COMMIT_Q_CAP)
  {
    g_stBotSyncCommitQ.u32RoleHead =
        (g_stBotSyncCommitQ.u32RoleHead + 1u) % BF_SYNC_BOT_COMMIT_Q_CAP;
    g_stBotSyncCommitQ.u32RoleCount--;
  }
  u32Tail =
      (g_stBotSyncCommitQ.u32RoleHead + g_stBotSyncCommitQ.u32RoleCount) % BF_SYNC_BOT_COMMIT_Q_CAP;
  g_stBotSyncCommitQ.astRoleItems[u32Tail].i64ProjID = i64ProjID;
  g_stBotSyncCommitQ.astRoleItems[u32Tail].i64RoleID = i64RoleID;
  g_stBotSyncCommitQ.u32RoleCount++;
  if (DM_TRUE == g_stBotSyncCommitQ.bMuInited)
    dm_mutex_unlock(&g_stBotSyncCommitQ.stMu);
}

static bool_t chat_sync__role_mcp_q_pop(dm_out chat_sync_role_mcp_ent_st *pstOut)
{
  bool_t bGot = DM_FALSE;
  if (DM_TRUE == g_stBotSyncCommitQ.bMuInited)
    dm_mutex_lock(&g_stBotSyncCommitQ.stMu);
  if (g_stBotSyncCommitQ.u32RoleCount > 0u)
  {
    *pstOut = g_stBotSyncCommitQ.astRoleItems[g_stBotSyncCommitQ.u32RoleHead];
    g_stBotSyncCommitQ.u32RoleHead =
        (g_stBotSyncCommitQ.u32RoleHead + 1u) % BF_SYNC_BOT_COMMIT_Q_CAP;
    g_stBotSyncCommitQ.u32RoleCount--;
    bGot = DM_TRUE;
  }
  if (DM_TRUE == g_stBotSyncCommitQ.bMuInited)
    dm_mutex_unlock(&g_stBotSyncCommitQ.stMu);
  return bGot;
}

static void chat_sync__role_after_commit(dm_in uint32 u32Cnt, dm_io void *pvCtx)
{
  chat_sync_role_mcp_ent_st stEnt;
  (void)u32Cnt;
  (void)pvCtx;
  while (DM_TRUE == chat_sync__role_mcp_q_pop(&stEnt))
  {
    if (NULL != g_stBfChatMgr.stHooks.pfOnRoleMcpChanged)
    {
      g_stBfChatMgr.stHooks.pfOnRoleMcpChanged(stEnt.i64ProjID, 0, stEnt.i64RoleID,
                                               "role_mcp_sync");
    }
  }
}

/* ======================== 1. role (chat_role) ======================== */

static int chat_sync__role_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char acProjUid[64];
  const char *pcMcp = NULL;
  int iRc = DM_OK;
  (void)pvCtx;
  iRc = dm_db_prep(pstDb,
                   "SELECT proj_id, name, role_prompt, COALESCE(mcp_bindings_json, '[]'), "
                   "created_ms, updated_ms FROM chat_role WHERE role_uid=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  bf_chat__sync_uid_by_id_db(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;",
                             dm_db_col_int64(pstS, 0), acProjUid, sizeof(acProjUid));
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  pcMcp = dm_db_col_text(pstS, 3);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "role_uid", pcUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", acProjUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "name", dm_db_col_text(pstS, 1));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "role_prompt", dm_db_col_text(pstS, 2));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "mcp_bindings_json",
                                ((NULL != pcMcp) && ('\0' != pcMcp[0])) ? pcMcp : "[]");
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "created_ms", dm_db_col_int64(pstS, 4));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 5));
  dm_db_finalize(pstS);
  return bf_chat__sync_write_mut_doc(pstDoc, ppcOut);
}

static int chat_sync__role_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                    dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  int64 i64ProjID = 0;
  int64 i64OldRoleID = 0;
  int64 i64OldUpd = -1;
  int64 i64Now = bf_now_utc_ms();
  int64 i64NewUpd = 0;
  char acOldMcp[BF_CHAT_MCP_BINDINGS_CAP];
  char acNormMcp[BF_CHAT_MCP_BINDINGS_CAP];
  int iRc = DM_OK;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  i64ProjID = bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;",
                                         dm_json_str(pstR, "/proj_uid", ""));
  if (i64ProjID <= 0)
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  bf_chat__copy_str(acOldMcp, sizeof(acOldMcp), "[]");
  bf_chat__copy_str(acNormMcp, sizeof(acNormMcp), "[]");
  if (DM_OK != bf_chat_role_mcp_bindings_validate(dm_json_str(pstR, "/mcp_bindings_json", "[]"),
                                                  acNormMcp, sizeof(acNormMcp), NULL, 0u))
  {
    bf_chat__copy_str(acNormMcp, sizeof(acNormMcp), "[]");
  }
  i64NewUpd = dm_json_int(pstR, "/updated_ms", i64Now);
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT id, updated_ms, COALESCE(mcp_bindings_json, '[]') "
                          "FROM chat_role WHERE role_uid=?1;",
                          &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64OldRoleID = dm_db_col_int64(pstS, 0);
      i64OldUpd = dm_db_col_int64(pstS, 1);
      bf_chat__copy_str(acOldMcp, sizeof(acOldMcp), dm_db_col_text(pstS, 2));
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if ((i64OldRoleID > 0) && (i64NewUpd < i64OldUpd))
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO chat_role(role_uid, proj_id, name, role_prompt, "
      "mcp_bindings_json, created_ms, updated_ms) "
      "VALUES(?1,?2,?3,?4,?5,?6,?7) "
      "ON CONFLICT(role_uid) DO UPDATE SET name=excluded.name, "
      "role_prompt=excluded.role_prompt, "
      "mcp_bindings_json=excluded.mcp_bindings_json, "
      "updated_ms=excluded.updated_ms WHERE excluded.updated_ms >= chat_role.updated_ms;",
      &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_int64(pstS, 2, i64ProjID);
    (void)dm_db_bind_text(pstS, 3, dm_json_str(pstR, "/name", ""), -1);
    (void)dm_db_bind_text(pstS, 4, dm_json_str(pstR, "/role_prompt", ""), -1);
    (void)dm_db_bind_text(pstS, 5, acNormMcp, -1);
    (void)dm_db_bind_int64(pstS, 6, dm_json_int(pstR, "/created_ms", i64Now));
    (void)dm_db_bind_int64(pstS, 7, i64NewUpd);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0) && (0 != strcmp(acOldMcp, acNormMcp)))
    {
      int64 i64EffRoleID = (i64OldRoleID > 0) ? i64OldRoleID : dm_db_last_rowid(pstDb);
      chat_sync__role_mcp_q_push(i64ProjID, i64EffRoleID);
    }
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int chat_sync__role_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "DELETE FROM chat_role WHERE role_uid=?1;", &pstS);
  (void)pvCtx;
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static int chat_sync__role_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                  dm_io void *pvCtx)
{
  (void)pvCtx;
  return bf_chat__sync_digest_sql_db(pstDb, "role",
                                     "SELECT role_uid FROM chat_role ORDER BY role_uid;", pstOut);
}

/* ======================== 2. group (chat_group) ======================== */

static int chat_sync__group_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char acProjUid[64];
  int iRc = DM_OK;
  (void)pvCtx;
  iRc = dm_db_prep(pstDb,
                   "SELECT proj_id, name, collapsed, sort_order, created_ms, updated_ms "
                   "FROM chat_group WHERE group_uid=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  bf_chat__sync_uid_by_id_db(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;",
                             dm_db_col_int64(pstS, 0), acProjUid, sizeof(acProjUid));
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "group_uid", pcUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", acProjUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "name", dm_db_col_text(pstS, 1));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "collapsed", dm_db_col_int(pstS, 2));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "sort_order", dm_db_col_int(pstS, 3));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "created_ms", dm_db_col_int64(pstS, 4));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 5));
  dm_db_finalize(pstS);
  return bf_chat__sync_write_mut_doc(pstDoc, ppcOut);
}

static int chat_sync__group_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                     dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  int64 i64ProjID = 0;
  int iRc = DM_OK;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  i64ProjID = bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;",
                                         dm_json_str(pstR, "/proj_uid", ""));
  if (i64ProjID <= 0)
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_group(group_uid, proj_id, name, collapsed, sort_order, "
                   "created_ms, updated_ms) VALUES(?1,?2,?3,?4,?5,?6,?7) "
                   "ON CONFLICT(group_uid) DO UPDATE SET name=excluded.name, "
                   "collapsed=excluded.collapsed, sort_order=excluded.sort_order, "
                   "updated_ms=excluded.updated_ms;",
                   &pstS);
  if (DM_OK == iRc)
  {
    int64 i64Now = bf_now_utc_ms();
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_int64(pstS, 2, i64ProjID);
    (void)dm_db_bind_text(pstS, 3, dm_json_str(pstR, "/name", ""), -1);
    (void)dm_db_bind_int(pstS, 4, (int)dm_json_int(pstR, "/collapsed", 0));
    (void)dm_db_bind_int(pstS, 5, (int)dm_json_int(pstR, "/sort_order", 0));
    (void)dm_db_bind_int64(pstS, 6, dm_json_int(pstR, "/created_ms", i64Now));
    (void)dm_db_bind_int64(pstS, 7, dm_json_int(pstR, "/updated_ms", i64Now));
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int chat_sync__group_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "DELETE FROM chat_group WHERE group_uid=?1;", &pstS);
  (void)pvCtx;
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static int chat_sync__group_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                   dm_io void *pvCtx)
{
  (void)pvCtx;
  return bf_chat__sync_digest_sql_db(
      pstDb, "group", "SELECT group_uid FROM chat_group ORDER BY group_uid;", pstOut);
}

/* ======================== 3. bot (chat_bot + bindings) ======================== */

static void chat_sync__bot_bindings_ser_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                           dm_io bf_chat_strbuf_st *pstOut)
{
  dm_stmt_st *pstB = NULL;
  uint32 u32BCnt = 0u;
  (void)bf_chat__sb_append_cstr(pstOut, "[");
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT device_id, vendor, model, effort, perm_mode, service_tier, "
                          "enabled, extra_json, updated_ms FROM chat_bot_device_binding "
                          "WHERE bot_id=?1 ORDER BY device_id;",
                          &pstB))
  {
    (void)bf_chat__sb_append_cstr(pstOut, "]");
    return;
  }
  (void)dm_db_bind_int64(pstB, 1, i64BotID);
  while (DM_DB_ROW == dm_db_step(pstB))
  {
    dm_json_mut_doc_t *pstBD = dm_json_mut_new(DM_FALSE);
    dm_json_mut_val_t *pstBO = NULL;
    char *pcRaw = NULL;
    size_t uRL = 0u;
    if (NULL == pstBD)
    {
      continue;
    }
    pstBO = dm_json_mut_obj(pstBD);
    dm_json_mut_set_root(pstBD, pstBO);
    (void)dm_json_mut_obj_add_str(pstBD, pstBO, "device_id", dm_db_col_text(pstB, 0));
    (void)dm_json_mut_obj_add_str(pstBD, pstBO, "vendor", dm_db_col_text(pstB, 1));
    (void)dm_json_mut_obj_add_str(pstBD, pstBO, "model", dm_db_col_text(pstB, 2));
    (void)dm_json_mut_obj_add_str(pstBD, pstBO, "effort", dm_db_col_text(pstB, 3));
    (void)dm_json_mut_obj_add_str(pstBD, pstBO, "perm_mode", dm_db_col_text(pstB, 4));
    (void)dm_json_mut_obj_add_str(pstBD, pstBO, "service_tier", dm_db_col_text(pstB, 5));
    (void)dm_json_mut_obj_add_int(pstBD, pstBO, "enabled", dm_db_col_int(pstB, 6));
    (void)dm_json_mut_obj_add_str(pstBD, pstBO, "extra_json", dm_db_col_text(pstB, 7));
    (void)dm_json_mut_obj_add_int(pstBD, pstBO, "updated_ms", dm_db_col_int64(pstB, 8));
    pcRaw = dm_json_write(pstBD, &uRL);
    dm_json_mut_free(pstBD);
    if (NULL != pcRaw)
    {
      if (u32BCnt++ > 0u)
      {
        (void)bf_chat__sb_append_cstr(pstOut, ",");
      }
      (void)bf_chat__sb_append(pstOut, pcRaw, uRL);
      dm_json_free(pcRaw);
    }
  }
  dm_db_finalize(pstB);
  (void)bf_chat__sb_append_cstr(pstOut, "]");
}

static int chat_sync__bot_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                 dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  bf_chat_strbuf_st stBinds;
  char acProjUid[64];
  char acRoleUid[64];
  char acGroupUid[64];
  int64 i64BotID = 0;
  int iRc = DM_OK;
  (void)pvCtx;

  iRc = dm_db_prep(pstDb,
                   "SELECT id, proj_id, role_id, group_id, name, avatar_json, pinned, hidden, "
                   "sort_order, handoff_summary, exec_device_id, bind_epoch, created_ms, "
                   "updated_ms, role_name, parent_bot_uid, ephemeral, retired_ms, "
                   "COALESCE(org_role, 'worker'), COALESCE(vault_fill_mask, 0) "
                   "FROM chat_bot WHERE bot_uid=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  i64BotID = dm_db_col_int64(pstS, 0);
  bf_chat__sync_uid_by_id_db(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;",
                             dm_db_col_int64(pstS, 1), acProjUid, sizeof(acProjUid));
  bf_chat__sync_uid_by_id_db(pstDb, "SELECT role_uid FROM chat_role WHERE id=?1;",
                             dm_db_col_int64(pstS, 2), acRoleUid, sizeof(acRoleUid));
  bf_chat__sync_uid_by_id_db(pstDb, "SELECT group_uid FROM chat_group WHERE id=?1;",
                             dm_db_col_int64(pstS, 3), acGroupUid, sizeof(acGroupUid));
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "bot_uid", pcUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", acProjUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "role_uid", acRoleUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "group_uid", acGroupUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "name", dm_db_col_text(pstS, 4));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "avatar_json",
                                bf_chat__normalize_avatar_json(dm_db_col_text(pstS, 5)));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "pinned", dm_db_col_int(pstS, 6));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "hidden", dm_db_col_int(pstS, 7));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "sort_order", dm_db_col_int(pstS, 8));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "handoff_summary", dm_db_col_int(pstS, 9));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "exec_device_id", dm_db_col_text(pstS, 10));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "bind_epoch", dm_db_col_int64(pstS, 11));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "created_ms", dm_db_col_int64(pstS, 12));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 13));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "role_name", dm_db_col_text(pstS, 14));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "parent_bot_uid", dm_db_col_text(pstS, 15));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "ephemeral", dm_db_col_int(pstS, 16));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "retired_ms", dm_db_col_int64(pstS, 17));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "org_role",
                                bf_chat__normalize_org_role(dm_db_col_text(pstS, 18)));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "vault_fill_mask",
                                (int64)((uint32)dm_db_col_int(pstS, 19) & BF_VAULT_FILL_ALL));
  dm_db_finalize(pstS);

  bf_chat__sb_init(&stBinds);
  chat_sync__bot_bindings_ser_db(pstDb, i64BotID, &stBinds);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "bindings_json",
                                (NULL != stBinds.pcBuf) ? stBinds.pcBuf : "[]");
  bf_chat__sb_free(&stBinds);
  return bf_chat__sync_write_mut_doc(pstDoc, ppcOut);
}

static void chat_sync__bot_enqueue_commit_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                             dm_in const char *pcUid, dm_in int64 i64ProjID,
                                             dm_in const dm_json_val_t *pstR)
{
  chat_sync_bot_commit_ent_st stEnt;
  dm_stmt_st *pstS = NULL;

  memset(&stEnt, 0, sizeof(stEnt));
  stEnt.i64BotID = i64BotID;
  bf_chat__copy_str(stEnt.acBotUID, sizeof(stEnt.acBotUID), pcUid);
  stEnt.i64ProjID = i64ProjID;
  /* BF-847 Pillar 2: 读回 SQLite 胜出 (exec_device_id, bind_epoch) */
  bf_chat__copy_str(stEnt.acExecDeviceID, sizeof(stEnt.acExecDeviceID),
                    dm_json_str(pstR, "/exec_device_id", ""));
  stEnt.i64BindEpoch = dm_json_int(pstR, "/bind_epoch", 1);
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COALESCE(exec_device_id, ''), COALESCE(bind_epoch, 1) "
                          "FROM chat_bot WHERE id=?1 LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bf_chat__copy_str(stEnt.acExecDeviceID, sizeof(stEnt.acExecDeviceID),
                        dm_db_col_text(pstS, 0));
      stEnt.i64BindEpoch = dm_db_col_int64(pstS, 1);
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  bf_chat__copy_str(stEnt.acVendor, sizeof(stEnt.acVendor), "agy");
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COALESCE(vendor, 'agy') FROM chat_bot_device_binding "
                          "WHERE bot_id=?1 AND device_id=?2 LIMIT 1;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64BotID);
    (void)dm_db_bind_text(pstS, 2, stEnt.acExecDeviceID, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bf_chat__copy_str(stEnt.acVendor, sizeof(stEnt.acVendor), dm_db_col_text(pstS, 0));
    }
    dm_db_finalize(pstS);
  }
  stEnt.bEphemeral = (0 != dm_json_int(pstR, "/ephemeral", 0)) ? DM_TRUE : DM_FALSE;
  stEnt.i64RetiredMs = dm_json_int(pstR, "/retired_ms", 0);
  bf_chat__copy_str(
      stEnt.acOrgRole, sizeof(stEnt.acOrgRole),
      (DM_TRUE == stEnt.bEphemeral)
          ? BF_CHAT_ORG_ROLE_WORKER
          : bf_chat__normalize_org_role(dm_json_str(pstR, "/org_role", BF_CHAT_ORG_ROLE_WORKER)));
  stEnt.u32VaultFillMask = (uint32)dm_json_int(pstR, "/vault_fill_mask", 0) & BF_VAULT_FILL_ALL;
  chat_sync__bot_q_push(&stEnt);
}

static int chat_sync__bot_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 131072u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  int64 i64ProjID = 0;
  int64 i64RoleID = 0;
  int64 i64GroupID = 0;
  int64 i64BotID = 0;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  i64ProjID = bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;",
                                         dm_json_str(pstR, "/proj_uid", ""));
  if (i64ProjID <= 0)
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  i64RoleID = bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_role WHERE role_uid=?1;",
                                         dm_json_str(pstR, "/role_uid", ""));
  i64GroupID = bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_group WHERE group_uid=?1;",
                                          dm_json_str(pstR, "/group_uid", ""));
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO chat_bot(bot_uid, proj_id, role_id, group_id, name, role_name, avatar_json, "
      "pinned, hidden, sort_order, handoff_summary, exec_device_id, bind_epoch, created_ms, "
      "updated_ms, parent_bot_uid, ephemeral, retired_ms, org_role, vault_fill_mask) "
      "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20) "
      "ON CONFLICT(bot_uid) DO UPDATE SET role_id=excluded.role_id, group_id=excluded.group_id, "
      "name=excluded.name, role_name=excluded.role_name, avatar_json=excluded.avatar_json, "
      "pinned=excluded.pinned, hidden=excluded.hidden, sort_order=excluded.sort_order, "
      "handoff_summary=excluded.handoff_summary, "
      "exec_device_id=CASE WHEN excluded.bind_epoch > chat_bot.bind_epoch "
      "THEN excluded.exec_device_id ELSE chat_bot.exec_device_id END, "
      "bind_epoch=CASE WHEN excluded.bind_epoch > chat_bot.bind_epoch "
      "THEN excluded.bind_epoch ELSE chat_bot.bind_epoch END, "
      "updated_ms=MAX(chat_bot.updated_ms, excluded.updated_ms), "
      "parent_bot_uid=excluded.parent_bot_uid, ephemeral=excluded.ephemeral, "
      "retired_ms=excluded.retired_ms, org_role=excluded.org_role, "
      "vault_fill_mask=excluded.vault_fill_mask;",
      &pstS);
  if (DM_OK == iRc)
  {
    int iEph = (int)dm_json_int(pstR, "/ephemeral", 0);
    uint32 u32SyncMask = (uint32)dm_json_int(pstR, "/vault_fill_mask", 0) & BF_VAULT_FILL_ALL;
    const char *pcSyncOrgRole =
        (0 != iEph)
            ? BF_CHAT_ORG_ROLE_WORKER
            : bf_chat__normalize_org_role(dm_json_str(pstR, "/org_role", BF_CHAT_ORG_ROLE_WORKER));
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_int64(pstS, 2, i64ProjID);
    (void)dm_db_bind_int64(pstS, 3, i64RoleID);
    (void)dm_db_bind_int64(pstS, 4, i64GroupID);
    (void)dm_db_bind_text(pstS, 5, dm_json_str(pstR, "/name", ""), -1);
    (void)dm_db_bind_text(pstS, 6, dm_json_str(pstR, "/role_name", ""), -1);
    (void)dm_db_bind_text(
        pstS, 7, bf_chat__normalize_avatar_json(dm_json_str(pstR, "/avatar_json", "")), -1);
    (void)dm_db_bind_int(pstS, 8, (int)dm_json_int(pstR, "/pinned", 0));
    (void)dm_db_bind_int(pstS, 9, (int)dm_json_int(pstR, "/hidden", 0));
    (void)dm_db_bind_int(pstS, 10, (int)dm_json_int(pstR, "/sort_order", 0));
    (void)dm_db_bind_int(pstS, 11, (int)dm_json_int(pstR, "/handoff_summary", 1));
    (void)dm_db_bind_text(pstS, 12, dm_json_str(pstR, "/exec_device_id", ""), -1);
    (void)dm_db_bind_int64(pstS, 13, dm_json_int(pstR, "/bind_epoch", 1));
    (void)dm_db_bind_int64(pstS, 14, dm_json_int(pstR, "/created_ms", i64Now));
    (void)dm_db_bind_int64(pstS, 15, dm_json_int(pstR, "/updated_ms", i64Now));
    (void)dm_db_bind_text(pstS, 16, dm_json_str(pstR, "/parent_bot_uid", ""), -1);
    (void)dm_db_bind_int(pstS, 17, iEph);
    (void)dm_db_bind_int64(pstS, 18, dm_json_int(pstR, "/retired_ms", 0));
    (void)dm_db_bind_text(pstS, 19, pcSyncOrgRole, -1);
    (void)dm_db_bind_int(pstS, 20, (int)u32SyncMask);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  i64BotID = bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;", pcUid);
  {
    const char *pcBJson = dm_json_str(pstR, "/bindings_json", "[]");
    dm_json_doc_t *pstBDoc = dm_json_read(pcBJson, strlen(pcBJson), 65536u, &iErr);
    if ((NULL != pstBDoc) && (DM_OK == iRc) && (i64BotID > 0))
    {
      const dm_json_val_t *pstBR = dm_json_doc_root(pstBDoc);
      uint32 u32BI = 0u;
      for (u32BI = 0u; (DM_OK == iRc) && (u32BI < 64u); u32BI++)
      {
        char acP[48];
        const char *pcDev = NULL;
        (void)snprintf(acP, sizeof(acP), "/%u/device_id", (unsigned)u32BI);
        pcDev = dm_json_str(pstBR, acP, NULL);
        if (NULL == pcDev)
        {
          break;
        }
        if (DM_OK == dm_db_prep(pstDb,
                                "INSERT OR REPLACE INTO chat_bot_device_binding("
                                "bot_id, device_id, vendor, model, effort, perm_mode, "
                                "service_tier, enabled, extra_json, updated_ms) "
                                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10);",
                                &pstS))
        {
          (void)dm_db_bind_int64(pstS, 1, i64BotID);
          (void)dm_db_bind_text(pstS, 2, pcDev, -1);
          (void)snprintf(acP, sizeof(acP), "/%u/vendor", (unsigned)u32BI);
          (void)dm_db_bind_text(pstS, 3, dm_json_str(pstBR, acP, "agy"), -1);
          (void)snprintf(acP, sizeof(acP), "/%u/model", (unsigned)u32BI);
          (void)dm_db_bind_text(pstS, 4, dm_json_str(pstBR, acP, ""), -1);
          (void)snprintf(acP, sizeof(acP), "/%u/effort", (unsigned)u32BI);
          (void)dm_db_bind_text(pstS, 5, dm_json_str(pstBR, acP, "medium"), -1);
          (void)snprintf(acP, sizeof(acP), "/%u/perm_mode", (unsigned)u32BI);
          (void)dm_db_bind_text(pstS, 6, dm_json_str(pstBR, acP, "default"), -1);
          (void)snprintf(acP, sizeof(acP), "/%u/service_tier", (unsigned)u32BI);
          (void)dm_db_bind_text(pstS, 7, dm_json_str(pstBR, acP, ""), -1);
          (void)snprintf(acP, sizeof(acP), "/%u/enabled", (unsigned)u32BI);
          (void)dm_db_bind_int(pstS, 8, (int)dm_json_int(pstBR, acP, 1));
          (void)snprintf(acP, sizeof(acP), "/%u/extra_json", (unsigned)u32BI);
          (void)dm_db_bind_text(pstS, 9, dm_json_str(pstBR, acP, "{}"), -1);
          (void)snprintf(acP, sizeof(acP), "/%u/updated_ms", (unsigned)u32BI);
          (void)dm_db_bind_int64(pstS, 10, dm_json_int(pstBR, acP, i64Now));
          iRc = dm_db_step(pstS);
          dm_db_finalize(pstS);
        }
      }
      dm_json_doc_free(pstBDoc);
    }
    else if (NULL != pstBDoc)
    {
      dm_json_doc_free(pstBDoc);
    }
  }
  if ((DM_OK == iRc) && (i64BotID > 0))
  {
    chat_sync__bot_enqueue_commit_db(pstDb, i64BotID, pcUid, i64ProjID, pstR);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int chat_sync__bot_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  int64 i64BotID =
      bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;", pcUid);
  int iRc = DM_OK;
  (void)pvCtx;
  if (i64BotID > 0)
  {
    if (DM_OK == dm_db_prep(pstDb, "DELETE FROM chat_bot_device_binding WHERE bot_id=?1;", &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64BotID);
      (void)dm_db_step(pstS);
      dm_db_finalize(pstS);
    }
  }
  iRc = dm_db_prep(pstDb, "DELETE FROM chat_bot WHERE bot_uid=?1;", &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static int chat_sync__bot_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                 dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  bf_chat_strbuf_st stSb;
  dm_sha256_ctx_st stSha;
  uint8 au8Dig[32];
  bool_t bCapExceeded = DM_FALSE;
  int iRc = DM_OK;
  (void)pvCtx;
  memset(pstOut, 0, sizeof(*pstOut));
  bf_chat__copy_str(pstOut->acEntityType, sizeof(pstOut->acEntityType), "bot");
  bf_chat__sb_init(&stSb);
  if (DM_OK != bf_chat__sb_append_cstr(&stSb, "["))
  {
    return DM_ALLOC;
  }
  dm_sha256_init(&stSha);
  iRc = dm_db_prep(pstDb,
                   "SELECT bot_uid, COALESCE(exec_device_id, ''), COALESCE(bind_epoch, 1) "
                   "FROM chat_bot ORDER BY bot_uid;",
                   &pstS);
  if (DM_OK != iRc)
  {
    bf_chat__sb_free(&stSb);
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcU = dm_db_col_text(pstS, 0);
    const char *pcDev = dm_db_col_text(pstS, 1);
    int64 i64Ep = dm_db_col_int64(pstS, 2);
    char acLine[BF_CHAT_UID_CAP + BF_CHAT_DEV_CAP + 40u];
    int iN = 0;
    if ((NULL == pcU) || ('\0' == pcU[0]))
    {
      continue;
    }
    iN = snprintf(acLine, sizeof(acLine), "%s|%s|%lld\n", pcU, (NULL != pcDev) ? pcDev : "",
                  (long long)i64Ep);
    if (iN > 0)
    {
      size_t uL = ((size_t)iN < sizeof(acLine)) ? (size_t)iN : (sizeof(acLine) - 1u);
      (void)dm_sha256_update(&stSha, acLine, uL);
    }
    pstOut->u32LiveCount++;
    if (DM_TRUE == bCapExceeded)
    {
      continue;
    }
    if (pstOut->u32LiveCount > 500u)
    {
      bf_chat__sb_free(&stSb);
      bCapExceeded = DM_TRUE;
      continue;
    }
    if (((pstOut->u32LiveCount > 1u) && (DM_OK != bf_chat__sb_append_cstr(&stSb, ","))) ||
        (DM_OK != bf_jbuf_append_json_str(&stSb, pcU)))
    {
      dm_db_finalize(pstS);
      bf_chat__sb_free(&stSb);
      return DM_ALLOC;
    }
  }
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
  {
    bf_chat__sb_free(&stSb);
    return iRc;
  }
  dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex));
  if (DM_TRUE == bCapExceeded)
  {
    pstOut->bTruncated = DM_TRUE;
    pstOut->pcLiveUidsJson = (char *)dm_malloc_tag(3u, DM_MEM_TAG_SCENARIO);
    if (NULL == pstOut->pcLiveUidsJson)
    {
      return DM_ALLOC;
    }
    memcpy(pstOut->pcLiveUidsJson, "[]", 3u);
    return DM_OK;
  }
  if (DM_OK != bf_chat__sb_append_cstr(&stSb, "]"))
  {
    bf_chat__sb_free(&stSb);
    return DM_ALLOC;
  }
  pstOut->bTruncated = DM_FALSE;
  pstOut->pcLiveUidsJson = stSb.pcBuf;
  return DM_OK;
}

/* ======================== 6. mem_global & 7. mem_bot ======================== */

static int chat_sync__mem_global_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                        dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  int iRc = DM_OK;
  (void)pcUid;
  (void)pvCtx;
  iRc = dm_db_prep(pstDb, "SELECT content, updated_ms FROM chat_mem_global WHERE id=1;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "content", dm_db_col_text(pstS, 0));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 1));
  dm_db_finalize(pstS);
  return bf_chat__sync_write_mut_doc(pstDoc, ppcOut);
}

static int chat_sync__mem_global_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                          dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;
  (void)pcUid;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_mem_global(id, content, updated_ms) VALUES(1,?1,?2) "
                   "ON CONFLICT(id) DO UPDATE SET content=excluded.content, "
                   "updated_ms=excluded.updated_ms;",
                   &pstS);
  if (DM_OK == iRc)
  {
    const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
    (void)dm_db_bind_text(pstS, 1, dm_json_str(pstR, "/content", ""), -1);
    (void)dm_db_bind_int64(pstS, 2, dm_json_int(pstR, "/updated_ms", bf_now_utc_ms()));
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int chat_sync__mem_global_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                        dm_io void *pvCtx)
{
  (void)pvCtx;
  return bf_chat__sync_digest_sql_db(pstDb, "mem_global",
                                     "SELECT 'global' FROM chat_mem_global WHERE id=1;", pstOut);
}

static int chat_sync__mem_bot_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                     dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  int64 i64BotID = 0;
  char acBotUid[64];
  int iRc = DM_OK;
  (void)pvCtx;
  if (0 == strncmp(pcUid, "bot:", 4u))
  {
    i64BotID = strtoll(pcUid + 4u, NULL, 10);
    bf_chat__sync_uid_by_id_db(pstDb, "SELECT bot_uid FROM chat_bot WHERE id=?1;", i64BotID,
                               acBotUid, sizeof(acBotUid));
  }
  else
  {
    bf_chat__copy_str(acBotUid, sizeof(acBotUid), pcUid);
    i64BotID =
        bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;", pcUid);
  }
  if ((i64BotID <= 0) || ('\0' == acBotUid[0]))
  {
    return DM_NOT_FOUND;
  }
  iRc = dm_db_prep(pstDb, "SELECT content, updated_ms FROM chat_mem_bot WHERE bot_id=?1;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64BotID);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  {
    char acProjUid[64];
    bf_chat__sync_uid_by_id_db(
        pstDb,
        "SELECT p.proj_uid FROM chat_bot b JOIN chat_proj p ON p.id=b.proj_id "
        "WHERE b.id=?1;",
        i64BotID, acProjUid, sizeof(acProjUid));
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", acProjUid);
  }
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "bot_uid", acBotUid);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "content", dm_db_col_text(pstS, 0));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 1));
  dm_db_finalize(pstS);
  return bf_chat__sync_write_mut_doc(pstDoc, ppcOut);
}

static int chat_sync__mem_bot_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                       dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  int64 i64BotID = 0;
  int iRc = DM_OK;
  (void)pcUid;
  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  i64BotID = bf_chat__sync_id_by_uid_db(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;",
                                        dm_json_str(pstR, "/bot_uid", ""));
  if (i64BotID <= 0)
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_mem_bot(bot_id, content, updated_ms) VALUES(?1,?2,?3) "
                   "ON CONFLICT(bot_id) DO UPDATE SET content=excluded.content, "
                   "updated_ms=excluded.updated_ms;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, i64BotID);
    (void)dm_db_bind_text(pstS, 2, dm_json_str(pstR, "/content", ""), -1);
    (void)dm_db_bind_int64(pstS, 3, dm_json_int(pstR, "/updated_ms", bf_now_utc_ms()));
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int chat_sync__mem_bot_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                     dm_io void *pvCtx)
{
  (void)pvCtx;
  return bf_chat__sync_digest_sql_db(pstDb, "mem_bot",
                                     "SELECT b.bot_uid FROM chat_mem_bot m "
                                     "JOIN chat_bot b ON b.id = m.bot_id ORDER BY b.bot_uid;",
                                     pstOut);
}

static int chat_sync__global_rules_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                          dm_out char **ppcOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  const char *pcMd = NULL;
  const char *pcBy = NULL;
  int64 i64Rev = 0;
  int64 i64Ms = 0;
  int iRc = DM_OK;
  (void)pcUid;
  (void)pvCtx;

  iRc = dm_db_prep(pstDb,
                   "SELECT agents_md, agents_md_rev, agents_md_updated_ms, agents_md_updated_by "
                   "FROM chat_mem_global WHERE id=1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  pcMd = dm_db_col_text(pstS, 0);
  i64Rev = dm_db_col_int64(pstS, 1);
  i64Ms = dm_db_col_int64(pstS, 2);
  pcBy = dm_db_col_text(pstS, 3);
  if ((0 == i64Rev) && ((NULL == pcMd) || ('\0' == pcMd[0])))
  {
    dm_db_finalize(pstS);
    return DM_NOT_FOUND;
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "content", (NULL != pcMd) ? pcMd : "");
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "rev", i64Rev);
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", i64Ms);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "updated_by", (NULL != pcBy) ? pcBy : "");
  dm_db_finalize(pstS);
  return bf_chat__sync_write_mut_doc(pstDoc, ppcOut);
}

static int chat_sync__global_rules_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                            dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), BF_SYNC_FRAME_MAX, &iErr);
  const dm_json_val_t *pstR = NULL;
  const char *pcContent = NULL;
  const char *pcInBy = NULL;
  size_t uContentLen = 0u;
  int64 i64InRev = 0;
  int64 i64InMs = 0;
  int64 i64CurRev = 0;
  int64 i64CurMs = 0;
  char acCurBy[BF_GLOBAL_RULES_UPDATED_BY_CAP];
  char acTag[32];
  dm_stmt_st *pstS = NULL;
  bool_t bWin = DM_FALSE;
  int iRc = DM_OK;
  (void)pcUid;
  (void)pvCtx;

  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcContent = dm_json_str(pstR, "/content", "");
  uContentLen = strlen(pcContent);
  i64InRev = dm_json_int(pstR, "/rev", 0);
  i64InMs = dm_json_int(pstR, "/updated_ms", 0);
  pcInBy = dm_json_str(pstR, "/updated_by", "");

  iRc = bf_chat_global_rules_validate_and_scan(pcContent, uContentLen, acTag, sizeof(acTag));
  if (DM_OK != iRc)
  {
    dm_json_doc_free(pstDoc);
    return iRc;
  }
  memset(acCurBy, 0, sizeof(acCurBy));
  iRc = dm_db_prep(pstDb,
                   "SELECT agents_md_rev, agents_md_updated_ms, agents_md_updated_by "
                   "FROM chat_mem_global WHERE id=1;",
                   &pstS);
  if (DM_OK == iRc)
  {
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcBy = dm_db_col_text(pstS, 2);
      i64CurRev = dm_db_col_int64(pstS, 0);
      i64CurMs = dm_db_col_int64(pstS, 1);
      bf_chat__copy_str(acCurBy, sizeof(acCurBy), (NULL != pcBy) ? pcBy : "");
    }
    dm_db_finalize(pstS);
  }
  if (DM_OK != iRc)
  {
    dm_json_doc_free(pstDoc);
    return iRc;
  }
  bWin = ((i64InRev > i64CurRev) || ((i64InRev == i64CurRev) && (i64InMs > i64CurMs)) ||
          ((i64InRev == i64CurRev) && (i64InMs == i64CurMs) && (strcmp(pcInBy, acCurBy) > 0)))
             ? DM_TRUE
             : DM_FALSE;
  if (DM_FALSE == bWin)
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_mem_global(id, content, updated_ms, agents_md, "
                   "agents_md_rev, agents_md_updated_ms, agents_md_updated_by) "
                   "VALUES(1, '', ?1, ?2, ?3, ?4, ?5) "
                   "ON CONFLICT(id) DO UPDATE SET agents_md=excluded.agents_md, "
                   "agents_md_rev=excluded.agents_md_rev, "
                   "agents_md_updated_ms=excluded.agents_md_updated_ms, "
                   "agents_md_updated_by=excluded.agents_md_updated_by;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, bf_now_utc_ms());
    (void)dm_db_bind_text(pstS, 2, pcContent, (int)uContentLen);
    (void)dm_db_bind_int64(pstS, 3, i64InRev);
    (void)dm_db_bind_int64(pstS, 4, i64InMs);
    (void)dm_db_bind_text(pstS, 5, pcInBy, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if (DM_OK == iRc)
  {
    bf_chat_global_rules_stage_sync_snapshot(pcContent, uContentLen, i64InRev, i64InMs, pcInBy);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int chat_sync__global_rules_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                          dm_io void *pvCtx)
{
  (void)pvCtx;
  return bf_chat__sync_digest_sql_db(pstDb, "global_rules",
                                     "SELECT 'agents_md' FROM chat_mem_global WHERE id=1 AND "
                                     "(agents_md != '' OR agents_md_rev > 0);",
                                     pstOut);
}

static void chat_sync__global_rules_after_commit(dm_in uint32 u32AppliedCount, dm_io void *pvCtx)
{
  (void)pvCtx;
  if (u32AppliedCount > 0u)
  {
    bf_chat_global_rules_commit_staged_sync();
    bf_chat_global_rules_notify_changed();
  }
}

void bf_chat__sync_register_org_head(void)
{
  bf_sync_entity_reg_st astRegs[3];
  uint32 u32I = 0u;

  bf_chat__sync_bot_init_state();
  memset(astRegs, 0, sizeof(astRegs));
  astRegs[0].pcEntityType = "role";
  astRegs[0].u32SchemaVer = 1u;
  astRegs[0].pfSerialize = chat_sync__role_ser_db;
  astRegs[0].pfApply = chat_sync__role_apply_db;
  astRegs[0].pfDelete = chat_sync__role_del_db;
  astRegs[0].pfDigest = chat_sync__role_dig_db;
  astRegs[0].pfAfterCommit = chat_sync__role_after_commit;
  astRegs[0].bProjectScoped = DM_TRUE;
  astRegs[0].pfResolveProjUid = bf_chat__sync_resolve_role_proj;

  astRegs[1].pcEntityType = "group";
  astRegs[1].u32SchemaVer = 1u;
  astRegs[1].pfSerialize = chat_sync__group_ser_db;
  astRegs[1].pfApply = chat_sync__group_apply_db;
  astRegs[1].pfDelete = chat_sync__group_del_db;
  astRegs[1].pfDigest = chat_sync__group_dig_db;
  astRegs[1].bProjectScoped = DM_TRUE;
  astRegs[1].pfResolveProjUid = bf_chat__sync_resolve_group_proj;

  astRegs[2].pcEntityType = "bot";
  astRegs[2].u32SchemaVer = 1u;
  astRegs[2].pfSerialize = chat_sync__bot_ser_db;
  astRegs[2].pfApply = chat_sync__bot_apply_db;
  astRegs[2].pfDelete = chat_sync__bot_del_db;
  astRegs[2].pfDigest = chat_sync__bot_dig_db;
  astRegs[2].pfAfterCommit = chat_sync__bot_after_commit;
  astRegs[2].pvCtx = (void *)(uintptr_t)2u; /* TOPIC_BOT */
  astRegs[2].bProjectScoped = DM_TRUE;
  astRegs[2].pfResolveProjUid = bf_chat__sync_resolve_bot_proj;

  for (u32I = 0u; u32I < 3u; u32I++)
  {
    (void)sync_register_entity(&astRegs[u32I]);
  }
}

void bf_chat__sync_register_org_mem(void)
{
  bf_sync_entity_reg_st astRegs[3];
  uint32 u32I = 0u;

  memset(astRegs, 0, sizeof(astRegs));
  astRegs[0].pcEntityType = "mem_global";
  astRegs[0].u32SchemaVer = 1u;
  astRegs[0].pfSerialize = chat_sync__mem_global_ser_db;
  astRegs[0].pfApply = chat_sync__mem_global_apply_db;
  astRegs[0].pfDigest = chat_sync__mem_global_dig_db;
  astRegs[0].bProjectScoped = DM_FALSE;

  astRegs[1].pcEntityType = "mem_bot";
  astRegs[1].u32SchemaVer = 1u;
  astRegs[1].pfSerialize = chat_sync__mem_bot_ser_db;
  astRegs[1].pfApply = chat_sync__mem_bot_apply_db;
  astRegs[1].pfDigest = chat_sync__mem_bot_dig_db;
  astRegs[1].bProjectScoped = DM_TRUE;
  astRegs[1].pfResolveProjUid = bf_chat__sync_resolve_mem_bot_proj_db;

  astRegs[2].pcEntityType = "global_rules";
  astRegs[2].u32SchemaVer = 1u;
  astRegs[2].bPrimaryAuthoritative = DM_TRUE;
  astRegs[2].pfSerialize = chat_sync__global_rules_ser_db;
  astRegs[2].pfApply = chat_sync__global_rules_apply_db;
  astRegs[2].pfDigest = chat_sync__global_rules_dig_db;
  astRegs[2].pfAfterCommit = chat_sync__global_rules_after_commit;
  astRegs[2].bProjectScoped = DM_FALSE;

  for (u32I = 0u; u32I < 3u; u32I++)
  {
    (void)sync_register_entity(&astRegs[u32I]);
  }
}
