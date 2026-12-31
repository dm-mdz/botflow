/**
 ******************************************************************************
 * @file    bf_biz_chat_bot.c
 * @brief   B2 Bot CRUD、管理 Bot 保护、BF-268 掩码写绑定与 exec_device_id/bind_epoch 原子切机。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.bot"

#include "bf_biz_chat_priv.h"
#include "svc/usage/bf_catalog_gen.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <dm.h>
#include <dm/log.h>

#include <stdio.h>
#include <string.h>

/* ======================== Bot CRUD & 掩码绑定 & 原子切机 ======================== */

typedef struct bot_create_job
{
  int64 i64ProjID;
  int64 i64RoleID;
  int64 i64GroupID;
  char acName[BF_CHAT_NAME_CAP];
  char acRole[BF_CHAT_NAME_CAP];
  bool_t bHasRole;
  int64 i64ForkFromBotID;
  char acClonedRoleUid[BF_CHAT_UID_CAP];
  bool_t bCopiedMem;
  char acVendor[BF_CHAT_SHORT_CAP];
  char acModel[BF_CHAT_MODEL_CAP];
  char acEffort[BF_CHAT_SHORT_CAP];
  char acPermMode[BF_CHAT_SHORT_CAP];
  char acServiceTier[BF_CHAT_SHORT_CAP];
  char acAvatarJson[512];
  bool_t bPinned;
  bool_t bHandoffSummary;
  int32 i32SortOrder;
  char acExecDeviceID[BF_CHAT_DEV_CAP];
  char acOrgRole[BF_CHAT_ORG_ROLE_CAP];
  uint32 u32VaultFillMask;
  char acDmConvUid[BF_CHAT_UID_CAP];
  bf_chat_bot_create_out_st stOut;
  bf_chat_bot_create_cb pfDone;
  void *pvUser;
} bot_create_job_st;

static int bf_chat__db_fork_prepare(dm_in dm_db_st *pstDb, dm_io bot_create_job_st *pstJ,
                                    dm_in int64 i64Now)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64SrcProjID = 0;
  int64 i64SrcRoleID = 0;
  char acSrcRole[BF_CHAT_NAME_CAP] = "";
  char acRoleName[BF_CHAT_NAME_CAP] = "";
  char acRolePrompt[BF_CHAT_ROLE_PROMPT_CAP] = "";
  char acMcpBindings[BF_CHAT_MCP_BINDINGS_CAP] = "";
  int iRc = DM_OK;

  iRc =
      dm_db_prep(pstDb, "SELECT proj_id, role_id, role_name FROM chat_bot WHERE id=?1;", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ForkFromBotID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  i64SrcProjID = dm_db_col_int64(pstStmt, 0);
  i64SrcRoleID = dm_db_col_int64(pstStmt, 1);
  bf_chat__copy_str(acSrcRole, sizeof(acSrcRole), dm_db_col_text(pstStmt, 2));
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if (i64SrcProjID != pstJ->i64ProjID)
  {
    return DM_NOT_FOUND;
  }
  if (DM_FALSE == pstJ->bHasRole)
  {
    bf_chat__copy_str(pstJ->acRole, sizeof(pstJ->acRole), acSrcRole);
  }
  if ((pstJ->i64RoleID > 0) || (i64SrcRoleID <= 0))
  {
    return DM_OK;
  }

  iRc = dm_db_prep(pstDb,
                   "SELECT name, role_prompt, COALESCE(mcp_bindings_json, '[]') "
                   "FROM chat_role WHERE id=?1;",
                   &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstStmt, 1, i64SrcRoleID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    return (DM_OK == iRc) ? DM_OK : iRc;
  }
  bf_chat__copy_str(acRoleName, sizeof(acRoleName), dm_db_col_text(pstStmt, 0));
  bf_chat__copy_str(acRolePrompt, sizeof(acRolePrompt), dm_db_col_text(pstStmt, 1));
  bf_chat__copy_str(acMcpBindings, sizeof(acMcpBindings), dm_db_col_text(pstStmt, 2));
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  bf_chat__gen_uuid(pstJ->acClonedRoleUid, sizeof(pstJ->acClonedRoleUid));
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_role (role_uid, proj_id, name, role_prompt, "
                   "mcp_bindings_json, created_ms, updated_ms) "
                   "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?6);",
                   &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_text(pstStmt, 1, pstJ->acClonedRoleUid, -1);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
  (void)dm_db_bind_text(pstStmt, 3, acRoleName, -1);
  (void)dm_db_bind_text(pstStmt, 4, acRolePrompt, -1);
  (void)dm_db_bind_text(pstStmt, 5, ('\0' != acMcpBindings[0]) ? acMcpBindings : "[]", -1);
  (void)dm_db_bind_int64(pstStmt, 6, i64Now);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
  {
    pstJ->i64RoleID = dm_db_last_rowid(pstDb);
  }
  return iRc;
}

static int bf_chat__db_fork_copy_mem(dm_in dm_db_st *pstDb, dm_in int64 i64NewBotID,
                                     dm_in int64 i64SrcBotID, dm_in int64 i64Now,
                                     dm_out bool_t *pbCopied)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "INSERT OR REPLACE INTO chat_mem_bot (bot_id, content, updated_ms) "
                   "SELECT ?1, content, ?2 FROM chat_mem_bot "
                   "WHERE bot_id = ?3 AND content != '';",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64NewBotID);
  (void)dm_db_bind_int64(pstStmt, 2, i64Now);
  (void)dm_db_bind_int64(pstStmt, 3, i64SrcBotID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if ((DM_OK == iRc) && (dm_db_changes(pstDb) > 0) && (NULL != pbCopied))
  {
    *pbCopied = DM_TRUE;
  }
  return iRc;
}

static int bf_chat__bot_create_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bot_create_job_st *pstJ = (bot_create_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  bf_bot_bind_patch_st stPatch;
  char acConvUid[BF_CHAT_UID_CAP];
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  bf_chat__gen_uuid(pstJ->stOut.acBotUID, sizeof(pstJ->stOut.acBotUID));
  bf_chat__copy_str(pstJ->stOut.acExecDeviceID, sizeof(pstJ->stOut.acExecDeviceID),
                    pstJ->acExecDeviceID);
  pstJ->stOut.i64BindEpoch = 1;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if (pstJ->i64ForkFromBotID > 0)
  {
    iRc = bf_chat__db_fork_prepare(pstDb, pstJ, i64Now);
  }

  if (DM_OK == iRc)
  {
    iRc =
        dm_db_prep(pstDb,
                   "INSERT INTO chat_bot "
                   "(bot_uid, proj_id, role_id, group_id, name, role_name, avatar_json, pinned, "
                   " hidden, sort_order, handoff_summary, exec_device_id, bind_epoch, "
                   " created_ms, updated_ms, org_role, vault_fill_mask) "
                   "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 0, 0, ?9, ?10, 1, ?11, ?11, ?12, ?13);",
                   &pstStmt);
  }
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->stOut.acBotUID, -1);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64RoleID);
    (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64GroupID);
    (void)dm_db_bind_text(pstStmt, 5, pstJ->acName, -1);
    (void)dm_db_bind_text(pstStmt, 6, pstJ->acRole, -1);
    (void)dm_db_bind_text(pstStmt, 7, pstJ->acAvatarJson, -1);
    (void)dm_db_bind_int(pstStmt, 8, pstJ->bPinned ? 1 : 0);
    (void)dm_db_bind_int(pstStmt, 9, pstJ->bHandoffSummary ? 1 : 0);
    (void)dm_db_bind_text(pstStmt, 10, pstJ->acExecDeviceID, -1);
    (void)dm_db_bind_int64(pstStmt, 11, i64Now);
    (void)dm_db_bind_text(pstStmt, 12, bf_chat__normalize_org_role(pstJ->acOrgRole), -1);
    (void)dm_db_bind_int(pstStmt, 13, (int)(pstJ->u32VaultFillMask & BF_VAULT_FILL_ALL));
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if (DM_OK == iRc)
    {
      pstJ->stOut.i64BotID = dm_db_last_rowid(pstDb);
      pstJ->stOut.i64RoleID = pstJ->i64RoleID;
      pstJ->i32SortOrder = 0;
    }
  }

  if (DM_OK == iRc)
  {
    memset(&stPatch, 0, sizeof(stPatch));
    stPatch.u32Mask = BF_BIND_MASK_VENDOR | BF_BIND_MASK_MODEL | BF_BIND_MASK_EFFORT |
                      BF_BIND_MASK_PERM_MODE | BF_BIND_MASK_SERVICE_TIER | BF_BIND_MASK_ENABLED;
    stPatch.i64BotID = pstJ->stOut.i64BotID;
    bf_chat__copy_str(stPatch.acDeviceID, sizeof(stPatch.acDeviceID), pstJ->acExecDeviceID);
    bf_chat__copy_str(stPatch.acVendor, sizeof(stPatch.acVendor), pstJ->acVendor);
    bf_chat__copy_str(stPatch.acModel, sizeof(stPatch.acModel), pstJ->acModel);
    bf_chat__copy_str(stPatch.acEffort, sizeof(stPatch.acEffort), pstJ->acEffort);
    bf_chat__copy_str(stPatch.acPermMode, sizeof(stPatch.acPermMode), pstJ->acPermMode);
    bf_chat__copy_str(stPatch.acServiceTier, sizeof(stPatch.acServiceTier), pstJ->acServiceTier);
    stPatch.bEnabled = DM_TRUE;
    iRc = bf_chat__db_upsert_bind_masked(pstDb, &stPatch, i64Now);
  }

  /* 自动创建默认人机单聊会话 dm_human */
  if (DM_OK == iRc)
  {
    bf_chat__gen_uuid(acConvUid, sizeof(acConvUid));
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_conv (conv_uid, proj_id, kind, title, group_id, pinned, "
                     "dissolved, last_seq, last_read_seq, last_msg_ms, created_ms, updated_ms) "
                     "VALUES (?1, ?2, 'dm_human', ?3, ?4, 0, 0, 0, 0, 0, ?5, ?5);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, acConvUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acName, -1);
      (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64GroupID);
      (void)dm_db_bind_int64(pstStmt, 5, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
      if (DM_OK == iRc)
      {
        pstJ->stOut.i64DmConvID = dm_db_last_rowid(pstDb);
        bf_chat__copy_str(pstJ->acDmConvUid, sizeof(pstJ->acDmConvUid), acConvUid);
        bf_chat__conv_cache_upsert(pstJ->stOut.i64DmConvID, acConvUid);
      }
    }
  }

  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_conv_member (conv_id, bot_id, joined_ms) "
                     "VALUES (?1, ?2, ?3);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->stOut.i64DmConvID);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->stOut.i64BotID);
      (void)dm_db_bind_int64(pstStmt, 3, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }

  if ((DM_OK == iRc) && (pstJ->i64ForkFromBotID > 0))
  {
    iRc = bf_chat__db_fork_copy_mem(pstDb, pstJ->stOut.i64BotID, pstJ->i64ForkFromBotID, i64Now,
                                    &pstJ->bCopiedMem);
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

static void bf_chat__bot_emit_created_push(dm_in const bot_create_job_st *pstJ)
{
  bf_chat_strbuf_st stSb;
  char acNum[224];

  if (pstJ->stOut.i64DmConvID > 0)
  {
    bf_chat__sb_init(&stSb);
    (void)snprintf(acNum, sizeof(acNum),
                   "{\"event\":\"conv_created\",\"conv_id\":%lld,\"proj_id\":%lld,"
                   "\"kind\":\"dm_human\",\"title\":\"",
                   (long long)pstJ->stOut.i64DmConvID, (long long)pstJ->i64ProjID);
    if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acNum)) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acName)))
    {
      (void)snprintf(acNum, sizeof(acNum), "\",\"member_bot_ids\":[%lld]}",
                     (long long)pstJ->stOut.i64BotID);
      if (DM_OK == bf_chat__sb_append_cstr(&stSb, acNum))
      {
        bf_chat__emit_push(BF_CHAT_TOPIC_CONV, "conv.create", stSb.pcBuf);
      }
    }
    bf_chat__sb_free(&stSb);
  }

  bf_chat__sb_init(&stSb);
  (void)snprintf(acNum, sizeof(acNum),
                 "{\"event\":\"bot_created\",\"kind\":\"bot_created\",\"bot_id\":%lld,"
                 "\"bot_uid\":\"",
                 (long long)pstJ->stOut.i64BotID);
  if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acNum)) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->stOut.acBotUID)))
  {
    (void)snprintf(
        acNum, sizeof(acNum), "\",\"proj_id\":%lld,\"group_id\":%lld,\"role_id\":%lld,\"name\":\"",
        (long long)pstJ->i64ProjID, (long long)pstJ->i64GroupID, (long long)pstJ->stOut.i64RoleID);
    if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acNum)) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acName)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"role\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acRole)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"vendor\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acVendor)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"model\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acModel)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"effort\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acEffort)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"perm_mode\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acPermMode)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"service_tier\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acServiceTier)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"avatar_json\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acAvatarJson)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"exec_device_id\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->stOut.acExecDeviceID)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"org_role\":\"")) &&
        (DM_OK ==
         bf_chat__sb_append_json_escaped(&stSb, bf_chat__normalize_org_role(pstJ->acOrgRole))))
    {
      (void)snprintf(acNum, sizeof(acNum),
                     "\",\"dm_conv_id\":%lld,\"pinned\":%s,\"hidden\":false,"
                     "\"sort_order\":%d,\"bind_epoch\":%lld,\"handoff_summary\":%s,"
                     "\"vault_fill_mask\":%u,\"vault_fill_term\":%s,\"vault_fill_browser\":%s}",
                     (long long)pstJ->stOut.i64DmConvID, pstJ->bPinned ? "true" : "false",
                     (int)pstJ->i32SortOrder, (long long)pstJ->stOut.i64BindEpoch,
                     pstJ->bHandoffSummary ? "true" : "false",
                     (unsigned)(pstJ->u32VaultFillMask & BF_VAULT_FILL_ALL),
                     (0u != (pstJ->u32VaultFillMask & BF_VAULT_FILL_TERM)) ? "true" : "false",
                     (0u != (pstJ->u32VaultFillMask & BF_VAULT_FILL_BROWSER)) ? "true" : "false");
      if (DM_OK == bf_chat__sb_append_cstr(&stSb, acNum))
      {
        bf_chat__emit_push(BF_CHAT_TOPIC_BOT, "bot.create", stSb.pcBuf);
      }
    }
  }
  bf_chat__sb_free(&stSb);
}

static void bf_chat__audit_vault_perm_change(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                             dm_in const char *pcBotUid, dm_in uint32 u32OldMask,
                                             dm_in uint32 u32NewMask)
{
  const char *pcAct = "update";
  char acNote[64];

  if (u32OldMask == u32NewMask)
    return;
  if ((0u == (u32OldMask & ~u32NewMask)) && (0u != (u32NewMask & ~u32OldMask)))
    pcAct = "grant";
  else if ((0u == (u32NewMask & ~u32OldMask)) && (0u != (u32OldMask & ~u32NewMask)))
    pcAct = "revoke";
  (void)snprintf(acNote, sizeof(acNote), "old=%u new=%u", (unsigned)u32OldMask,
                 (unsigned)u32NewMask);
  (void)gate_audit_record_ex(i64ProjID, i64BotID, 0, "vault_perm", pcAct, "human", "rpc",
                             (NULL != pcBotUid) ? pcBotUid : "", acNote);
}

static void bf_chat__bot_create_done(dm_in int iRc, dm_io void *pvUser)
{
  bot_create_job_st *pstJ = (bot_create_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    bf_chat__cache_upsert(pstJ->stOut.i64BotID, pstJ->stOut.acBotUID, pstJ->i64ProjID,
                          pstJ->stOut.acExecDeviceID, pstJ->stOut.i64BindEpoch, pstJ->acVendor);
    bf_chat__cache_set_org_role(pstJ->stOut.i64BotID, pstJ->acOrgRole);
    bf_chat__cache_set_vault_fill_mask(pstJ->stOut.i64BotID, pstJ->u32VaultFillMask);
    if (0u != pstJ->u32VaultFillMask)
      bf_chat__audit_vault_perm_change(pstJ->i64ProjID, pstJ->stOut.i64BotID, pstJ->stOut.acBotUID,
                                       0u, pstJ->u32VaultFillMask);
    if ('\0' != pstJ->acClonedRoleUid[0])
    {
      bf_chat__notify_sync_change("role", pstJ->acClonedRoleUid, NULL);
    }
    bf_chat__notify_sync_change("bot", pstJ->stOut.acBotUID, NULL);
    if ('\0' != pstJ->acDmConvUid[0])
      bf_chat__notify_sync_change("conv", pstJ->acDmConvUid, NULL);
    if (DM_TRUE == pstJ->bCopiedMem)
    {
      bf_chat__notify_sync_change("mem_bot", pstJ->stOut.acBotUID, NULL);
    }
    bf_chat__bot_emit_created_push(pstJ);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_bot_create(dm_in const bf_chat_bot_create_in_st *pstIn,
                       dm_in bf_chat_bot_create_cb pfDone, dm_io void *pvUser)
{
  bot_create_job_st *pstJ = NULL;
  const char *pcVendor = NULL;
  const char *pcEffort = NULL;
  const char *pcPerm = NULL;
  const char *pcTier = NULL;
  const bf_cat_vendor_st *pstVen = NULL;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64ProjID <= 0) || bf_chat__str_blank(pstIn->pcName) ||
      (pstIn->u32VaultFillMask > BF_VAULT_FILL_ALL))
  {
    return DM_INVALID;
  }
  pcVendor = ((NULL != pstIn->pcVendor) && ('\0' != pstIn->pcVendor[0])) ? pstIn->pcVendor : "agy";
  pstVen = bf_cat_vendor_by_id(pcVendor);
  if (NULL == pstVen)
  {
    return DM_INVALID;
  }
  pcEffort = ((NULL != pstIn->pcEffort) && ('\0' != pstIn->pcEffort[0])) ? pstIn->pcEffort
                                                                         : pstVen->pcDefaultTier;
  pcPerm = ((NULL != pstIn->pcPermMode) && ('\0' != pstIn->pcPermMode[0]))
               ? pstIn->pcPermMode
               : pstVen->pcDefaultPermMode;
  pcTier = (NULL != pstIn->pcServiceTier) ? pstIn->pcServiceTier : "";

  if ((NULL != pstIn->pcOrgRole) && ('\0' != pstIn->pcOrgRole[0]) &&
      (DM_FALSE == bf_chat__org_role_valid(pstIn->pcOrgRole)))
  {
    return BF_CHAT_E_FOREMAN_INVALID;
  }
  iRc = bf_chat__validate_vendor_cfg(pcVendor, pcEffort, pcPerm, pcTier, NULL);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  pstJ = (bot_create_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = pstIn->i64ProjID;
  pstJ->i64RoleID = pstIn->i64RoleID;
  pstJ->i64GroupID = pstIn->i64GroupID;
  bf_chat__copy_str(pstJ->acName, sizeof(pstJ->acName), pstIn->pcName);
  if (NULL != pstIn->pcRole)
  {
    pstJ->bHasRole = DM_TRUE;
    bf_chat__copy_str(pstJ->acRole, sizeof(pstJ->acRole), pstIn->pcRole);
  }
  pstJ->i64ForkFromBotID = pstIn->i64ForkFromBotID;
  bf_chat__copy_str(pstJ->acVendor, sizeof(pstJ->acVendor), pcVendor);
  bf_chat__copy_str(pstJ->acModel, sizeof(pstJ->acModel),
                    ((NULL != pstIn->pcModel) && ('\0' != pstIn->pcModel[0]))
                        ? pstIn->pcModel
                        : pstVen->pcDefaultModel);
  bf_chat__copy_str(pstJ->acEffort, sizeof(pstJ->acEffort), pcEffort);
  bf_chat__copy_str(pstJ->acPermMode, sizeof(pstJ->acPermMode), pcPerm);
  bf_chat__copy_str(pstJ->acServiceTier, sizeof(pstJ->acServiceTier), pcTier);
  bf_chat__copy_str(pstJ->acAvatarJson, sizeof(pstJ->acAvatarJson),
                    bf_chat__normalize_avatar_json(pstIn->pcAvatarJson));
  pstJ->bPinned = pstIn->bPinned;
  pstJ->bHandoffSummary = pstIn->bHandoffSummary ? DM_TRUE : DM_FALSE;
  bf_chat__copy_str(pstJ->acExecDeviceID, sizeof(pstJ->acExecDeviceID),
                    ((NULL != pstIn->pcExecDeviceID) && ('\0' != pstIn->pcExecDeviceID[0]))
                        ? pstIn->pcExecDeviceID
                        : g_stBfChatMgr.acLocalDeviceID);
  bf_chat__copy_str(pstJ->acOrgRole, sizeof(pstJ->acOrgRole),
                    ((NULL != pstIn->pcOrgRole) && ('\0' != pstIn->pcOrgRole[0]))
                        ? pstIn->pcOrgRole
                        : BF_CHAT_ORG_ROLE_WORKER);
  pstJ->u32VaultFillMask = pstIn->u32VaultFillMask & BF_VAULT_FILL_ALL;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_chat__bot_create_db_job, bf_chat__bot_create_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct bot_update_job
{
  int64 i64BotID;
  uint32 u32BotMask;
  char acName[BF_CHAT_NAME_CAP];
  char acRole[BF_CHAT_NAME_CAP];
  int64 i64GroupID;
  int64 i64RoleID;
  char acAvatarJson[512];
  bool_t bPinned;
  bool_t bHidden;
  int32 i32SortOrder;
  bool_t bHandoffSummary;
  char acOrgRole[BF_CHAT_ORG_ROLE_CAP];
  char acParentBotUID[BF_CHAT_UID_CAP];
  uint32 u32VaultFillMask;
  bool_t bVaultFillTerm;
  bool_t bVaultFillBrowser;
  uint32 u32OldVaultFillMask;
  int64 i64OldRoleID;
  bool_t bIsManagerSnap; /* 主线程预先采样，严禁 DB 线程调无锁钩子 */
  bf_bot_bind_patch_st stBindPatch;
  bf_chat_detached_bot_st astDetached[BF_CHAT_DETACH_NOTIFY_MAX];
  uint32 u32DetachedCount;
  bf_chat_bot_st stOut;
  bf_chat_bot_get_cb pfDone;
  void *pvUser;
} bot_update_job_st;

static int bf_chat__bot_update_apply_db(dm_in dm_db_st *pstDb, dm_in const bot_update_job_st *pstJ,
                                        dm_io bf_chat_bot_st *pstCur, dm_in bool_t bWillBeForeman,
                                        dm_in int64 i64Now)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_NAME))
  {
    bf_chat__copy_str(pstCur->acName, sizeof(pstCur->acName), pstJ->acName);
  }
  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_GROUP))
  {
    pstCur->i64GroupID = pstJ->i64GroupID;
  }
  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_ROLE))
  {
    pstCur->i64RoleID = pstJ->i64RoleID;
  }
  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_AVATAR))
  {
    bf_chat__copy_str(pstCur->acAvatarJson, sizeof(pstCur->acAvatarJson), pstJ->acAvatarJson);
  }
  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_PINNED))
  {
    pstCur->bPinned = pstJ->bPinned;
  }
  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_HIDDEN))
  {
    pstCur->bHidden = pstJ->bHidden;
  }
  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_SORT))
  {
    pstCur->i32SortOrder = pstJ->i32SortOrder;
  }
  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_HANDOFF))
  {
    pstCur->bHandoffSummary = pstJ->bHandoffSummary;
  }
  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_ROLE_NAME))
  {
    bf_chat__copy_str(pstCur->acRole, sizeof(pstCur->acRole), pstJ->acRole);
  }
  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_ORG_ROLE))
  {
    bf_chat__copy_str(pstCur->acOrgRole, sizeof(pstCur->acOrgRole), pstJ->acOrgRole);
  }
  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_PARENT_BOT_UID))
  {
    bf_chat__copy_str(pstCur->acParentBotUID, sizeof(pstCur->acParentBotUID), pstJ->acParentBotUID);
  }
  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_VAULT_FILL_MASK))
  {
    pstCur->u32VaultFillMask = pstJ->u32VaultFillMask & BF_VAULT_FILL_ALL;
  }
  else
  {
    if (0u != (pstJ->u32BotMask & BF_BOT_UPD_VAULT_FILL_TERM))
      pstCur->u32VaultFillMask = (DM_TRUE == pstJ->bVaultFillTerm)
                                     ? (pstCur->u32VaultFillMask | BF_VAULT_FILL_TERM)
                                     : (pstCur->u32VaultFillMask & ~BF_VAULT_FILL_TERM);
    if (0u != (pstJ->u32BotMask & BF_BOT_UPD_VAULT_FILL_BROWSER))
      pstCur->u32VaultFillMask = (DM_TRUE == pstJ->bVaultFillBrowser)
                                     ? (pstCur->u32VaultFillMask | BF_VAULT_FILL_BROWSER)
                                     : (pstCur->u32VaultFillMask & ~BF_VAULT_FILL_BROWSER);
  }
  if (DM_TRUE == bWillBeForeman)
  {
    pstCur->acParentBotUID[0] = '\0';
  }

  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_bot SET name=?1, group_id=?2, role_id=?3, avatar_json=?4, "
                   "pinned=?5, hidden=?6, sort_order=?7, handoff_summary=?8, role_name=?9, "
                   "org_role=?10, parent_bot_uid=?11, updated_ms=?12, vault_fill_mask=?13 "
                   "WHERE id=?14;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstCur->acName, -1);
    (void)dm_db_bind_int64(pstStmt, 2, pstCur->i64GroupID);
    (void)dm_db_bind_int64(pstStmt, 3, pstCur->i64RoleID);
    (void)dm_db_bind_text(pstStmt, 4, pstCur->acAvatarJson, -1);
    (void)dm_db_bind_int(pstStmt, 5, pstCur->bPinned ? 1 : 0);
    (void)dm_db_bind_int(pstStmt, 6, pstCur->bHidden ? 1 : 0);
    (void)dm_db_bind_int(pstStmt, 7, (int)pstCur->i32SortOrder);
    (void)dm_db_bind_int(pstStmt, 8, pstCur->bHandoffSummary ? 1 : 0);
    (void)dm_db_bind_text(pstStmt, 9, pstCur->acRole, -1);
    (void)dm_db_bind_text(pstStmt, 10, bf_chat__normalize_org_role(pstCur->acOrgRole), -1);
    (void)dm_db_bind_text(pstStmt, 11, pstCur->acParentBotUID, -1);
    (void)dm_db_bind_int64(pstStmt, 12, i64Now);
    (void)dm_db_bind_int(pstStmt, 13, (int)(pstCur->u32VaultFillMask & BF_VAULT_FILL_ALL));
    (void)dm_db_bind_int64(pstStmt, 14, pstJ->i64BotID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  return iRc;
}

static int bf_chat__bot_update_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bot_update_job_st *pstJ = (bot_update_job_st *)pvUser;
  bf_chat_bot_st stCur;
  int64 i64Now = bf_now_utc_ms();
  bool_t bIsMgr = DM_FALSE;
  bool_t bWasForeman = DM_FALSE;
  bool_t bWillBeForeman = DM_FALSE;
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = bf_chat__db_load_bot(pstDb, pstJ->i64BotID, &stCur);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  pstJ->u32OldVaultFillMask = stCur.u32VaultFillMask & BF_VAULT_FILL_ALL;
  pstJ->i64OldRoleID = stCur.i64RoleID;

  bIsMgr =
      bf_chat__db_is_proj_manager_bot(pstDb, stCur.i64ProjID, pstJ->i64BotID, pstJ->bIsManagerSnap);
  bWasForeman =
      (0 == strcmp(bf_chat__normalize_org_role(stCur.acOrgRole), BF_CHAT_ORG_ROLE_FOREMAN))
          ? DM_TRUE
          : DM_FALSE;
  bWillBeForeman =
      (0u != (pstJ->u32BotMask & BF_BOT_UPD_ORG_ROLE))
          ? ((0 == strcmp(bf_chat__normalize_org_role(pstJ->acOrgRole), BF_CHAT_ORG_ROLE_FOREMAN))
                 ? DM_TRUE
                 : DM_FALSE)
          : bWasForeman;

  /* 管理 Bot 强制禁止隐藏（04 册 §2.8；主线程快照 + DB 二次兜底） */
  if ((0u != (pstJ->u32BotMask & BF_BOT_UPD_HIDDEN)) && pstJ->bHidden && (DM_TRUE == bIsMgr))
  {
    dm_db_rollback(pstDb);
    return BF_CHAT_E_MANAGER_PROTECTED;
  }
  if ((0u != (pstJ->u32BotMask & BF_BOT_UPD_ORG_ROLE)) && (DM_TRUE == bWillBeForeman) &&
      ((DM_TRUE == stCur.bEphemeral) || (DM_TRUE == bIsMgr)))
  {
    dm_db_rollback(pstDb);
    return BF_CHAT_E_FOREMAN_INVALID;
  }
  if (0u != (pstJ->u32BotMask & BF_BOT_UPD_PARENT_BOT_UID))
  {
    iRc = bf_chat__db_validate_parent_foreman(pstDb, &stCur, bIsMgr, bWillBeForeman,
                                              pstJ->acParentBotUID);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
  }

  /* BF-613: 临时分身禁止通过普通 update 隐藏（应走 retire）或绕过配额直接取消隐藏（应走 wake） */
  if ((DM_TRUE == stCur.bEphemeral) && (0u != (pstJ->u32BotMask & BF_BOT_UPD_HIDDEN)))
  {
    if (DM_TRUE == pstJ->bHidden)
    {
      dm_db_rollback(pstDb);
      return DM_INVALID;
    }
    if (stCur.i64RetiredMs > 0)
    {
      dm_db_rollback(pstDb);
      return BF_CHAT_E_WORKER_RETIRED;
    }
  }

  if (0u != pstJ->u32BotMask)
  {
    iRc = bf_chat__bot_update_apply_db(pstDb, pstJ, &stCur, bWillBeForeman, i64Now);
    if ((DM_OK == iRc) && (DM_TRUE == bWasForeman) && (DM_FALSE == bWillBeForeman))
    {
      iRc = bf_chat__db_clear_foreman_children(pstDb, stCur.i64ProjID, stCur.acBotUID, i64Now,
                                               pstJ->astDetached, BF_CHAT_DETACH_NOTIFY_MAX,
                                               &pstJ->u32DetachedCount);
    }
  }

  /* 仅在显式置位绑定掩码时才写绑定表（BF-268 防回退） */
  if ((DM_OK == iRc) && (0u != pstJ->stBindPatch.u32Mask))
  {
    pstJ->stBindPatch.i64BotID = pstJ->i64BotID;
    if ('\0' == pstJ->stBindPatch.acDeviceID[0])
    {
      bf_chat__copy_str(pstJ->stBindPatch.acDeviceID, sizeof(pstJ->stBindPatch.acDeviceID),
                        stCur.acExecDeviceID);
    }
    iRc = bf_chat__db_upsert_bind_masked(pstDb, &pstJ->stBindPatch, i64Now);
  }

  if (DM_OK == iRc)
  {
    iRc = bf_chat__db_load_bot(pstDb, pstJ->i64BotID, &pstJ->stOut);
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

static void bf_chat__bot_clear_error_presence(dm_in int64 i64BotID, dm_in uint32 u32BindMask)
{
  bf_push_presence_st stCurPres;

  if ((i64BotID <= 0) || (0u == (u32BindMask & (BF_BIND_MASK_VENDOR | BF_BIND_MASK_MODEL))))
  {
    return;
  }
  memset(&stCurPres, 0, sizeof(stCurPres));
  if ((DM_OK == push_presence_get(i64BotID, &stCurPres)) && (BF_BOT_ST_ERROR == stCurPres.eState))
  {
    bf_push_presence_set_st stIdle;
    memset(&stIdle, 0, sizeof(stIdle));
    stIdle.i64BotID = i64BotID;
    stIdle.eState = BF_BOT_ST_IDLE;
    (void)push_presence_set(&stIdle);
  }
}

static void bf_chat__bot_update_done(dm_in int iRc, dm_io void *pvUser)
{
  bot_update_job_st *pstJ = (bot_update_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    pstJ->stOut.bPaused = bf_chat__is_bot_paused(pstJ->stOut.i64ID);
    bf_chat__cache_upsert(pstJ->stOut.i64ID, pstJ->stOut.acBotUID, pstJ->stOut.i64ProjID,
                          pstJ->stOut.acExecDeviceID, pstJ->stOut.i64BindEpoch,
                          pstJ->stOut.acVendor);
    bf_chat__cache_set_org_role(pstJ->stOut.i64ID, pstJ->stOut.acOrgRole);
    bf_chat__cache_set_vault_fill_mask(pstJ->stOut.i64ID, pstJ->stOut.u32VaultFillMask);
    bf_chat__audit_vault_perm_change(pstJ->stOut.i64ProjID, pstJ->stOut.i64ID, pstJ->stOut.acBotUID,
                                     pstJ->u32OldVaultFillMask,
                                     pstJ->stOut.u32VaultFillMask & BF_VAULT_FILL_ALL);
    bf_chat__bot_clear_error_presence(pstJ->stOut.i64ID, pstJ->stBindPatch.u32Mask);
    bf_chat__notify_sync_change("bot", pstJ->stOut.acBotUID, NULL);
    if ((pstJ->stOut.i64RoleID != pstJ->i64OldRoleID) &&
        (NULL != g_stBfChatMgr.stHooks.pfOnRoleMcpChanged))
      g_stBfChatMgr.stHooks.pfOnRoleMcpChanged(pstJ->stOut.i64ProjID, pstJ->stOut.i64ID,
                                               pstJ->stOut.i64RoleID, "bot_role_switch");
    bf_chat__emit_bot_updated_push(&pstJ->stOut);
    if (pstJ->u32DetachedCount > 0u)
    {
      bf_chat__emit_detached_children(pstJ->stOut.i64ProjID, pstJ->astDetached,
                                      pstJ->u32DetachedCount);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_bot_update(dm_in const bf_chat_bot_update_in_st *pstIn, dm_in bf_chat_bot_get_cb pfDone,
                       dm_io void *pvUser)
{
  bot_update_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64BotID <= 0))
  {
    return DM_INVALID;
  }
  if ((0u != (pstIn->u32BotMask & BF_BOT_UPD_NAME)) && bf_chat__str_blank(pstIn->pcName))
  {
    return DM_INVALID;
  }
  if ((0u != (pstIn->u32BotMask & BF_BOT_UPD_ORG_ROLE)) &&
      (DM_FALSE == bf_chat__org_role_valid(pstIn->pcOrgRole)))
  {
    return BF_CHAT_E_FOREMAN_INVALID;
  }
  if (((0u != (pstIn->u32BotMask & BF_BOT_UPD_VAULT_FILL_MASK)) ||
       (DM_TRUE == pstIn->bHasVaultFillMask)) &&
      (pstIn->u32VaultFillMask > BF_VAULT_FILL_ALL))
  {
    return DM_INVALID;
  }

  pstJ = (bot_update_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = pstIn->i64BotID;
  pstJ->u32BotMask = pstIn->u32BotMask;
  if (NULL != pstIn->pcName)
  {
    bf_chat__copy_str(pstJ->acName, sizeof(pstJ->acName), pstIn->pcName);
  }
  if (NULL != pstIn->pcRole)
  {
    bf_chat__copy_str(pstJ->acRole, sizeof(pstJ->acRole), pstIn->pcRole);
  }
  pstJ->i64GroupID = pstIn->i64GroupID;
  pstJ->i64RoleID = pstIn->i64RoleID;
  if (0u != (pstIn->u32BotMask & BF_BOT_UPD_AVATAR))
  {
    bf_chat__copy_str(pstJ->acAvatarJson, sizeof(pstJ->acAvatarJson),
                      bf_chat__normalize_avatar_json(pstIn->pcAvatarJson));
  }
  else if (NULL != pstIn->pcAvatarJson)
  {
    bf_chat__copy_str(pstJ->acAvatarJson, sizeof(pstJ->acAvatarJson), pstIn->pcAvatarJson);
  }
  pstJ->bPinned = pstIn->bPinned;
  pstJ->bHidden = pstIn->bHidden;
  pstJ->i32SortOrder = pstIn->i32SortOrder;
  pstJ->bHandoffSummary = pstIn->bHandoffSummary;
  if (0u != (pstIn->u32BotMask & BF_BOT_UPD_ORG_ROLE))
  {
    bf_chat__copy_str(pstJ->acOrgRole, sizeof(pstJ->acOrgRole), pstIn->pcOrgRole);
  }
  if ((0u != (pstIn->u32BotMask & BF_BOT_UPD_PARENT_BOT_UID)) ||
      (DM_TRUE == pstIn->bSetParentBotUID))
  {
    pstJ->u32BotMask |= BF_BOT_UPD_PARENT_BOT_UID;
    bf_chat__copy_str(pstJ->acParentBotUID, sizeof(pstJ->acParentBotUID),
                      (NULL != pstIn->pcParentBotUID) ? pstIn->pcParentBotUID : "");
  }
  if ((0u != (pstIn->u32BotMask & BF_BOT_UPD_VAULT_FILL_MASK)) ||
      (DM_TRUE == pstIn->bHasVaultFillMask))
  {
    pstJ->u32BotMask |= BF_BOT_UPD_VAULT_FILL_MASK;
    pstJ->u32VaultFillMask = pstIn->u32VaultFillMask & BF_VAULT_FILL_ALL;
  }
  if ((0u != (pstIn->u32BotMask & BF_BOT_UPD_VAULT_FILL_TERM)) ||
      (DM_TRUE == pstIn->bHasVaultFillTerm))
  {
    pstJ->u32BotMask |= BF_BOT_UPD_VAULT_FILL_TERM;
    pstJ->bVaultFillTerm = pstIn->bVaultFillTerm;
  }
  if ((0u != (pstIn->u32BotMask & BF_BOT_UPD_VAULT_FILL_BROWSER)) ||
      (DM_TRUE == pstIn->bHasVaultFillBrowser))
  {
    pstJ->u32BotMask |= BF_BOT_UPD_VAULT_FILL_BROWSER;
    pstJ->bVaultFillBrowser = pstIn->bVaultFillBrowser;
  }
  {
    bf_chat_rt_snap_st stSnap;
    bf_chat__snap_capture(&stSnap, pstIn->i64BotID);
    pstJ->bIsManagerSnap = bf_chat__snap_is_manager(&stSnap, pstIn->i64BotID);
  }
  pstJ->stBindPatch = pstIn->stBindPatch;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_chat__bot_update_db_job, bf_chat__bot_update_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct bot_del_job
{
  int64 i64BotID;
  int64 i64ProjID;
  bool_t bIsManagerSnap; /* 主线程预先采样，严禁 DB 线程调无锁钩子 */
  char acBotUid[BF_CHAT_UID_CAP];
  bf_chat_detached_bot_st astDetached[BF_CHAT_DETACH_NOTIFY_MAX];
  uint32 u32DetachedCount;
  bf_chat_rc_cb pfDone;
  void *pvUser;
} bot_del_job_st;

static int bf_chat__bot_del_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bot_del_job_st *pstJ = (bot_del_job_st *)pvUser;
  bf_chat_bot_st stCur;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = bf_chat__db_load_bot(pstDb, pstJ->i64BotID, &stCur);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  if (DM_TRUE ==
      bf_chat__db_is_proj_manager_bot(pstDb, stCur.i64ProjID, pstJ->i64BotID, pstJ->bIsManagerSnap))
  {
    dm_db_rollback(pstDb);
    return BF_CHAT_E_MANAGER_PROTECTED;
  }
  pstJ->i64ProjID = stCur.i64ProjID;
  bf_chat__copy_str(pstJ->acBotUid, sizeof(pstJ->acBotUid), stCur.acBotUID);

  /* 删除 Bot 元数据与绑定，保留 chat_msg 历史记录 */
  if (DM_OK == dm_db_prep(pstDb, "DELETE FROM chat_bot_device_binding WHERE bot_id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb, "DELETE FROM chat_mem_bot WHERE bot_id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb, "DELETE FROM chat_session_ref WHERE bot_id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb, "DELETE FROM chat_unread_pending WHERE bot_id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
    (void)dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  iRc = bf_chat__db_clear_foreman_children(pstDb, stCur.i64ProjID, stCur.acBotUID, bf_now_utc_ms(),
                                           pstJ->astDetached, BF_CHAT_DETACH_NOTIFY_MAX,
                                           &pstJ->u32DetachedCount);
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM chat_bot WHERE id=?1;", &pstStmt);
  }
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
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

static void bf_chat__bot_del_done(dm_in int iRc, dm_io void *pvUser)
{
  bot_del_job_st *pstJ = (bot_del_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    char acPush[160];
    bf_chat__cache_remove(pstJ->i64BotID);
    if (NULL != g_stBfChatMgr.stHooks.pfOnSessionReset)
    {
      g_stBfChatMgr.stHooks.pfOnSessionReset(pstJ->i64BotID, 0, 0u, g_stBfChatMgr.stHooks.pvUser);
    }
    bf_chat__notify_sync_delete("bot", pstJ->acBotUid);
    (void)snprintf(acPush, sizeof(acPush),
                   "{\"event\":\"bot_deleted\",\"bot_id\":%lld,\"proj_id\":%lld}",
                   (long long)pstJ->i64BotID, (long long)pstJ->i64ProjID);
    bf_chat__emit_push(BF_CHAT_TOPIC_BOT, "bot.delete", acPush);
    if (pstJ->u32DetachedCount > 0u)
    {
      bf_chat__emit_detached_children(pstJ->i64ProjID, pstJ->astDetached, pstJ->u32DetachedCount);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_bot_delete(dm_in int64 i64BotID, dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  bot_del_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (bot_del_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  {
    bf_chat_rt_snap_st stSnap;
    bf_chat__snap_capture(&stSnap, i64BotID);
    pstJ->bIsManagerSnap = bf_chat__snap_is_manager(&stSnap, i64BotID);
  }
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__bot_del_db_job, bf_chat__bot_del_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct bot_get_job
{
  int64 i64BotID;
  bf_chat_bot_st stOut;
  bf_chat_bot_get_cb pfDone;
  void *pvUser;
} bot_get_job_st;

static int bf_chat__bot_get_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bot_get_job_st *pstJ = (bot_get_job_st *)pvUser;
  return bf_chat__db_load_bot(pstDb, pstJ->i64BotID, &pstJ->stOut);
}

static void bf_chat__bot_get_done(dm_in int iRc, dm_io void *pvUser)
{
  bot_get_job_st *pstJ = (bot_get_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    pstJ->stOut.bPaused = bf_chat__is_bot_paused(pstJ->stOut.i64ID);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_bot_get(dm_in int64 i64BotID, dm_in bf_chat_bot_get_cb pfDone, dm_io void *pvUser)
{
  bot_get_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (bot_get_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__bot_get_db_job, bf_chat__bot_get_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct bot_list_job
{
  int64 i64ProjID;
  bool_t bIncludeHidden;
  bf_chat_bot_st *pastBots;
  uint32 u32Count;
  bf_chat_bot_list_cb pfDone;
  void *pvUser;
} bot_list_job_st;

static int bf_chat__bot_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bot_list_job_st *pstJ = (bot_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cap = 128u;
  int iRc = DM_OK;

  pstJ->pastBots =
      (bf_chat_bot_st *)dm_calloc_tag(u32Cap, sizeof(bf_chat_bot_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pastBots)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id FROM chat_bot "
                   "WHERE proj_id=?1 AND NOT (ephemeral = 1 AND retired_ms > 0) "
                   "  AND (?2=1 OR hidden=0) "
                   "ORDER BY hidden ASC, pinned DESC, sort_order ASC, id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  (void)dm_db_bind_int(pstStmt, 2, pstJ->bIncludeHidden ? 1 : 0);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (pstJ->u32Count < u32Cap))
  {
    int64 i64ID = dm_db_col_int64(pstStmt, 0);
    if (DM_OK == bf_chat__db_load_bot(pstDb, i64ID, &pstJ->pastBots[pstJ->u32Count]))
    {
      pstJ->u32Count++;
    }
  }
  dm_db_finalize(pstStmt);
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static void bf_chat__bot_list_done(dm_in int iRc, dm_io void *pvUser)
{
  bot_list_job_st *pstJ = (bot_list_job_st *)pvUser;
  if ((DM_OK == iRc) && (NULL != pstJ->pastBots))
  {
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
    {
      pstJ->pastBots[u32I].bPaused = bf_chat__is_bot_paused(pstJ->pastBots[u32I].i64ID);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pastBots, pstJ->u32Count, pstJ->pvUser);
  }
  if (NULL != pstJ->pastBots)
  {
    dm_free_tag(pstJ->pastBots);
  }
  dm_free_tag(pstJ);
}

int bf_chat_bot_list(dm_in int64 i64ProjID, dm_in bool_t bIncludeHidden,
                     dm_in bf_chat_bot_list_cb pfDone, dm_io void *pvUser)
{
  bot_list_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64ProjID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (bot_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->bIncludeHidden = bIncludeHidden;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__bot_list_db_job, bf_chat__bot_list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct bind_dev_job
{
  bf_bot_bind_patch_st stPatch;
  char acBotUid[BF_CHAT_UID_CAP];
  bf_chat_rc_cb pfDone;
  void *pvUser;
} bind_dev_job_st;

static int bf_chat__bind_dev_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bind_dev_job_st *pstJ = (bind_dev_job_st *)pvUser;
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf_chat__db_upsert_bind_masked(pstDb, &pstJ->stPatch, bf_now_utc_ms());
  if (DM_OK == iRc)
  {
    bf_chat_bot_st stBot;
    if (DM_OK == bf_chat__db_load_bot(pstDb, pstJ->stPatch.i64BotID, &stBot))
    {
      bf_chat__copy_str(pstJ->acBotUid, sizeof(pstJ->acBotUid), stBot.acBotUID);
    }
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void bf_chat__bind_dev_done(dm_in int iRc, dm_io void *pvUser)
{
  bind_dev_job_st *pstJ = (bind_dev_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    bf_chat__bot_clear_error_presence(pstJ->stPatch.i64BotID, pstJ->stPatch.u32Mask);
    if ('\0' != pstJ->acBotUid[0])
    {
      bf_chat__notify_sync_change("bot", pstJ->acBotUid, NULL);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_bot_bind_device(dm_in const bf_bot_bind_patch_st *pstPatch, dm_in bf_chat_rc_cb pfDone,
                            dm_io void *pvUser)
{
  bind_dev_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstPatch) || (pstPatch->i64BotID <= 0) || ('\0' == pstPatch->acDeviceID[0]))
  {
    return DM_INVALID;
  }
  pstJ = (bind_dev_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->stPatch = *pstPatch;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__bind_dev_db_job, bf_chat__bind_dev_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* 供 B5 / B3 调用的只读缓存查询与原子切机回调同步接口 */
int bf_chat_bot_get_exec_info(dm_in int64 i64BotID, dm_out char *pcExecDev, dm_in size_t uCap,
                              dm_out int64 *pi64BindEpoch, dm_out char *pcVendor,
                              dm_in size_t uVCap)
{
  uint32 u32I = 0u;
  if (i64BotID <= 0)
    return DM_INVALID;
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    if (g_stBfChatMgr.astExecCache[u32I].bUsed &&
        (g_stBfChatMgr.astExecCache[u32I].i64BotID == i64BotID))
    {
      const bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
      if ((NULL != pcExecDev) && (uCap > 0u))
        bf_chat__copy_str(pcExecDev, uCap, pstC->acExecDeviceID);
      if (NULL != pi64BindEpoch)
        *pi64BindEpoch = pstC->i64BindEpoch;
      if ((NULL != pcVendor) && (uVCap > 0u))
        bf_chat__copy_str(pcVendor, uVCap, pstC->acVendor);
      return DM_OK;
    }
  }
  return DM_NOT_FOUND;
}

typedef struct exec_switch_job
{
  int64 i64BotID;
  char acOldDeviceID[BF_CHAT_DEV_CAP];
  char acNewDeviceID[BF_CHAT_DEV_CAP];
  int64 i64ExpectedEpoch;
  int64 i64NewEpoch;
  bool_t bMirrorOnly;
  bool_t bChanged;
  char acVendor[BF_CHAT_SHORT_CAP];
  char acPermMode[BF_CHAT_SHORT_CAP];
  char acBotUid[BF_CHAT_UID_CAP];
  bf_chat_epoch_cb pfDone;
  void *pvUser;
} exec_switch_job_st;

static void bf_chat__exec_switch_fill_bind_db(dm_in dm_db_st *pstDb, dm_io bf_chat_bot_st *pstCur)
{
  dm_stmt_st *pstS = NULL;
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT vendor, model, effort, perm_mode, service_tier "
                          "FROM chat_bot_device_binding "
                          "WHERE bot_id=?1 AND (device_id=?2 OR enabled=1) "
                          "ORDER BY (device_id=?2) DESC, updated_ms DESC LIMIT 1;",
                          &pstS))
    return;
  (void)dm_db_bind_int64(pstS, 1, pstCur->i64ID);
  (void)dm_db_bind_text(pstS, 2, pstCur->acExecDeviceID, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcCol = NULL;
    if ((NULL != (pcCol = dm_db_col_text(pstS, 0))) && ('\0' != pcCol[0]))
      bf_chat__copy_str(pstCur->acVendor, sizeof(pstCur->acVendor), pcCol);
    if ((NULL != (pcCol = dm_db_col_text(pstS, 1))) && ('\0' != pcCol[0]))
      bf_chat__copy_str(pstCur->acModel, sizeof(pstCur->acModel), pcCol);
    if ((NULL != (pcCol = dm_db_col_text(pstS, 2))) && ('\0' != pcCol[0]))
      bf_chat__copy_str(pstCur->acEffort, sizeof(pstCur->acEffort), pcCol);
    if ((NULL != (pcCol = dm_db_col_text(pstS, 3))) && ('\0' != pcCol[0]))
      bf_chat__copy_str(pstCur->acPermMode, sizeof(pstCur->acPermMode), pcCol);
    if ((NULL != (pcCol = dm_db_col_text(pstS, 4))) && ('\0' != pcCol[0]))
      bf_chat__copy_str(pstCur->acServiceTier, sizeof(pstCur->acServiceTier), pcCol);
  }
  dm_db_finalize(pstS);
}

static int bf_chat__exec_switch_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  exec_switch_job_st *pstJ = (exec_switch_job_st *)pvUser;
  bf_chat_bot_st stCur;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = bf_chat__db_load_bot(pstDb, pstJ->i64BotID, &stCur);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  bf_chat__copy_str(pstJ->acOldDeviceID, sizeof(pstJ->acOldDeviceID), stCur.acExecDeviceID);
  bf_chat__exec_switch_fill_bind_db(pstDb, &stCur);

  if (DM_TRUE == pstJ->bMirrorOnly)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_bot SET exec_device_id=?1, bind_epoch=?2, updated_ms=?3 "
                     "WHERE id=?4 AND bind_epoch<?2;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acNewDeviceID, -1);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ExpectedEpoch);
      (void)dm_db_bind_int64(pstStmt, 3, i64Now);
      (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64BotID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    if ((DM_OK == iRc) && (0 == dm_db_changes(pstDb)))
    {
      pstJ->i64NewEpoch = stCur.i64BindEpoch;
      bf_chat__copy_str(pstJ->acNewDeviceID, sizeof(pstJ->acNewDeviceID), stCur.acExecDeviceID);
      bf_chat__copy_str(pstJ->acVendor, sizeof(pstJ->acVendor), stCur.acVendor);
      bf_chat__copy_str(pstJ->acBotUid, sizeof(pstJ->acBotUid), stCur.acBotUID);
      pstJ->bChanged = DM_FALSE;
      iRc = dm_db_commit(pstDb);
      return iRc;
    }
    pstJ->bChanged = DM_TRUE;
  }
  else
  {
    iRc =
        dm_db_prep(pstDb,
                   "UPDATE chat_bot SET exec_device_id=?1, bind_epoch=bind_epoch+1, updated_ms=?2 "
                   "WHERE id=?3 AND bind_epoch=?4;",
                   &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acNewDeviceID, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64Now);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64BotID);
      (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64ExpectedEpoch);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    if ((DM_OK == iRc) && (0 == dm_db_changes(pstDb)))
    {
      dm_db_rollback(pstDb);
      return BF_CLUSTER_E_STALE_EPOCH;
    }
    pstJ->bChanged = DM_TRUE;
  }

  /* 同步新设备绑定行（保留原厂商/模型/权限配置，仅当目标设备尚无绑定行时继承） */
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_bot_device_binding SET enabled=0, updated_ms=?1 WHERE bot_id=?2;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64Now);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_bot_device_binding "
                     "(bot_id, device_id, vendor, model, effort, perm_mode, service_tier, "
                     " enabled, extra_json, updated_ms) "
                     "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, 1, '{}', ?8) "
                     "ON CONFLICT(bot_id, device_id) DO UPDATE SET "
                     "vendor=excluded.vendor, model=excluded.model, effort=excluded.effort, "
                     "perm_mode=excluded.perm_mode, service_tier=excluded.service_tier, "
                     "enabled=1, updated_ms=excluded.updated_ms;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->acNewDeviceID, -1);
      (void)dm_db_bind_text(pstStmt, 3, stCur.acVendor, -1);
      (void)dm_db_bind_text(pstStmt, 4, stCur.acModel, -1);
      (void)dm_db_bind_text(pstStmt, 5, stCur.acEffort, -1);
      (void)dm_db_bind_text(pstStmt, 6, stCur.acPermMode, -1);
      (void)dm_db_bind_text(pstStmt, 7, stCur.acServiceTier, -1);
      (void)dm_db_bind_int64(pstStmt, 8, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }

  if (DM_OK == iRc)
  {
    pstJ->i64NewEpoch =
        (DM_TRUE == pstJ->bMirrorOnly) ? pstJ->i64ExpectedEpoch : (pstJ->i64ExpectedEpoch + 1);
    bf_chat__copy_str(pstJ->acVendor, sizeof(pstJ->acVendor), stCur.acVendor);
    bf_chat__copy_str(pstJ->acPermMode, sizeof(pstJ->acPermMode), stCur.acPermMode);
    bf_chat__copy_str(pstJ->acBotUid, sizeof(pstJ->acBotUid), stCur.acBotUID);
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void bf_chat__exec_switch_done(dm_in int iRc, dm_io void *pvUser)
{
  exec_switch_job_st *pstJ = (exec_switch_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    int64 i64CurEp = 0;
    int iGetRc = bf_chat_bot_get_exec_info(pstJ->i64BotID, NULL, 0u, &i64CurEp, NULL, 0u);
    if ((DM_FALSE == pstJ->bMirrorOnly) || (DM_OK != iGetRc) || (i64CurEp < pstJ->i64NewEpoch))
    {
      bf_chat__cache_upsert(pstJ->i64BotID, pstJ->acBotUid, 0, pstJ->acNewDeviceID,
                            pstJ->i64NewEpoch, pstJ->acVendor);
    }
  }
  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bChanged))
  {
    bf_chat_strbuf_st stSb;
    char acHead[128];
    char acTail[64];
    if (DM_FALSE == pstJ->bMirrorOnly)
    {
      bf_chat__notify_sync_change("bot", pstJ->acBotUid, NULL);
    }
    bf_chat__sb_init(&stSb);
    (void)snprintf(acHead, sizeof(acHead),
                   "{\"event\":\"exec_device_switched\",\"bot_id\":%lld,\"exec_device_id\":\"",
                   (long long)pstJ->i64BotID);
    (void)snprintf(acTail, sizeof(acTail), "\",\"bind_epoch\":%lld}", (long long)pstJ->i64NewEpoch);
    if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acNewDeviceID)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, acTail)))
    {
      bf_chat__emit_push(BF_CHAT_TOPIC_BOT, "bot.exec_switch", stSb.pcBuf);
    }
    bf_chat__sb_free(&stSb);
    {
      bf_dfx_ctx_st stDfx;
      memset(&stDfx, 0, sizeof(stDfx));
      stDfx.pcOp = "BOT_EXEC_SWITCH";
      stDfx.i64BotID = pstJ->i64BotID;
      BF_DFX_INFO(&stDfx, "from_dev=%s to_dev=%s perm=%s epoch=%lld mirror=%d", pstJ->acOldDeviceID,
                  pstJ->acNewDeviceID, pstJ->acPermMode, (long long)pstJ->i64NewEpoch,
                  (int)pstJ->bMirrorOnly);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->i64NewEpoch, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_bot_commit_exec_switch(dm_in int64 i64BotID, dm_in const char *pcNewDeviceID,
                                   dm_in int64 i64ExpectedEpoch, dm_in bf_chat_epoch_cb pfDone,
                                   dm_io void *pvUser)
{
  exec_switch_job_st *pstJ = NULL;
  bool_t bMirror = DM_FALSE;
  int64 i64EffEpoch = i64ExpectedEpoch;
  int iRc = DM_OK;

  if ((i64BotID <= 0) || bf_chat__str_blank(pcNewDeviceID) || (0 == i64ExpectedEpoch))
  {
    return DM_INVALID;
  }
  if (i64ExpectedEpoch < 0)
  {
    bMirror = DM_TRUE;
    i64EffEpoch = -i64ExpectedEpoch;
  }
  pstJ = (exec_switch_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  bf_chat__copy_str(pstJ->acNewDeviceID, sizeof(pstJ->acNewDeviceID), pcNewDeviceID);
  pstJ->i64ExpectedEpoch = i64EffEpoch;
  pstJ->bMirrorOnly = bMirror;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_chat__exec_switch_db_job, bf_chat__exec_switch_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
