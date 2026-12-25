/**
 ******************************************************************************
 * @file    bf_biz_chat_copy.c
 * @brief   B2 项目团队单事务原子复制（copy_team / deep_copy）与项目缓存异步重载。
 *          严格遵循 BF-ARCH-02（仅写 chat_* 表，不触碰 bot_extra_dir / chat_proj）
 *          与 BF-ARCH-05（主线程 0 同步 DB，所有 DB 函数名含 _db / _db_job）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.copy"

#include "bf_biz_chat_priv.h"

#include <dm.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define BF_CCOPY_MAX_ROWS 256u

typedef struct bf_ccopy_role_row
{
  int64 i64OldID;
  char acName[BF_CHAT_NAME_CAP];
  char acPrompt[1024];
} bf_ccopy_role_row_st;

typedef struct bf_ccopy_group_row
{
  int64 i64OldID;
  char acName[BF_CHAT_NAME_CAP];
  int iCollapsed;
  int iSortOrder;
} bf_ccopy_group_row_st;

typedef struct bf_ccopy_bot_row
{
  int64 i64OldID;
  int64 i64OldRoleID;
  int64 i64OldGroupID;
  char acName[BF_CHAT_NAME_CAP];
  char acRoleName[BF_CHAT_NAME_CAP];
  char acAvatarJson[512];
  int iPinned;
  int iHidden;
  int iSortOrder;
  int iHandoff;
  char acExecDeviceID[BF_CHAT_DEV_CAP];
  char acOldBotUID[BF_CHAT_UID_CAP];
  char acParentBotUID[BF_CHAT_UID_CAP];
  char acNewBotUID[BF_CHAT_UID_CAP];
  int iEphemeral;
  char acOrgRole[BF_CHAT_ORG_ROLE_CAP];
  uint32 u32VaultFillMask;
} bf_ccopy_bot_row_st;

typedef struct bf_ccopy_conv_row
{
  int64 i64OldID;
  char acKind[BF_CHAT_SHORT_CAP];
  char acTitle[BF_CHAT_NAME_CAP];
  int64 i64OldGroupID;
  int iPinned;
} bf_ccopy_conv_row_st;

static int64 bf_ccopy__map_find(dm_in const bf_chat_id_pair_st *pastMap, dm_in uint32 u32Count,
                                dm_in int64 i64OldID)
{
  uint32 u32I = 0u;
  if ((NULL == pastMap) || (i64OldID <= 0))
  {
    return 0;
  }
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (pastMap[u32I].i64OldID == i64OldID)
    {
      return pastMap[u32I].i64NewID;
    }
  }
  return 0;
}

static int bf_ccopy__roles_db(dm_in dm_db_st *pstDb, dm_in int64 i64SrcProjID,
                              dm_in int64 i64DstProjID, dm_in int64 i64Now,
                              dm_out bf_chat_id_pair_st *pastMap, dm_in uint32 u32Cap,
                              dm_out uint32 *pu32Cnt)
{
  bf_ccopy_role_row_st *pastRows = NULL;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32N = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  *pu32Cnt = 0u;
  pastRows = (bf_ccopy_role_row_st *)dm_calloc_tag(u32Cap, sizeof(*pastRows), DM_MEM_TAG_SCENARIO);
  if (NULL == pastRows)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id, name, role_prompt FROM chat_role WHERE proj_id=?1 ORDER BY id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_free_tag(pastRows);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64SrcProjID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32N < u32Cap))
  {
    pastRows[u32N].i64OldID = dm_db_col_int64(pstStmt, 0);
    bf_chat__copy_str(pastRows[u32N].acName, sizeof(pastRows[u32N].acName),
                      dm_db_col_text(pstStmt, 1));
    bf_chat__copy_str(pastRows[u32N].acPrompt, sizeof(pastRows[u32N].acPrompt),
                      dm_db_col_text(pstStmt, 2));
    u32N++;
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }

  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32N); u32I++)
  {
    char acUid[BF_CHAT_UID_CAP];
    bf_chat__gen_uuid(acUid, sizeof(acUid));
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_role (role_uid, proj_id, name, role_prompt, created_ms, "
                     "updated_ms) VALUES (?1, ?2, ?3, ?4, ?5, ?5);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64DstProjID);
      (void)dm_db_bind_text(pstStmt, 3, pastRows[u32I].acName, -1);
      (void)dm_db_bind_text(pstStmt, 4, pastRows[u32I].acPrompt, -1);
      (void)dm_db_bind_int64(pstStmt, 5, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    if (DM_OK == iRc)
    {
      pastMap[*pu32Cnt].i64OldID = pastRows[u32I].i64OldID;
      pastMap[*pu32Cnt].i64NewID = dm_db_last_rowid(pstDb);
      (*pu32Cnt)++;
    }
  }
  dm_free_tag(pastRows);
  return iRc;
}

static int bf_ccopy__groups_db(dm_in dm_db_st *pstDb, dm_in int64 i64SrcProjID,
                               dm_in int64 i64DstProjID, dm_in int64 i64Now,
                               dm_out bf_chat_id_pair_st *pastMap, dm_in uint32 u32Cap,
                               dm_out uint32 *pu32Cnt)
{
  bf_ccopy_group_row_st *pastRows = NULL;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32N = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  *pu32Cnt = 0u;
  pastRows = (bf_ccopy_group_row_st *)dm_calloc_tag(u32Cap, sizeof(*pastRows), DM_MEM_TAG_SCENARIO);
  if (NULL == pastRows)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id, name, collapsed, sort_order FROM chat_group "
                   "WHERE proj_id=?1 ORDER BY sort_order ASC, id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_free_tag(pastRows);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64SrcProjID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32N < u32Cap))
  {
    pastRows[u32N].i64OldID = dm_db_col_int64(pstStmt, 0);
    bf_chat__copy_str(pastRows[u32N].acName, sizeof(pastRows[u32N].acName),
                      dm_db_col_text(pstStmt, 1));
    pastRows[u32N].iCollapsed = dm_db_col_int(pstStmt, 2);
    pastRows[u32N].iSortOrder = dm_db_col_int(pstStmt, 3);
    u32N++;
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }

  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32N); u32I++)
  {
    char acUid[BF_CHAT_UID_CAP];
    bf_chat__gen_uuid(acUid, sizeof(acUid));
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_group (group_uid, proj_id, name, collapsed, sort_order, "
                     "created_ms, updated_ms) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?6);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64DstProjID);
      (void)dm_db_bind_text(pstStmt, 3, pastRows[u32I].acName, -1);
      (void)dm_db_bind_int(pstStmt, 4, pastRows[u32I].iCollapsed);
      (void)dm_db_bind_int(pstStmt, 5, pastRows[u32I].iSortOrder);
      (void)dm_db_bind_int64(pstStmt, 6, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    if (DM_OK == iRc)
    {
      pastMap[*pu32Cnt].i64OldID = pastRows[u32I].i64OldID;
      pastMap[*pu32Cnt].i64NewID = dm_db_last_rowid(pstDb);
      (*pu32Cnt)++;
    }
  }
  dm_free_tag(pastRows);
  return iRc;
}

static int bf_ccopy__one_bot_assets_db(dm_in dm_db_st *pstDb, dm_in int64 i64DstProjID,
                                       dm_in int64 i64OldBotID, dm_in int64 i64NewBotID,
                                       dm_in int64 i64NewGroupID, dm_in const char *pcBotName,
                                       dm_in bool_t bCopyMem, dm_in int64 i64Now,
                                       dm_out int64 *pi64DmConvID)
{
  dm_stmt_st *pstStmt = NULL;
  char acConvUid[BF_CHAT_UID_CAP];
  int64 i64ConvID = 0;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "INSERT OR REPLACE INTO chat_bot_device_binding "
                   "(bot_id, device_id, vendor, model, effort, perm_mode, service_tier, enabled, "
                   " extra_json, updated_ms) "
                   "SELECT ?1, device_id, vendor, model, effort, perm_mode, service_tier, enabled, "
                   "       extra_json, ?2 "
                   "FROM chat_bot_device_binding WHERE bot_id=?3;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64NewBotID);
  (void)dm_db_bind_int64(pstStmt, 2, i64Now);
  (void)dm_db_bind_int64(pstStmt, 3, i64OldBotID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_OK != iRc)
  {
    return iRc;
  }

  bf_chat__gen_uuid(acConvUid, sizeof(acConvUid));
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_conv (conv_uid, proj_id, kind, title, group_id, pinned, "
                   "dissolved, last_seq, last_read_seq, last_msg_ms, created_ms, updated_ms) "
                   "VALUES (?1, ?2, 'dm_human', ?3, ?4, 0, 0, 0, 0, 0, ?5, ?5);",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, acConvUid, -1);
  (void)dm_db_bind_int64(pstStmt, 2, i64DstProjID);
  (void)dm_db_bind_text(pstStmt, 3, pcBotName, -1);
  (void)dm_db_bind_int64(pstStmt, 4, i64NewGroupID);
  (void)dm_db_bind_int64(pstStmt, 5, i64Now);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_OK != iRc)
  {
    return iRc;
  }
  i64ConvID = dm_db_last_rowid(pstDb);
  bf_chat__conv_cache_upsert(i64ConvID, acConvUid);
  *pi64DmConvID = i64ConvID;

  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_conv_member (conv_id, bot_id, joined_ms) VALUES (?1, ?2, ?3);",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  (void)dm_db_bind_int64(pstStmt, 2, i64NewBotID);
  (void)dm_db_bind_int64(pstStmt, 3, i64Now);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if ((DM_OK == iRc) && (DM_TRUE == bCopyMem))
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT OR REPLACE INTO chat_mem_bot (bot_id, content, updated_ms) "
                     "SELECT ?1, content, ?2 FROM chat_mem_bot "
                     "WHERE bot_id=?3 AND content != '';",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64NewBotID);
      (void)dm_db_bind_int64(pstStmt, 2, i64Now);
      (void)dm_db_bind_int64(pstStmt, 3, i64OldBotID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  return iRc;
}

static int bf_ccopy__insert_one_bot_db(dm_in dm_db_st *pstDb, dm_in int64 i64DstProjID,
                                       dm_in int64 i64SrcManagerBotID, dm_in int64 i64NewRole,
                                       dm_in int64 i64NewGroup, dm_in const char *pcNewUid,
                                       dm_in const char *pcNewParentUid, dm_in int64 i64Now,
                                       dm_in const bf_ccopy_bot_row_st *pstR)
{
  dm_stmt_st *pstStmt = NULL;
  const char *pcDev =
      ('\0' != pstR->acExecDeviceID[0]) ? pstR->acExecDeviceID : g_stBfChatMgr.acLocalDeviceID;
  const char *pcCopyOrgRole = ((0 != pstR->iEphemeral) || (pstR->i64OldID == i64SrcManagerBotID))
                                  ? BF_CHAT_ORG_ROLE_WORKER
                                  : bf_chat__normalize_org_role(pstR->acOrgRole);
  int iRc = dm_db_prep(pstDb,
                       "INSERT INTO chat_bot "
                       "(bot_uid, proj_id, role_id, group_id, name, role_name, avatar_json, "
                       " pinned, hidden, sort_order, handoff_summary, exec_device_id, bind_epoch, "
                       " created_ms, updated_ms, parent_bot_uid, ephemeral, retired_ms, org_role, "
                       " vault_fill_mask) "
                       "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, 1, "
                       " ?13, ?13, ?14, ?15, 0, ?16, ?17);",
                       &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcNewUid, -1);
  (void)dm_db_bind_int64(pstStmt, 2, i64DstProjID);
  (void)dm_db_bind_int64(pstStmt, 3, i64NewRole);
  (void)dm_db_bind_int64(pstStmt, 4, i64NewGroup);
  (void)dm_db_bind_text(pstStmt, 5, pstR->acName, -1);
  (void)dm_db_bind_text(pstStmt, 6, pstR->acRoleName, -1);
  (void)dm_db_bind_text(pstStmt, 7, bf_chat__normalize_avatar_json(pstR->acAvatarJson), -1);
  (void)dm_db_bind_int(pstStmt, 8, pstR->iPinned);
  (void)dm_db_bind_int(pstStmt, 9, pstR->iHidden);
  (void)dm_db_bind_int(pstStmt, 10, pstR->iSortOrder);
  (void)dm_db_bind_int(pstStmt, 11, pstR->iHandoff);
  (void)dm_db_bind_text(pstStmt, 12, pcDev, -1);
  (void)dm_db_bind_int64(pstStmt, 13, i64Now);
  (void)dm_db_bind_text(pstStmt, 14, pcNewParentUid, -1);
  (void)dm_db_bind_int(pstStmt, 15, pstR->iEphemeral);
  (void)dm_db_bind_text(pstStmt, 16, pcCopyOrgRole, -1);
  (void)dm_db_bind_int(pstStmt, 17, (int)(pstR->u32VaultFillMask & BF_VAULT_FILL_ALL));
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

static int bf_ccopy__bots_db(dm_in dm_db_st *pstDb, dm_in int64 i64SrcProjID,
                             dm_in int64 i64DstProjID, dm_in int64 i64SrcManagerBotID,
                             dm_in bool_t bCopyMem, dm_in int64 i64Now,
                             dm_in const bf_chat_id_pair_st *pastRoleMap, dm_in uint32 u32RoleCnt,
                             dm_in const bf_chat_id_pair_st *pastGroupMap, dm_in uint32 u32GroupCnt,
                             dm_out bf_chat_id_pair_st *pastBotMap, dm_in uint32 u32BotCap,
                             dm_out uint32 *pu32BotCnt, dm_out int64 *pi64NewMgrBotID,
                             dm_out int64 *pi64MgrDmConvID)
{
  bf_ccopy_bot_row_st *pastRows = NULL;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32N = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  *pu32BotCnt = 0u;
  pastRows =
      (bf_ccopy_bot_row_st *)dm_calloc_tag(u32BotCap, sizeof(*pastRows), DM_MEM_TAG_SCENARIO);
  if (NULL == pastRows)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id, role_id, group_id, name, role_name, avatar_json, pinned, hidden, "
                   "sort_order, handoff_summary, exec_device_id, bot_uid, parent_bot_uid, "
                   "ephemeral, COALESCE(org_role, 'worker'), COALESCE(vault_fill_mask, 0) "
                   "FROM chat_bot "
                   "WHERE proj_id=?1 AND NOT (ephemeral=1 AND retired_ms>0) "
                   "ORDER BY ephemeral ASC, id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_free_tag(pastRows);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64SrcProjID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32N < u32BotCap))
  {
    bf_ccopy_bot_row_st *pstR = &pastRows[u32N++];
    pstR->i64OldID = dm_db_col_int64(pstStmt, 0);
    pstR->i64OldRoleID = dm_db_col_int64(pstStmt, 1);
    pstR->i64OldGroupID = dm_db_col_int64(pstStmt, 2);
    bf_chat__copy_str(pstR->acName, sizeof(pstR->acName), dm_db_col_text(pstStmt, 3));
    bf_chat__copy_str(pstR->acRoleName, sizeof(pstR->acRoleName), dm_db_col_text(pstStmt, 4));
    bf_chat__copy_str(pstR->acAvatarJson, sizeof(pstR->acAvatarJson), dm_db_col_text(pstStmt, 5));
    pstR->iPinned = dm_db_col_int(pstStmt, 6);
    pstR->iHidden = dm_db_col_int(pstStmt, 7);
    pstR->iSortOrder = dm_db_col_int(pstStmt, 8);
    pstR->iHandoff = dm_db_col_int(pstStmt, 9);
    bf_chat__copy_str(pstR->acExecDeviceID, sizeof(pstR->acExecDeviceID),
                      dm_db_col_text(pstStmt, 10));
    bf_chat__copy_str(pstR->acOldBotUID, sizeof(pstR->acOldBotUID), dm_db_col_text(pstStmt, 11));
    bf_chat__copy_str(pstR->acParentBotUID, sizeof(pstR->acParentBotUID),
                      dm_db_col_text(pstStmt, 12));
    pstR->iEphemeral = dm_db_col_int(pstStmt, 13);
    bf_chat__copy_str(pstR->acOrgRole, sizeof(pstR->acOrgRole),
                      bf_chat__normalize_org_role(dm_db_col_text(pstStmt, 14)));
    pstR->u32VaultFillMask = (uint32)dm_db_col_int(pstStmt, 15) & BF_VAULT_FILL_ALL;
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }

  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32N); u32I++)
  {
    bf_ccopy_bot_row_st *pstR = &pastRows[u32I];
    char acUid[BF_CHAT_UID_CAP];
    const char *pcNewParentUid = "";
    int64 i64NewRole = bf_ccopy__map_find(pastRoleMap, u32RoleCnt, pstR->i64OldRoleID);
    int64 i64NewGroup = bf_ccopy__map_find(pastGroupMap, u32GroupCnt, pstR->i64OldGroupID);
    int64 i64NewBotID = 0;
    int64 i64DmConvID = 0;

    if (0 != pstR->iEphemeral)
    {
      uint32 u32K = 0u;
      for (u32K = 0u; u32K < u32I; u32K++)
      {
        if (('\0' != pastRows[u32K].acNewBotUID[0]) &&
            (0 == strcmp(pastRows[u32K].acOldBotUID, pstR->acParentBotUID)))
        {
          pcNewParentUid = pastRows[u32K].acNewBotUID;
          break;
        }
      }
      if ('\0' == pcNewParentUid[0])
      {
        continue;
      }
    }

    bf_chat__gen_uuid(acUid, sizeof(acUid));
    iRc = bf_ccopy__insert_one_bot_db(pstDb, i64DstProjID, i64SrcManagerBotID, i64NewRole,
                                      i64NewGroup, acUid, pcNewParentUid, i64Now, pstR);
    if (DM_OK == iRc)
    {
      bf_chat__copy_str(pstR->acNewBotUID, sizeof(pstR->acNewBotUID), acUid);
      i64NewBotID = dm_db_last_rowid(pstDb);
      pastBotMap[*pu32BotCnt].i64OldID = pstR->i64OldID;
      pastBotMap[*pu32BotCnt].i64NewID = i64NewBotID;
      (*pu32BotCnt)++;
      iRc = bf_ccopy__one_bot_assets_db(pstDb, i64DstProjID, pstR->i64OldID, i64NewBotID,
                                        i64NewGroup, pstR->acName, bCopyMem, i64Now, &i64DmConvID);
    }
    if ((DM_OK == iRc) && (pstR->i64OldID == i64SrcManagerBotID))
    {
      if (NULL != pi64NewMgrBotID)
      {
        *pi64NewMgrBotID = i64NewBotID;
      }
      if (NULL != pi64MgrDmConvID)
      {
        *pi64MgrDmConvID = i64DmConvID;
      }
    }
  }
  dm_free_tag(pastRows);
  return iRc;
}

static int bf_ccopy__group_conv_members_db(dm_in dm_db_st *pstDb, dm_in int64 i64OldConvID,
                                           dm_in int64 i64NewConvID, dm_in int64 i64Now,
                                           dm_in const bf_chat_id_pair_st *pastBotMap,
                                           dm_in uint32 u32BotCnt)
{
  int64 ai64OldBots[BF_CHAT_CONV_MEMBER_MAX];
  uint32 u32M = 0u;
  uint32 u32I = 0u;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(
      pstDb, "SELECT bot_id FROM chat_conv_member WHERE conv_id=?1 ORDER BY bot_id ASC;", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64OldConvID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32M < BF_CHAT_CONV_MEMBER_MAX))
  {
    ai64OldBots[u32M++] = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }

  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32M); u32I++)
  {
    int64 i64NewBot = bf_ccopy__map_find(pastBotMap, u32BotCnt, ai64OldBots[u32I]);
    if (i64NewBot <= 0)
    {
      continue;
    }
    iRc = dm_db_prep(pstDb,
                     "INSERT OR IGNORE INTO chat_conv_member (conv_id, bot_id, joined_ms) "
                     "VALUES (?1, ?2, ?3);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64NewConvID);
      (void)dm_db_bind_int64(pstStmt, 2, i64NewBot);
      (void)dm_db_bind_int64(pstStmt, 3, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  return iRc;
}

static int bf_ccopy__group_convs_db(dm_in dm_db_st *pstDb, dm_in int64 i64SrcProjID,
                                    dm_in int64 i64DstProjID, dm_in int64 i64Now,
                                    dm_in const bf_chat_id_pair_st *pastGroupMap,
                                    dm_in uint32 u32GroupCnt,
                                    dm_in const bf_chat_id_pair_st *pastBotMap,
                                    dm_in uint32 u32BotCnt)
{
  bf_ccopy_conv_row_st *pastRows = NULL;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32N = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  pastRows = (bf_ccopy_conv_row_st *)dm_calloc_tag(BF_CCOPY_MAX_ROWS, sizeof(*pastRows),
                                                   DM_MEM_TAG_SCENARIO);
  if (NULL == pastRows)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id, kind, title, group_id, pinned FROM chat_conv "
                   "WHERE proj_id=?1 AND dissolved=0 "
                   "  AND kind IN ('named_group', 'proj_group') "
                   "ORDER BY id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_free_tag(pastRows);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64SrcProjID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32N < BF_CCOPY_MAX_ROWS))
  {
    bf_ccopy_conv_row_st *pstC = &pastRows[u32N++];
    pstC->i64OldID = dm_db_col_int64(pstStmt, 0);
    bf_chat__copy_str(pstC->acKind, sizeof(pstC->acKind), dm_db_col_text(pstStmt, 1));
    bf_chat__copy_str(pstC->acTitle, sizeof(pstC->acTitle), dm_db_col_text(pstStmt, 2));
    pstC->i64OldGroupID = dm_db_col_int64(pstStmt, 3);
    pstC->iPinned = dm_db_col_int(pstStmt, 4);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }

  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32N); u32I++)
  {
    const bf_ccopy_conv_row_st *pstC = &pastRows[u32I];
    char acUid[BF_CHAT_UID_CAP];
    int64 i64NewGroup = bf_ccopy__map_find(pastGroupMap, u32GroupCnt, pstC->i64OldGroupID);
    int64 i64NewConvID = 0;

    bf_chat__gen_uuid(acUid, sizeof(acUid));
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_conv (conv_uid, proj_id, kind, title, group_id, pinned, "
                     "dissolved, last_seq, last_read_seq, last_msg_ms, created_ms, updated_ms) "
                     "VALUES (?1, ?2, ?3, ?4, ?5, ?6, 0, 0, 0, 0, ?7, ?7);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64DstProjID);
      (void)dm_db_bind_text(pstStmt, 3, pstC->acKind, -1);
      (void)dm_db_bind_text(pstStmt, 4, pstC->acTitle, -1);
      (void)dm_db_bind_int64(pstStmt, 5, i64NewGroup);
      (void)dm_db_bind_int(pstStmt, 6, pstC->iPinned);
      (void)dm_db_bind_int64(pstStmt, 7, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    if (DM_OK == iRc)
    {
      i64NewConvID = dm_db_last_rowid(pstDb);
      bf_chat__conv_cache_upsert(i64NewConvID, acUid);
      iRc = bf_ccopy__group_conv_members_db(pstDb, pstC->i64OldID, i64NewConvID, i64Now, pastBotMap,
                                            u32BotCnt);
    }
  }
  dm_free_tag(pastRows);
  return iRc;
}

int bf_chat_copy_project_team_db(dm_in dm_db_st *pstDb, dm_in int64 i64SrcProjID,
                                 dm_in int64 i64DstProjID, dm_in const char *pcDstProjUID,
                                 dm_in int64 i64SrcManagerBotID, dm_in bool_t bDeepCopy,
                                 dm_in bool_t bCopyMemory, dm_in bool_t bExcludeSessionRef,
                                 dm_out int64 *pi64NewManagerBotID, dm_out int64 *pi64DmConvID,
                                 dm_out bf_chat_id_pair_st *pastBotPairs,
                                 dm_in uint32 u32BotPairCap, dm_out uint32 *pu32BotPairCount)
{
  bf_chat_id_pair_st *pastRoleMap = NULL;
  bf_chat_id_pair_st *pastGroupMap = NULL;
  bf_chat_id_pair_st *pastBotMap = NULL;
  uint32 u32RoleCnt = 0u;
  uint32 u32GroupCnt = 0u;
  uint32 u32BotCnt = 0u;
  bool_t bCopyMem = (DM_TRUE == bDeepCopy) ? DM_TRUE : bCopyMemory;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  (void)pcDstProjUID;
  (void)bExcludeSessionRef; /* 新项目永远显式排除 chat_session_ref / chat_turn / chat_unread_pending
                             */

  if ((NULL == pstDb) || (i64SrcProjID <= 0) || (i64DstProjID <= 0))
  {
    return DM_INVALID;
  }
  if (NULL != pi64NewManagerBotID)
  {
    *pi64NewManagerBotID = 0;
  }
  if (NULL != pi64DmConvID)
  {
    *pi64DmConvID = 0;
  }
  if (NULL != pu32BotPairCount)
  {
    *pu32BotPairCount = 0u;
  }

  pastRoleMap = (bf_chat_id_pair_st *)dm_calloc_tag(BF_CCOPY_MAX_ROWS, sizeof(*pastRoleMap),
                                                    DM_MEM_TAG_SCENARIO);
  pastGroupMap = (bf_chat_id_pair_st *)dm_calloc_tag(BF_CCOPY_MAX_ROWS, sizeof(*pastGroupMap),
                                                     DM_MEM_TAG_SCENARIO);
  pastBotMap = (bf_chat_id_pair_st *)dm_calloc_tag(BF_CCOPY_MAX_ROWS, sizeof(*pastBotMap),
                                                   DM_MEM_TAG_SCENARIO);
  if ((NULL == pastRoleMap) || (NULL == pastGroupMap) || (NULL == pastBotMap))
  {
    iRc = DM_ALLOC;
  }

  if (DM_OK == iRc)
  {
    iRc = bf_ccopy__roles_db(pstDb, i64SrcProjID, i64DstProjID, i64Now, pastRoleMap,
                             BF_CCOPY_MAX_ROWS, &u32RoleCnt);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_ccopy__groups_db(pstDb, i64SrcProjID, i64DstProjID, i64Now, pastGroupMap,
                              BF_CCOPY_MAX_ROWS, &u32GroupCnt);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_ccopy__bots_db(pstDb, i64SrcProjID, i64DstProjID, i64SrcManagerBotID, bCopyMem, i64Now,
                            pastRoleMap, u32RoleCnt, pastGroupMap, u32GroupCnt, pastBotMap,
                            BF_CCOPY_MAX_ROWS, &u32BotCnt, pi64NewManagerBotID, pi64DmConvID);
  }
  if ((DM_OK == iRc) && (DM_TRUE == bDeepCopy))
  {
    iRc = bf_ccopy__group_convs_db(pstDb, i64SrcProjID, i64DstProjID, i64Now, pastGroupMap,
                                   u32GroupCnt, pastBotMap, u32BotCnt);
  }

  if ((DM_OK == iRc) && (NULL != pastBotPairs) && (u32BotPairCap > 0u))
  {
    uint32 u32CopyN = (u32BotCnt < u32BotPairCap) ? u32BotCnt : u32BotPairCap;
    if (u32CopyN > 0u)
    {
      memcpy(pastBotPairs, pastBotMap, (size_t)u32CopyN * sizeof(bf_chat_id_pair_st));
    }
    if (NULL != pu32BotPairCount)
    {
      *pu32BotPairCount = u32CopyN;
    }
  }
  else if ((DM_OK == iRc) && (NULL != pu32BotPairCount))
  {
    *pu32BotPairCount = u32BotCnt;
  }

  if (NULL != pastRoleMap)
  {
    dm_free_tag(pastRoleMap);
  }
  if (NULL != pastGroupMap)
  {
    dm_free_tag(pastGroupMap);
  }
  if (NULL != pastBotMap)
  {
    dm_free_tag(pastBotMap);
  }
  return iRc;
}

typedef struct bf_ccopy_cache_ent
{
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  int64 i64ProjID;
  char acExecDev[BF_CHAT_DEV_CAP];
  int64 i64BindEpoch;
  char acVendor[BF_CHAT_SHORT_CAP];
  char acOrgRole[BF_CHAT_ORG_ROLE_CAP];
  uint32 u32VaultFillMask;
} bf_ccopy_cache_ent_st;

typedef struct bf_ccopy_reload_job
{
  int64 i64ProjID;
  bf_ccopy_cache_ent_st *pastEnts;
  uint32 u32Count;
  char (*paacRoleUids)[BF_CHAT_UID_CAP];
  uint32 u32RoleCount;
  char (*paacGroupUids)[BF_CHAT_UID_CAP];
  uint32 u32GroupCount;
  char (*paacConvUids)[BF_CHAT_UID_CAP];
  uint32 u32ConvCount;
} bf_ccopy_reload_job_st;

static int bf_ccopy__load_uids_db(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                  dm_in int64 i64ProjID, dm_in bool_t bUpsertConvCache,
                                  dm_out char (**ppaacOut)[BF_CHAT_UID_CAP],
                                  dm_out uint32 *pu32CntOut)
{
  dm_stmt_st *pstStmt = NULL;
  char (*paacBuf)[BF_CHAT_UID_CAP] = NULL;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  *ppaacOut = NULL;
  *pu32CntOut = 0u;
  paacBuf = (char (*)[BF_CHAT_UID_CAP])dm_calloc_tag(BF_CCOPY_MAX_ROWS, sizeof(*paacBuf),
                                                     DM_MEM_TAG_SCENARIO);
  if (NULL == paacBuf)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb, pcSql, &pstStmt);
  if (DM_OK != iRc)
  {
    dm_free_tag(paacBuf);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32Cnt < BF_CCOPY_MAX_ROWS))
  {
    const char *pcUid = dm_db_col_text(pstStmt, (DM_TRUE == bUpsertConvCache) ? 1 : 0);
    if ((NULL != pcUid) && ('\0' != pcUid[0]))
    {
      bf_chat__copy_str(paacBuf[u32Cnt++], sizeof(paacBuf[0]), pcUid);
      if (DM_TRUE == bUpsertConvCache)
      {
        bf_chat__conv_cache_upsert(dm_db_col_int64(pstStmt, 0), pcUid);
      }
    }
  }
  dm_db_finalize(pstStmt);
  *ppaacOut = paacBuf;
  *pu32CntOut = u32Cnt;
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static int bf_ccopy__reload_cache_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_ccopy_reload_job_st *pstJ = (bf_ccopy_reload_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  pstJ->pastEnts = (bf_ccopy_cache_ent_st *)dm_calloc_tag(
      BF_CCOPY_MAX_ROWS, sizeof(*pstJ->pastEnts), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pastEnts)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT b.id, b.bot_uid, b.proj_id, b.exec_device_id, b.bind_epoch, "
                   "COALESCE(d.vendor, 'agy'), COALESCE(b.org_role, 'worker'), "
                   "COALESCE(b.vault_fill_mask, 0) "
                   "FROM chat_bot b "
                   "LEFT JOIN chat_bot_device_binding d "
                   "  ON d.bot_id = b.id AND d.device_id = b.exec_device_id "
                   "WHERE b.proj_id = ?1 AND NOT (b.ephemeral = 1 AND b.retired_ms > 0);",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (pstJ->u32Count < BF_CCOPY_MAX_ROWS))
  {
    bf_ccopy_cache_ent_st *pstE = &pstJ->pastEnts[pstJ->u32Count++];
    pstE->i64BotID = dm_db_col_int64(pstStmt, 0);
    bf_chat__copy_str(pstE->acBotUID, sizeof(pstE->acBotUID), dm_db_col_text(pstStmt, 1));
    pstE->i64ProjID = dm_db_col_int64(pstStmt, 2);
    bf_chat__copy_str(pstE->acExecDev, sizeof(pstE->acExecDev), dm_db_col_text(pstStmt, 3));
    pstE->i64BindEpoch = dm_db_col_int64(pstStmt, 4);
    bf_chat__copy_str(pstE->acVendor, sizeof(pstE->acVendor), dm_db_col_text(pstStmt, 5));
    bf_chat__copy_str(pstE->acOrgRole, sizeof(pstE->acOrgRole),
                      bf_chat__normalize_org_role(dm_db_col_text(pstStmt, 6)));
    pstE->u32VaultFillMask = (uint32)dm_db_col_int(pstStmt, 7) & BF_VAULT_FILL_ALL;
  }
  dm_db_finalize(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }
  if (DM_OK == iRc)
  {
    iRc =
        bf_ccopy__load_uids_db(pstDb, "SELECT role_uid FROM chat_role WHERE proj_id = ?1;",
                               pstJ->i64ProjID, DM_FALSE, &pstJ->paacRoleUids, &pstJ->u32RoleCount);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_ccopy__load_uids_db(pstDb, "SELECT group_uid FROM chat_group WHERE proj_id = ?1;",
                                 pstJ->i64ProjID, DM_FALSE, &pstJ->paacGroupUids,
                                 &pstJ->u32GroupCount);
  }
  if (DM_OK == iRc)
  {
    iRc =
        bf_ccopy__load_uids_db(pstDb,
                               "SELECT id, conv_uid FROM chat_conv "
                               "WHERE proj_id = ?1 AND dissolved = 0;",
                               pstJ->i64ProjID, DM_TRUE, &pstJ->paacConvUids, &pstJ->u32ConvCount);
  }
  return iRc;
}

static void bf_ccopy__reload_cache_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_ccopy_reload_job_st *pstJ = (bf_ccopy_reload_job_st *)pvUser;
  uint32 u32I = 0u;

  if ((DM_OK == iRc) && (DM_TRUE == g_stBfChatMgr.bInited) && (NULL != pstJ->pastEnts))
  {
    /* BF-676: 按依赖顺序 role -> group -> bot -> conv 通知 M3 同步，确保成员绑定完整 */
    for (u32I = 0u; (NULL != pstJ->paacRoleUids) && (u32I < pstJ->u32RoleCount); u32I++)
    {
      bf_chat__notify_sync_change("role", pstJ->paacRoleUids[u32I], NULL);
    }
    for (u32I = 0u; (NULL != pstJ->paacGroupUids) && (u32I < pstJ->u32GroupCount); u32I++)
    {
      bf_chat__notify_sync_change("group", pstJ->paacGroupUids[u32I], NULL);
    }
    for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
    {
      const bf_ccopy_cache_ent_st *pstE = &pstJ->pastEnts[u32I];
      bf_chat__cache_upsert(pstE->i64BotID, pstE->acBotUID, pstE->i64ProjID, pstE->acExecDev,
                            pstE->i64BindEpoch, pstE->acVendor);
      bf_chat__cache_set_org_role(pstE->i64BotID, pstE->acOrgRole);
      bf_chat__cache_set_vault_fill_mask(pstE->i64BotID, pstE->u32VaultFillMask);
      bf_chat__notify_sync_change("bot", pstE->acBotUID, NULL);
    }
    for (u32I = 0u; (NULL != pstJ->paacConvUids) && (u32I < pstJ->u32ConvCount); u32I++)
    {
      bf_chat__notify_sync_change("conv", pstJ->paacConvUids[u32I], NULL);
    }
  }
  if (NULL != pstJ->paacConvUids)
    dm_free_tag(pstJ->paacConvUids);
  if (NULL != pstJ->paacGroupUids)
    dm_free_tag(pstJ->paacGroupUids);
  if (NULL != pstJ->paacRoleUids)
    dm_free_tag(pstJ->paacRoleUids);
  if (NULL != pstJ->pastEnts)
    dm_free_tag(pstJ->pastEnts);
  dm_free_tag(pstJ);
}

void bf_chat_reload_proj_cache_async(dm_in int64 i64ProjID)
{
  bf_ccopy_reload_job_st *pstJ = NULL;

  if ((DM_FALSE == g_stBfChatMgr.bInited) || (i64ProjID <= 0))
  {
    return;
  }
  pstJ = (bf_ccopy_reload_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return;
  }
  pstJ->i64ProjID = i64ProjID;
  if (DM_OK != dm_db_submit(bf_ccopy__reload_cache_db_job, bf_ccopy__reload_cache_done, pstJ))
  {
    dm_free_tag(pstJ);
  }
}

/* ======================== BF-715 Migration #13 (Atomic + Exact Tag Parser)
 * ======================== */

static bool_t bf_chat__tag_is_delim(dm_in char cCh)
{
  return (('\0' == cCh) || (',' == cCh) || (';' == cCh) || ('|' == cCh) ||
          (0 != isspace((unsigned char)cCh)))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_chat__tag_has_token_ci(dm_in const char *pcVal, dm_in size_t uValLen,
                                        dm_in const char *pcTok)
{
  size_t uTokLen = strlen(pcTok);
  size_t uPos = 0u;

  while (uPos < uValLen)
  {
    size_t uEnd = uPos;
    while ((uPos < uValLen) && (DM_TRUE == bf_chat__tag_is_delim(pcVal[uPos])))
    {
      uPos++;
    }
    uEnd = uPos;
    while ((uEnd < uValLen) && (DM_FALSE == bf_chat__tag_is_delim(pcVal[uEnd])))
    {
      uEnd++;
    }
    if ((uEnd - uPos) == uTokLen)
    {
      size_t uK = 0u;
      for (uK = 0u; uK < uTokLen; uK++)
      {
        if (tolower((unsigned char)pcVal[uPos + uK]) != tolower((unsigned char)pcTok[uK]))
        {
          break;
        }
      }
      if (uK == uTokLen)
      {
        return DM_TRUE;
      }
    }
    uPos = uEnd;
  }
  return DM_FALSE;
}

bool_t bf_chat__legacy_role_prompt_had_vault_tag(dm_in const char *pcRolePrompt)
{
  const char *pcCur = pcRolePrompt;
  const char *pcTag = NULL;

  if ((NULL == pcRolePrompt) || ('\0' == pcRolePrompt[0]))
  {
    return DM_FALSE;
  }
  while (NULL != (pcTag = strstr(pcCur, "<mcp_profile:")))
  {
    const char *pcVal = pcTag + 13u;
    const char *pcEnd = strchr(pcVal, '>');
    if (NULL == pcEnd)
    {
      break;
    }
    if (((size_t)(pcEnd - pcVal) < 32u) &&
        (DM_TRUE == bf_chat__tag_has_token_ci(pcVal, (size_t)(pcEnd - pcVal), "all")))
    {
      return DM_TRUE;
    }
    pcCur = pcEnd + 1u;
  }
  pcCur = pcRolePrompt;
  while (NULL != (pcTag = strstr(pcCur, "<mcp_tools:")))
  {
    const char *pcVal = pcTag + 11u;
    const char *pcEnd = strchr(pcVal, '>');
    if (NULL == pcEnd)
    {
      break;
    }
    if (((size_t)(pcEnd - pcVal) < 64u) &&
        (DM_TRUE == bf_chat__tag_has_token_ci(pcVal, (size_t)(pcEnd - pcVal), "vault")))
    {
      return DM_TRUE;
    }
    pcCur = pcEnd + 1u;
  }
  return DM_FALSE;
}

static int bf_chat__v13_push_id(dm_io int64 **ppi64Arr, dm_io uint32 *pu32Cnt,
                                dm_io uint32 *pu32Cap, dm_in int64 i64BotID)
{
  if (*pu32Cnt >= *pu32Cap)
  {
    uint32 u32NewCap = (0u == *pu32Cap) ? 16u : (*pu32Cap * 2u);
    int64 *pi64New = (int64 *)dm_realloc_tag(*ppi64Arr, (size_t)u32NewCap * sizeof(int64));
    if (NULL == pi64New)
    {
      return DM_ALLOC;
    }
    *ppi64Arr = pi64New;
    *pu32Cap = u32NewCap;
  }
  (*ppi64Arr)[(*pu32Cnt)++] = i64BotID;
  return DM_OK;
}

static int bf_chat__v13_has_table_db(dm_in dm_db_st *pstDb, dm_in const char *pcTable,
                                     dm_out bool_t *pbExistsOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  *pbExistsOut = DM_FALSE;
  iRc = dm_db_prep(pstDb, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1;", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcTable, -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    *pbExistsOut = DM_TRUE;
    return DM_OK;
  }
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

int bf_chat__migrate_vault_fill_v13_init(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bHasCol = DM_FALSE;
  bool_t bHasChatRole = DM_FALSE;
  int64 *pi64MatchIDs = NULL;
  uint32 u32MatchCnt = 0u;
  uint32 u32MatchCap = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (NULL == pstDb)
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb, "PRAGMA table_info(chat_bot);", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstStmt)))
  {
    if (0 == strcmp(dm_db_col_text(pstStmt, 1), "vault_fill_mask"))
    {
      bHasCol = DM_TRUE;
    }
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_TRUE == bHasCol)
  {
    return DM_OK;
  }

  iRc = dm_db_exec(pstDb, "BEGIN IMMEDIATE;");
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_exec(pstDb,
                   "ALTER TABLE chat_bot ADD COLUMN vault_fill_mask INTEGER NOT NULL DEFAULT 0;");
  if (DM_OK == iRc)
  {
    iRc = bf_chat__v13_has_table_db(pstDb, "chat_role", &bHasChatRole);
  }
  if ((DM_OK == iRc) && (DM_TRUE == bHasChatRole))
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT b.id, r.role_prompt FROM chat_bot b "
                     "JOIN chat_role r ON b.role_id = r.id WHERE r.role_prompt != '';",
                     &pstStmt);
  }
  if ((DM_OK == iRc) && (DM_TRUE == bHasChatRole))
  {
    int iStepRc = DM_OK;
    while (DM_DB_ROW == (iStepRc = dm_db_step(pstStmt)))
    {
      if (DM_TRUE == bf_chat__legacy_role_prompt_had_vault_tag(dm_db_col_text(pstStmt, 1)))
      {
        iRc = bf_chat__v13_push_id(&pi64MatchIDs, &u32MatchCnt, &u32MatchCap,
                                   dm_db_col_int64(pstStmt, 0));
        if (DM_OK != iRc)
        {
          break;
        }
      }
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if ((DM_OK == iRc) && (DM_OK != iStepRc))
    {
      iRc = iStepRc;
    }
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32MatchCnt); u32I++)
  {
    iRc = dm_db_prep(pstDb, "UPDATE chat_bot SET vault_fill_mask = 3 WHERE id = ?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pi64MatchIDs[u32I]);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  if (NULL != pi64MatchIDs)
  {
    dm_free_tag(pi64MatchIDs);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_exec(pstDb, "COMMIT;");
    if (DM_OK == iRc)
    {
      return DM_OK;
    }
  }
  (void)dm_db_exec(pstDb, "ROLLBACK;");
  return iRc;
}
