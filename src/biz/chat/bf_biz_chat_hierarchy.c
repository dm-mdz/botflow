/**
 ******************************************************************************
 * @file    bf_biz_chat_hierarchy.c
 * @brief   BF-626 三层 Bot 组织架构（总管 / 工头 / 岗位）、父工头校验、降级解绑、
 *          主线程缓存查询与 bot_updated 推送助手。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.hierarchy"

#include "bf_biz_chat_priv.h"

#include <dm.h>
#include <dm/log.h>

#include <stdio.h>
#include <string.h>

/* ======================== 1. org_role 规范化与总管判定 ======================== */

bool_t bf_chat__org_role_valid(dm_in const char *pcRole)
{
  return ((NULL != pcRole) && ((0 == strcmp(pcRole, BF_CHAT_ORG_ROLE_WORKER)) ||
                               (0 == strcmp(pcRole, BF_CHAT_ORG_ROLE_FOREMAN))))
             ? DM_TRUE
             : DM_FALSE;
}

const char *bf_chat__normalize_org_role(dm_in const char *pcRaw)
{
  if ((NULL != pcRaw) && (0 == strcmp(pcRaw, BF_CHAT_ORG_ROLE_FOREMAN)))
  {
    return BF_CHAT_ORG_ROLE_FOREMAN;
  }
  return BF_CHAT_ORG_ROLE_WORKER;
}

bool_t bf_chat__db_is_proj_manager_bot(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                       dm_in int64 i64BotID, dm_in bool_t bSnapIsMgr)
{
  dm_stmt_st *pstStmt = NULL;
  bool_t bIsMgr = bSnapIsMgr;

  if ((DM_TRUE == bIsMgr) || (i64ProjID <= 0) || (i64BotID <= 0))
  {
    return bIsMgr;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT manager_bot_id FROM chat_proj WHERE id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
    if ((DM_DB_ROW == dm_db_step(pstStmt)) && (dm_db_col_int64(pstStmt, 0) == i64BotID))
    {
      bIsMgr = DM_TRUE;
    }
    dm_db_finalize(pstStmt);
  }
  return bIsMgr;
}

/* ======================== 2. 主线程执行缓存只读查询 ======================== */

bool_t bf_chat_bot_is_foreman_cached(dm_in int64 i64ProjIDOpt, dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  if (i64BotID <= 0)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    const bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
    if (pstC->bUsed && (pstC->i64BotID == i64BotID))
    {
      if ((i64ProjIDOpt > 0) && (pstC->i64ProjID != i64ProjIDOpt))
      {
        return DM_FALSE;
      }
      return (0 == strcmp(pstC->acOrgRole, BF_CHAT_ORG_ROLE_FOREMAN)) ? DM_TRUE : DM_FALSE;
    }
  }
  return DM_FALSE;
}

int bf_chat_bot_get_uid_cached(dm_in int64 i64BotID, dm_out char *pcUidOut, dm_in size_t uCap)
{
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;

  if ((i64BotID <= 0) || (NULL == pcUidOut) || (0u == uCap))
  {
    return DM_INVALID;
  }
  pcUidOut[0] = '\0';
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_lock(&g_stBfChatMgr.stConvCacheMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_UID_CACHE_MAX; u32I++)
  {
    const bf_chat_bot_uid_cache_st *pstB = &g_stBfChatMgr.astBotUidCache[u32I];
    if ((DM_TRUE == pstB->bUsed) && (pstB->i64BotID == i64BotID) && ('\0' != pstB->acBotUID[0]))
    {
      bf_chat__copy_str(pcUidOut, uCap, pstB->acBotUID);
      iRc = DM_OK;
      break;
    }
  }
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_unlock(&g_stBfChatMgr.stConvCacheMu);
  }
  if (DM_OK == iRc)
  {
    return DM_OK;
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    const bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
    if (pstC->bUsed && (pstC->i64BotID == i64BotID))
    {
      if ('\0' == pstC->acBotUID[0])
      {
        return DM_NOT_FOUND;
      }
      bf_chat__copy_str(pcUidOut, uCap, pstC->acBotUID);
      return DM_OK;
    }
  }
  return DM_NOT_FOUND;
}

typedef struct bf__chat_bot_uid_job
{
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  bf_chat_bot_uid_cb pfDone;
  void *pvUser;
} bf__chat_bot_uid_job_st;

static int bf__chat_bot_get_uid_async_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__chat_bot_uid_job_st *pstJ = (bf__chat_bot_uid_job_st *)pvUser;
  return bf_chat_bot_get_uid_db(pstDb, pstJ->i64BotID, pstJ->acBotUID, sizeof(pstJ->acBotUID));
}

static void bf__chat_bot_get_uid_async_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__chat_bot_uid_job_st *pstJ = (bf__chat_bot_uid_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, (DM_OK == iRc) ? pstJ->acBotUID : "", pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_bot_get_uid_async(dm_in int64 i64BotID, dm_in bf_chat_bot_uid_cb pfDone,
                              dm_io void *pvUser)
{
  bf__chat_bot_uid_job_st *pstJ = NULL;
  int iRc = DM_OK;
  if ((i64BotID <= 0) || (NULL == pfDone))
  {
    return DM_INVALID;
  }
  pstJ = (bf__chat_bot_uid_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf__chat_bot_get_uid_async_db_job, bf__chat_bot_get_uid_async_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int64 bf_chat_bot_find_id_by_uid_cached(dm_in const char *pcBotUid)
{
  uint32 u32I = 0u;
  int64 i64ID = 0;

  if ((NULL == pcBotUid) || ('\0' == pcBotUid[0]))
  {
    return 0;
  }
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_lock(&g_stBfChatMgr.stConvCacheMu);
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_UID_CACHE_MAX; u32I++)
  {
    const bf_chat_bot_uid_cache_st *pstB = &g_stBfChatMgr.astBotUidCache[u32I];
    if ((DM_TRUE == pstB->bUsed) && (0 == strcmp(pstB->acBotUID, pcBotUid)))
    {
      i64ID = pstB->i64BotID;
      break;
    }
  }
  if (DM_TRUE == g_stBfChatMgr.bConvCacheMuInited)
  {
    dm_mutex_unlock(&g_stBfChatMgr.stConvCacheMu);
  }
  if (i64ID > 0)
  {
    return i64ID;
  }
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    const bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
    if (pstC->bUsed && (0 == strcmp(pstC->acBotUID, pcBotUid)))
    {
      return pstC->i64BotID;
    }
  }
  return 0;
}

bool_t bf_chat_bot_get_vendor_cached(dm_in int64 i64BotID, dm_out char *pcVendorOut,
                                     dm_in size_t uCap)
{
  uint32 u32I = 0u;

  if ((i64BotID <= 0) || (NULL == pcVendorOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcVendorOut[0] = '\0';
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    const bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
    if (pstC->bUsed && (pstC->i64BotID == i64BotID))
    {
      if ('\0' == pstC->acVendor[0])
      {
        return DM_FALSE;
      }
      bf_chat__copy_str(pcVendorOut, uCap, pstC->acVendor);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

/* ======================== 3. BF-626 父工头校验、降级解绑与推送 ======================== */

int bf_chat__db_validate_parent_foreman(dm_in dm_db_st *pstDb, dm_in const bf_chat_bot_st *pstCur,
                                        dm_in bool_t bCurIsMgr, dm_in bool_t bWillBeForeman,
                                        dm_in const char *pcParentBotUID)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64ParentID = 0;
  int64 i64ParentProjID = 0;
  bool_t bParentEph = DM_FALSE;
  int64 i64ParentRetired = 0;
  char acParentOrgRole[BF_CHAT_ORG_ROLE_CAP] = "";
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstCur) || (NULL == pcParentBotUID))
  {
    return DM_INVALID;
  }
  if ((DM_TRUE == bCurIsMgr) || (DM_TRUE == pstCur->bEphemeral))
  {
    return DM_INVALID;
  }
  if ('\0' == pcParentBotUID[0])
  {
    return DM_OK;
  }
  if ((DM_TRUE == bWillBeForeman) || (0 == strcmp(pstCur->acBotUID, pcParentBotUID)))
  {
    return DM_INVALID;
  }

  iRc = dm_db_prep(pstDb,
                   "SELECT id, proj_id, ephemeral, retired_ms, COALESCE(org_role, 'worker') "
                   "FROM chat_bot WHERE bot_uid=?1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcParentBotUID, -1);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    return (DM_OK == iRc) ? DM_INVALID : iRc;
  }
  i64ParentID = dm_db_col_int64(pstStmt, 0);
  i64ParentProjID = dm_db_col_int64(pstStmt, 1);
  bParentEph = (0 != dm_db_col_int(pstStmt, 2)) ? DM_TRUE : DM_FALSE;
  i64ParentRetired = dm_db_col_int64(pstStmt, 3);
  bf_chat__copy_str(acParentOrgRole, sizeof(acParentOrgRole),
                    bf_chat__normalize_org_role(dm_db_col_text(pstStmt, 4)));
  dm_db_finalize(pstStmt);

  if ((i64ParentID <= 0) || (i64ParentID == pstCur->i64ID) ||
      (i64ParentProjID != pstCur->i64ProjID) || (DM_TRUE == bParentEph) || (i64ParentRetired > 0) ||
      (0 != strcmp(acParentOrgRole, BF_CHAT_ORG_ROLE_FOREMAN)))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == bf_chat__db_is_proj_manager_bot(pstDb, pstCur->i64ProjID, i64ParentID, DM_FALSE))
  {
    return DM_INVALID;
  }
  return DM_OK;
}

int bf_chat__db_clear_foreman_children(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                       dm_in const char *pcForemanUid, dm_in int64 i64NowMs,
                                       dm_out bf_chat_detached_bot_st *pastOut, dm_in uint32 u32Cap,
                                       dm_out uint32 *pu32CountOut)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  if (NULL != pu32CountOut)
  {
    *pu32CountOut = 0u;
  }
  if ((NULL == pstDb) || (i64ProjID <= 0) || (NULL == pcForemanUid) || ('\0' == pcForemanUid[0]))
  {
    return DM_OK;
  }

  if ((NULL != pastOut) && (u32Cap > 0u))
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, bot_uid FROM chat_bot "
                     "WHERE proj_id=?1 AND ephemeral=0 AND parent_bot_uid=?2;",
                     &pstStmt);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
    (void)dm_db_bind_text(pstStmt, 2, pcForemanUid, -1);
    while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32Cnt < u32Cap))
    {
      pastOut[u32Cnt].i64BotID = dm_db_col_int64(pstStmt, 0);
      bf_chat__copy_str(pastOut[u32Cnt].acBotUID, sizeof(pastOut[u32Cnt].acBotUID),
                        dm_db_col_text(pstStmt, 1));
      u32Cnt++;
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if ((DM_OK != iRc) && (DM_DB_ROW != iRc))
    {
      return iRc;
    }
  }

  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_bot SET parent_bot_uid='', updated_ms=?1 "
                   "WHERE proj_id=?2 AND ephemeral=0 AND parent_bot_uid=?3;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64NowMs);
  (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
  (void)dm_db_bind_text(pstStmt, 3, pcForemanUid, -1);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if ((DM_OK == iRc) && (NULL != pu32CountOut))
  {
    *pu32CountOut = u32Cnt;
  }
  return iRc;
}

void bf_chat__emit_bot_updated_push(dm_in const bf_chat_bot_st *pstBot)
{
  bf_chat_strbuf_st stSb;
  char acNum[224];

  if (NULL == pstBot)
  {
    return;
  }
  bf_chat__sb_init(&stSb);
  (void)snprintf(acNum, sizeof(acNum),
                 "{\"event\":\"bot_updated\",\"kind\":\"bot_updated\",\"bot_id\":%lld,"
                 "\"proj_id\":%lld,\"group_id\":%lld,\"role_id\":%lld,\"name\":\"",
                 (long long)pstBot->i64ID, (long long)pstBot->i64ProjID,
                 (long long)pstBot->i64GroupID, (long long)pstBot->i64RoleID);
  if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acNum)) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acName)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"role\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acRole)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"vendor\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acVendor)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"model\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acModel)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"effort\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acEffort)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"perm_mode\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acPermMode)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"service_tier\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acServiceTier)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"avatar_json\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acAvatarJson)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"exec_device_id\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acExecDeviceID)) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"org_role\":\"")) &&
      (DM_OK ==
       bf_chat__sb_append_json_escaped(&stSb, bf_chat__normalize_org_role(pstBot->acOrgRole))) &&
      (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"parent_bot_uid\":\"")) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acParentBotUID)))
  {
    (void)snprintf(acNum, sizeof(acNum),
                   "\",\"parent_bot_id\":%lld,\"pinned\":%s,\"hidden\":%s,\"sort_order\":%d,"
                   "\"bind_epoch\":%lld,\"handoff_summary\":%s}",
                   (long long)pstBot->i64ParentBotID, pstBot->bPinned ? "true" : "false",
                   pstBot->bHidden ? "true" : "false", (int)pstBot->i32SortOrder,
                   (long long)pstBot->i64BindEpoch, pstBot->bHandoffSummary ? "true" : "false");
    if (DM_OK == bf_chat__sb_append_cstr(&stSb, acNum))
    {
      bf_chat__emit_push(BF_CHAT_TOPIC_BOT, "bot.update", stSb.pcBuf);
    }
  }
  bf_chat__sb_free(&stSb);
}

void bf_chat__emit_detached_children(dm_in int64 i64ProjID,
                                     dm_in const bf_chat_detached_bot_st *pastDetached,
                                     dm_in uint32 u32Count)
{
  uint32 u32I = 0u;
  char acPush[224];

  if (NULL == pastDetached)
  {
    return;
  }
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if ('\0' != pastDetached[u32I].acBotUID[0])
    {
      bf_chat__notify_sync_change("bot", pastDetached[u32I].acBotUID, NULL);
    }
    if (pastDetached[u32I].i64BotID > 0)
    {
      (void)snprintf(acPush, sizeof(acPush),
                     "{\"event\":\"bot_updated\",\"kind\":\"bot_updated\",\"bot_id\":%lld,"
                     "\"proj_id\":%lld,\"parent_bot_id\":0,\"parent_bot_uid\":\"\"}",
                     (long long)pastDetached[u32I].i64BotID, (long long)i64ProjID);
      bf_chat__emit_push(BF_CHAT_TOPIC_BOT, "bot.update", acPush);
    }
  }
}
