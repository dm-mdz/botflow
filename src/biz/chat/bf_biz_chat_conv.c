/**
 ******************************************************************************
 * @file    bf_biz_chat_conv.c
 * @brief   B2 会话 CRUD 与群解散保护实现。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.conv"

#include "bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"

#include <dm.h>
#include <dm/log.h>

#include <stdio.h>
#include <string.h>

/* ======================== 会话 CRUD 与群解散保护 ======================== */

typedef struct conv_create_job
{
  int64 i64ProjID;
  char acKind[BF_CHAT_SHORT_CAP];
  char acTitle[BF_CHAT_NAME_CAP];
  int64 i64GroupID;
  uint32 u32MemberCount;
  int64 ai64Members[BF_CHAT_CONV_MEMBER_MAX];
  int64 i64OutID;
  char acOutUid[BF_CHAT_UID_CAP];
  bool_t bReusedExisting;
  bool_t bBothManagersSnap;
  bf_chat_id_cb pfDone;
  void *pvUser;
} conv_create_job_st;

static bool_t bf_chat__conv_member_is_manager(dm_in int64 i64FallbackProjID, dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  int64 i64Proj = 0;

  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    const bf_chat_bot_exec_cache_st *pstC = &g_stBfChatMgr.astExecCache[u32I];
    if ((DM_TRUE == pstC->bUsed) && (pstC->i64BotID == i64BotID))
    {
      i64Proj = pstC->i64ProjID;
      break;
    }
  }
  if (i64Proj > 0)
  {
    return bf_chat__is_manager_bot(i64Proj, i64BotID);
  }
  if (DM_TRUE == bf_chat__is_manager_bot(0, i64BotID))
  {
    return DM_TRUE;
  }
  return (i64FallbackProjID > 0) ? bf_chat__is_manager_bot(i64FallbackProjID, i64BotID) : DM_FALSE;
}

static int bf_chat__conv_validate_dm_bots_db(dm_in dm_db_st *pstDb, dm_io conv_create_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Found = 0u;
  uint32 u32SameProj = 0u;
  char acNameA[BF_CHAT_NAME_CAP] = "";
  char acNameB[BF_CHAT_NAME_CAP] = "";
  int iRc =
      dm_db_prep(pstDb, "SELECT id, proj_id, name FROM chat_bot WHERE id IN (?1, ?2);", &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->ai64Members[0]);
  (void)dm_db_bind_int64(pstStmt, 2, pstJ->ai64Members[1]);
  while (DM_DB_ROW == dm_db_step(pstStmt))
  {
    int64 i64Bid = dm_db_col_int64(pstStmt, 0);
    const char *pcName = dm_db_col_text(pstStmt, 2);
    u32Found++;
    if (dm_db_col_int64(pstStmt, 1) == pstJ->i64ProjID)
      u32SameProj++;
    if (i64Bid == pstJ->ai64Members[0])
      bf_chat__copy_str(acNameA, sizeof(acNameA), pcName);
    else if (i64Bid == pstJ->ai64Members[1])
      bf_chat__copy_str(acNameB, sizeof(acNameB), pcName);
  }
  dm_db_finalize(pstStmt);
  if (u32Found < 2u)
    return DM_NOT_FOUND;
  if ((u32SameProj < 2u) && ((DM_TRUE != pstJ->bBothManagersSnap) || (u32SameProj < 1u)))
    return BF_MCP_E_FORBIDDEN;
  if (('\0' == pstJ->acTitle[0]) && ('\0' != acNameA[0]) && ('\0' != acNameB[0]))
    (void)snprintf(pstJ->acTitle, sizeof(pstJ->acTitle), "%s \xE2\x86\x94 %s", acNameA, acNameB);
  return DM_OK;
}

static int bf_chat__conv_create_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  conv_create_job_st *pstJ = (conv_create_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* BF-571: dm_bot 校验任意同项目双 Bot（含子 Bot 互聊）并幂等复用未解散会话 */
  if (0 == strcmp(pstJ->acKind, "dm_bot"))
  {
    iRc = bf_chat__conv_validate_dm_bots_db(pstDb, pstJ);
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
    iRc =
        dm_db_prep(pstDb,
                   (DM_TRUE == pstJ->bBothManagersSnap)
                       ? "SELECT c.id, c.conv_uid FROM chat_conv c "
                         "WHERE c.kind='dm_bot' AND c.dissolved=0 "
                         "  AND EXISTS (SELECT 1 FROM chat_conv_member m1 "
                         "              WHERE m1.conv_id=c.id AND m1.bot_id=?2) "
                         "  AND EXISTS (SELECT 1 FROM chat_conv_member m2 "
                         "              WHERE m2.conv_id=c.id AND m2.bot_id=?3) "
                         "  AND (SELECT COUNT(1) FROM chat_conv_member m3 WHERE m3.conv_id=c.id)=2 "
                         "LIMIT 1;"
                       : "SELECT c.id, c.conv_uid FROM chat_conv c "
                         "WHERE c.proj_id=?1 AND c.kind='dm_bot' AND c.dissolved=0 "
                         "  AND EXISTS (SELECT 1 FROM chat_conv_member m1 "
                         "              WHERE m1.conv_id=c.id AND m1.bot_id=?2) "
                         "  AND EXISTS (SELECT 1 FROM chat_conv_member m2 "
                         "              WHERE m2.conv_id=c.id AND m2.bot_id=?3) "
                         "  AND (SELECT COUNT(1) FROM chat_conv_member m3 WHERE m3.conv_id=c.id)=2 "
                         "LIMIT 1;",
                   &pstStmt);
    if (DM_OK == iRc)
    {
      if (DM_TRUE != pstJ->bBothManagersSnap)
      {
        (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
      }
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->ai64Members[0]);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->ai64Members[1]);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        pstJ->i64OutID = dm_db_col_int64(pstStmt, 0);
        bf_chat__copy_str(pstJ->acOutUid, sizeof(pstJ->acOutUid), dm_db_col_text(pstStmt, 1));
        pstJ->bReusedExisting = DM_TRUE;
        dm_db_finalize(pstStmt);
        return dm_db_commit(pstDb);
      }
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }

  bf_chat__gen_uuid(pstJ->acOutUid, sizeof(pstJ->acOutUid));
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_conv (conv_uid, proj_id, kind, title, group_id, pinned, "
                   "dissolved, last_seq, last_read_seq, last_msg_ms, created_ms, updated_ms) "
                   "VALUES (?1, ?2, ?3, ?4, ?5, 0, 0, 0, 0, 0, ?6, ?6);",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->acOutUid, -1);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
    (void)dm_db_bind_text(pstStmt, 3, pstJ->acKind, -1);
    (void)dm_db_bind_text(pstStmt, 4, pstJ->acTitle, -1);
    (void)dm_db_bind_int64(pstStmt, 5, pstJ->i64GroupID);
    (void)dm_db_bind_int64(pstStmt, 6, i64Now);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if (DM_OK == iRc)
    {
      pstJ->i64OutID = dm_db_last_rowid(pstDb);
    }
  }

  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstJ->u32MemberCount); u32I++)
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT OR IGNORE INTO chat_conv_member (conv_id, bot_id, joined_ms) "
                     "VALUES (?1, ?2, ?3);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64OutID);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->ai64Members[u32I]);
      (void)dm_db_bind_int64(pstStmt, 3, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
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

static void bf_chat__conv_create_done(dm_in int iRc, dm_io void *pvUser)
{
  conv_create_job_st *pstJ = (conv_create_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    bf_chat__conv_cache_upsert(pstJ->i64OutID, pstJ->acOutUid);
  }
  if ((DM_OK == iRc) && (DM_FALSE == pstJ->bReusedExisting))
  {
    bf_chat_strbuf_st stSb;
    char acNum[160];
    uint32 u32I = 0u;
    int iBuildRc = DM_OK;

    bf_chat__notify_sync_change("conv", pstJ->acOutUid, NULL);
    bf_chat__sb_init(&stSb);
    (void)snprintf(acNum, sizeof(acNum),
                   "{\"event\":\"conv_created\",\"conv_id\":%lld,\"proj_id\":%lld,\"kind\":\"",
                   (long long)pstJ->i64OutID, (long long)pstJ->i64ProjID);
    if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acNum)) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acKind)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"title\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acTitle)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"member_bot_ids\":[")))
    {
      for (u32I = 0u; (DM_OK == iBuildRc) && (u32I < pstJ->u32MemberCount); u32I++)
      {
        (void)snprintf(acNum, sizeof(acNum), "%s%lld", (u32I > 0u) ? "," : "",
                       (long long)pstJ->ai64Members[u32I]);
        iBuildRc = bf_chat__sb_append_cstr(&stSb, acNum);
      }
      if ((DM_OK == iBuildRc) && (DM_OK == bf_chat__sb_append_cstr(&stSb, "]}")))
      {
        bf_chat__emit_push(BF_CHAT_TOPIC_CONV, "conv.create", stSb.pcBuf);
      }
    }
    bf_chat__sb_free(&stSb);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->i64OutID, pstJ->acOutUid, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_conv_create(dm_in const bf_chat_conv_create_in_st *pstIn, dm_in bf_chat_id_cb pfDone,
                        dm_io void *pvUser)
{
  conv_create_job_st *pstJ = NULL;
  const char *pcCanonKind = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64ProjID <= 0) || (NULL == pstIn->pcKind) ||
      (pstIn->u32MemberCount > BF_CHAT_CONV_MEMBER_MAX))
  {
    return DM_INVALID;
  }
  pcCanonKind = pstIn->pcKind;
  /* BF-571: 统一 direct / dm 别名至规范契约 dm_bot（双 Bot）或 dm_human（单 Bot） */
  if ((0 == strcmp(pcCanonKind, "direct")) || (0 == strcmp(pcCanonKind, "dm")))
  {
    if (2u == pstIn->u32MemberCount)
    {
      pcCanonKind = "dm_bot";
    }
    else if (1u == pstIn->u32MemberCount)
    {
      pcCanonKind = "dm_human";
    }
    else
    {
      return DM_INVALID;
    }
  }
  if (0 == strcmp(pcCanonKind, "named_group"))
  {
    if (bf_chat__str_blank(pstIn->pcTitle) || (pstIn->u32MemberCount < 1u) ||
        (NULL == pstIn->pi64MemberBotIDs))
    {
      return DM_INVALID;
    }
  }
  else if (0 == strcmp(pcCanonKind, "dm_bot"))
  {
    if ((pstIn->u32MemberCount != 2u) || (NULL == pstIn->pi64MemberBotIDs) ||
        (pstIn->pi64MemberBotIDs[0] <= 0) || (pstIn->pi64MemberBotIDs[1] <= 0) ||
        (pstIn->pi64MemberBotIDs[0] == pstIn->pi64MemberBotIDs[1]))
    {
      return DM_INVALID;
    }
  }
  else if (0 == strcmp(pcCanonKind, "dm_human"))
  {
    if ((pstIn->u32MemberCount != 1u) || (NULL == pstIn->pi64MemberBotIDs) ||
        (pstIn->pi64MemberBotIDs[0] <= 0))
    {
      return DM_INVALID;
    }
  }
  else
  {
    return DM_INVALID;
  }

  pstJ = (conv_create_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = pstIn->i64ProjID;
  bf_chat__copy_str(pstJ->acKind, sizeof(pstJ->acKind), pcCanonKind);
  bf_chat__copy_str(pstJ->acTitle, sizeof(pstJ->acTitle), pstIn->pcTitle);
  pstJ->i64GroupID = pstIn->i64GroupID;
  pstJ->u32MemberCount = pstIn->u32MemberCount;
  for (u32I = 0u; u32I < pstIn->u32MemberCount; u32I++)
  {
    pstJ->ai64Members[u32I] = pstIn->pi64MemberBotIDs[u32I];
  }
  if ((0 == strcmp(pcCanonKind, "dm_bot")) && (2u == pstIn->u32MemberCount))
  {
    bool_t bM0 = bf_chat__conv_member_is_manager(pstIn->i64ProjID, pstIn->pi64MemberBotIDs[0]);
    bool_t bM1 = bf_chat__conv_member_is_manager(pstIn->i64ProjID, pstIn->pi64MemberBotIDs[1]);
    pstJ->bBothManagersSnap = ((DM_TRUE == bM0) && (DM_TRUE == bM1)) ? DM_TRUE : DM_FALSE;
  }
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_chat__conv_create_db_job, bf_chat__conv_create_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct conv_update_job
{
  int64 i64ConvID;
  uint32 u32Mask;
  char acTitle[BF_CHAT_NAME_CAP];
  bool_t bPinned;
  int64 i64GroupID;
  int64 i64MarkReadSeq;
  uint32 u32MemberCount;
  int64 ai64Members[BF_CHAT_CONV_MEMBER_MAX];
  char acUid[BF_CHAT_UID_CAP];
  bf_chat_rc_cb pfDone;
  void *pvUser;
} conv_update_job_st;

static int bf_chat__conv_update_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  conv_update_job_st *pstJ = (conv_update_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  char acTitle[BF_CHAT_NAME_CAP] = "";
  int iPinned = 0;
  int64 i64GroupID = 0;
  int64 i64ReadSeq = 0;
  int64 i64Now = bf_now_utc_ms();
  uint32 u32I = 0u;
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = dm_db_prep(pstDb,
                   "SELECT conv_uid, title, pinned, group_id, last_read_seq "
                   "FROM chat_conv WHERE id=?1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    dm_db_rollback(pstDb);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  bf_chat__copy_str(pstJ->acUid, sizeof(pstJ->acUid), dm_db_col_text(pstStmt, 0));
  bf_chat__copy_str(acTitle, sizeof(acTitle), dm_db_col_text(pstStmt, 1));
  iPinned = dm_db_col_int(pstStmt, 2);
  i64GroupID = dm_db_col_int64(pstStmt, 3);
  i64ReadSeq = dm_db_col_int64(pstStmt, 4);
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  if (0u != (pstJ->u32Mask & BF_CONV_UPD_TITLE))
  {
    bf_chat__copy_str(acTitle, sizeof(acTitle), pstJ->acTitle);
  }
  if (0u != (pstJ->u32Mask & BF_CONV_UPD_PINNED))
  {
    iPinned = pstJ->bPinned ? 1 : 0;
  }
  if (0u != (pstJ->u32Mask & BF_CONV_UPD_GROUP))
  {
    i64GroupID = pstJ->i64GroupID;
  }
  /* mark_read_seq 仅单调增大，绝不回退（TC-CLI-056） */
  if ((0u != (pstJ->u32Mask & BF_CONV_UPD_MARK_READ)) && (pstJ->i64MarkReadSeq > i64ReadSeq))
  {
    i64ReadSeq = pstJ->i64MarkReadSeq;
  }

  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_conv SET title=?1, pinned=?2, group_id=?3, last_read_seq=?4, "
                   "updated_ms=?5 WHERE id=?6;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, acTitle, -1);
    (void)dm_db_bind_int(pstStmt, 2, iPinned);
    (void)dm_db_bind_int64(pstStmt, 3, i64GroupID);
    (void)dm_db_bind_int64(pstStmt, 4, i64ReadSeq);
    (void)dm_db_bind_int64(pstStmt, 5, i64Now);
    (void)dm_db_bind_int64(pstStmt, 6, pstJ->i64ConvID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if ((DM_OK == iRc) && (0u != (pstJ->u32Mask & BF_CONV_UPD_MEMBERS)))
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM chat_conv_member WHERE conv_id=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    for (u32I = 0u; (DM_OK == iRc) && (u32I < pstJ->u32MemberCount); u32I++)
    {
      iRc = dm_db_prep(pstDb,
                       "INSERT OR IGNORE INTO chat_conv_member (conv_id, bot_id, joined_ms) "
                       "VALUES (?1, ?2, ?3);",
                       &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
        (void)dm_db_bind_int64(pstStmt, 2, pstJ->ai64Members[u32I]);
        (void)dm_db_bind_int64(pstStmt, 3, i64Now);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
        pstStmt = NULL;
      }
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

static void bf_chat__conv_update_done(dm_in int iRc, dm_io void *pvUser)
{
  conv_update_job_st *pstJ = (conv_update_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    bf_chat__notify_sync_change("conv", pstJ->acUid, NULL);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_conv_update(dm_in const bf_chat_conv_update_in_st *pstIn, dm_in bf_chat_rc_cb pfDone,
                        dm_io void *pvUser)
{
  conv_update_job_st *pstJ = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64ConvID <= 0) ||
      (pstIn->u32MemberCount > BF_CHAT_CONV_MEMBER_MAX))
  {
    return DM_INVALID;
  }
  pstJ = (conv_update_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ConvID = pstIn->i64ConvID;
  pstJ->u32Mask = pstIn->u32Mask;
  if (NULL != pstIn->pcTitle)
  {
    bf_chat__copy_str(pstJ->acTitle, sizeof(pstJ->acTitle), pstIn->pcTitle);
  }
  pstJ->bPinned = pstIn->bPinned;
  pstJ->i64GroupID = pstIn->i64GroupID;
  pstJ->i64MarkReadSeq = pstIn->i64MarkReadSeq;
  if ((0u != (pstIn->u32Mask & BF_CONV_UPD_MEMBERS)) && (NULL != pstIn->pi64MemberBotIDs))
  {
    pstJ->u32MemberCount = pstIn->u32MemberCount;
    for (u32I = 0u; u32I < pstIn->u32MemberCount; u32I++)
    {
      pstJ->ai64Members[u32I] = pstIn->pi64MemberBotIDs[u32I];
    }
  }
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_chat__conv_update_db_job, bf_chat__conv_update_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct conv_list_job
{
  int64 i64ProjID;
  bool_t bIncludeDissolved;
  bool_t bIncludeRetired;
  bool_t bCanSelfHeal;
  int64 ai64MissingDmBotIDs[16];
  uint32 u32MissingDmCount;
  bf_chat_conv_st *pastConvs;
  uint32 u32Count;
  bf_chat_conv_list_cb pfDone;
  void *pvUser;
} conv_list_job_st;

static bool_t bf_chat__conv_can_self_heal_primary(void)
{
  bf_cluster_status_st stCl;

  memset(&stCl, 0, sizeof(stCl));
  if (DM_OK != bf_cluster_status_get(&stCl))
  {
    return DM_TRUE; /* Standalone / cluster not initialized */
  }
  if ((BF_CROLE_PRIMARY != stCl.eRole) && (BF_CROLE_STANDALONE != stCl.eRole))
  {
    return DM_FALSE;
  }
  if (('\0' != stCl.acPrimaryDeviceID[0]) && ('\0' != stCl.acLocalDeviceID[0]) &&
      (0 != strcmp(stCl.acPrimaryDeviceID, stCl.acLocalDeviceID)))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void bf_chat__conv_store_member_info(dm_io bf_chat_conv_st *pstC,
                                            dm_in const bf_chat_conv_member_info_st *pstInfo)
{
  if (pstC->u32MemberInfoCount < BF_CHAT_CONV_MEMBER_META_MAX)
  {
    pstC->astMembers[pstC->u32MemberInfoCount++] = *pstInfo;
    return;
  }
  if (DM_TRUE == pstInfo->bCrossProject)
  {
    uint32 u32I = BF_CHAT_CONV_MEMBER_META_MAX;
    while (u32I > 0u)
    {
      u32I--;
      if (DM_FALSE == pstC->astMembers[u32I].bCrossProject)
      {
        pstC->astMembers[u32I] = *pstInfo;
        return;
      }
    }
  }
}

static void bf_chat__db_conv_list_fill_members(dm_in dm_db_st *pstDb, dm_io conv_list_job_st *pstJ)
{
  dm_stmt_st *pstMem = NULL;
  uint32 u32Tier = 0u;
  uint32 u32I = 0u;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT m.bot_id, COALESCE(b.proj_id,0), COALESCE(b.name,''), "
                          "       CASE WHEN COALESCE(r.name,'') != '' THEN r.name "
                          "            ELSE COALESCE(b.role_name,'') END, "
                          "       COALESCE(p.name,'') "
                          "FROM chat_conv_member m "
                          "LEFT JOIN chat_bot b ON b.id=m.bot_id "
                          "LEFT JOIN chat_role r ON r.id=b.role_id "
                          "LEFT JOIN chat_proj p ON p.id=b.proj_id "
                          "WHERE m.conv_id=?1 ORDER BY m.bot_id ASC;",
                          &pstMem))
  {
    u32Tier = 1u;
  }
  else if (DM_OK == dm_db_prep(pstDb,
                               "SELECT m.bot_id, COALESCE(b.proj_id,0), COALESCE(b.name,''), "
                               "       CASE WHEN COALESCE(r.name,'') != '' THEN r.name "
                               "            ELSE COALESCE(b.role_name,'') END, '' "
                               "FROM chat_conv_member m "
                               "LEFT JOIN chat_bot b ON b.id=m.bot_id "
                               "LEFT JOIN chat_role r ON r.id=b.role_id "
                               "WHERE m.conv_id=?1 ORDER BY m.bot_id ASC;",
                               &pstMem))
  {
    u32Tier = 2u;
  }
  else if (DM_OK == dm_db_prep(pstDb,
                               "SELECT bot_id FROM chat_conv_member WHERE conv_id=?1 "
                               "ORDER BY bot_id ASC;",
                               &pstMem))
  {
    u32Tier = 3u;
  }
  if (NULL == pstMem)
  {
    return;
  }
  for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
  {
    bf_chat_conv_st *pstC = &pstJ->pastConvs[u32I];
    dm_db_reset(pstMem);
    (void)dm_db_bind_int64(pstMem, 1, pstC->i64ID);
    while (DM_DB_ROW == dm_db_step(pstMem))
    {
      int64 i64BotID = dm_db_col_int64(pstMem, 0);
      if (pstC->u32MemberCount < BF_CHAT_CONV_MEMBER_MAX)
      {
        pstC->ai64MemberBotIDs[pstC->u32MemberCount++] = i64BotID;
      }
      if (u32Tier <= 2u)
      {
        bf_chat_conv_member_info_st stInfo;
        memset(&stInfo, 0, sizeof(stInfo));
        stInfo.i64BotID = i64BotID;
        stInfo.i64ProjID = dm_db_col_int64(pstMem, 1);
        stInfo.bCrossProject =
            ((stInfo.i64ProjID > 0) && (stInfo.i64ProjID != pstJ->i64ProjID)) ? DM_TRUE : DM_FALSE;
        if (DM_TRUE == stInfo.bCrossProject)
        {
          pstC->bCrossProject = DM_TRUE;
        }
        bf_chat__copy_str(stInfo.acName, sizeof(stInfo.acName), dm_db_col_text(pstMem, 2));
        bf_chat__copy_str(stInfo.acRoleName, sizeof(stInfo.acRoleName), dm_db_col_text(pstMem, 3));
        bf_chat__copy_str(stInfo.acProjName, sizeof(stInfo.acProjName), dm_db_col_text(pstMem, 4));
        bf_chat__conv_store_member_info(pstC, &stInfo);
      }
    }
  }
  dm_db_finalize(pstMem);
}

static int bf_chat__conv_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  conv_list_job_st *pstJ = (conv_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cap = 512u;
  int iRc = DM_OK;

  pstJ->pastConvs =
      (bf_chat_conv_st *)dm_calloc_tag(u32Cap, sizeof(bf_chat_conv_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pastConvs)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(
      pstDb,
      "SELECT c.id, c.conv_uid, c.proj_id, c.kind, c.title, c.group_id, c.pinned, c.dissolved, "
      "       c.last_seq, c.last_read_seq, c.last_msg_ms "
      "FROM chat_conv c "
      "WHERE (c.proj_id=?1 OR (c.kind='dm_bot' AND EXISTS ("
      "  SELECT 1 FROM chat_conv_member cm JOIN chat_bot cb ON cb.id=cm.bot_id "
      "  WHERE cm.conv_id=c.id AND cb.proj_id=?1))) "
      "AND (?2=1 OR c.dissolved=0) "
      "AND (?3=1 OR NOT (c.kind='dm_bot' AND EXISTS ("
      "  SELECT 1 FROM chat_conv_member m JOIN chat_bot b ON b.id=m.bot_id "
      "  WHERE m.conv_id=c.id AND b.ephemeral=1 AND b.retired_ms>0))) "
      "ORDER BY c.dissolved ASC, c.pinned DESC, c.last_msg_ms DESC, c.id ASC;",
      &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  (void)dm_db_bind_int(pstStmt, 2, pstJ->bIncludeDissolved ? 1 : 0);
  (void)dm_db_bind_int(pstStmt, 3, pstJ->bIncludeRetired ? 1 : 0);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (pstJ->u32Count < u32Cap))
  {
    bf_chat_conv_st *pstC = &pstJ->pastConvs[pstJ->u32Count++];
    pstC->i64ID = dm_db_col_int64(pstStmt, 0);
    bf_chat__copy_str(pstC->acConvUID, sizeof(pstC->acConvUID), dm_db_col_text(pstStmt, 1));
    pstC->i64ProjID = dm_db_col_int64(pstStmt, 2);
    pstC->bCrossProject = (pstC->i64ProjID != pstJ->i64ProjID) ? DM_TRUE : DM_FALSE;
    bf_chat__copy_str(pstC->acKind, sizeof(pstC->acKind), dm_db_col_text(pstStmt, 3));
    bf_chat__copy_str(pstC->acTitle, sizeof(pstC->acTitle), dm_db_col_text(pstStmt, 4));
    pstC->i64GroupID = dm_db_col_int64(pstStmt, 5);
    pstC->bPinned = (0 != dm_db_col_int(pstStmt, 6)) ? DM_TRUE : DM_FALSE;
    pstC->bDissolved = (0 != dm_db_col_int(pstStmt, 7)) ? DM_TRUE : DM_FALSE;
    pstC->i64LastSeq = dm_db_col_int64(pstStmt, 8);
    pstC->i64LastReadSeq = dm_db_col_int64(pstStmt, 9);
    pstC->i64UnreadCount =
        (pstC->i64LastSeq > pstC->i64LastReadSeq) ? (pstC->i64LastSeq - pstC->i64LastReadSeq) : 0;
    pstC->i64LastMsgMs = dm_db_col_int64(pstStmt, 10);
    if ('\0' != pstC->acConvUID[0])
    {
      bf_chat__conv_cache_upsert(pstC->i64ID, pstC->acConvUID);
    }
  }
  dm_db_finalize(pstStmt);
  bf_chat__db_conv_list_fill_members(pstDb, pstJ);
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }
  if ((DM_OK == iRc) && (DM_TRUE == pstJ->bCanSelfHeal))
  {
    dm_stmt_st *pstMiss = NULL;
    if (DM_OK ==
        dm_db_prep(pstDb,
                   "SELECT b.id FROM chat_bot b "
                   "WHERE b.proj_id=?1 AND b.hidden=0 AND NOT (b.ephemeral=1 AND b.retired_ms>0) "
                   "  AND NOT EXISTS ("
                   "    SELECT 1 FROM chat_conv c JOIN chat_conv_member m ON m.conv_id=c.id "
                   "    WHERE c.proj_id=?1 AND c.kind='dm_human' AND c.dissolved=0 "
                   "      AND m.bot_id=b.id) "
                   "ORDER BY b.id ASC LIMIT 16;",
                   &pstMiss))
    {
      (void)dm_db_bind_int64(pstMiss, 1, pstJ->i64ProjID);
      while ((pstJ->u32MissingDmCount < 16u) && (DM_DB_ROW == dm_db_step(pstMiss)))
      {
        pstJ->ai64MissingDmBotIDs[pstJ->u32MissingDmCount++] = dm_db_col_int64(pstMiss, 0);
      }
      dm_db_finalize(pstMiss);
    }
  }
  return iRc;
}

static void bf_chat__conv_list_done(dm_in int iRc, dm_io void *pvUser)
{
  conv_list_job_st *pstJ = (conv_list_job_st *)pvUser;
  if ((DM_OK == iRc) && (pstJ->u32MissingDmCount > 0u) && (DM_TRUE == pstJ->bCanSelfHeal) &&
      (DM_TRUE == bf_chat__conv_can_self_heal_primary()))
  {
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < pstJ->u32MissingDmCount; u32I++)
    {
      (void)bf_chat_conv_ensure_dm_human(pstJ->i64ProjID, pstJ->ai64MissingDmBotIDs[u32I], NULL,
                                         NULL);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pastConvs, pstJ->u32Count, pstJ->pvUser);
  }
  if (NULL != pstJ->pastConvs)
  {
    dm_free_tag(pstJ->pastConvs);
  }
  dm_free_tag(pstJ);
}

int bf_chat_conv_list_ex(dm_in int64 i64ProjID, dm_in bool_t bIncludeDissolved,
                         dm_in bool_t bIncludeRetired, dm_in bf_chat_conv_list_cb pfDone,
                         dm_io void *pvUser)
{
  conv_list_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64ProjID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (conv_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->bIncludeDissolved = bIncludeDissolved;
  pstJ->bIncludeRetired = bIncludeRetired;
  pstJ->bCanSelfHeal = bf_chat__conv_can_self_heal_primary();
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__conv_list_db_job, bf_chat__conv_list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_conv_list(dm_in int64 i64ProjID, dm_in bool_t bIncludeDissolved,
                      dm_in bf_chat_conv_list_cb pfDone, dm_io void *pvUser)
{
  return bf_chat_conv_list_ex(i64ProjID, bIncludeDissolved, DM_FALSE, pfDone, pvUser);
}

int bf_chat_conv_ensure_dm_bot(dm_in int64 i64ProjID, dm_in int64 i64BotA, dm_in int64 i64BotB,
                               dm_in bf_chat_id_cb pfDone, dm_io void *pvUser)
{
  int64 ai64Members[2];
  bf_chat_conv_create_in_st stIn;

  if ((i64ProjID <= 0) || (i64BotA <= 0) || (i64BotB <= 0) || (i64BotA == i64BotB))
  {
    return DM_INVALID;
  }
  memset(&stIn, 0, sizeof(stIn));
  ai64Members[0] = (i64BotA < i64BotB) ? i64BotA : i64BotB;
  ai64Members[1] = (i64BotA < i64BotB) ? i64BotB : i64BotA;
  stIn.i64ProjID = i64ProjID;
  stIn.pcKind = "dm_bot";
  stIn.pi64MemberBotIDs = ai64Members;
  stIn.u32MemberCount = 2u;
  return bf_chat_conv_create(&stIn, pfDone, pvUser);
}

typedef struct conv_dissolve_job
{
  int64 i64ConvID;
  char acUid[BF_CHAT_UID_CAP];
  char *pcWithdrawnUids;
  uint32 u32WithdrawnCount;
  bf_chat_rc_cb pfDone;
  void *pvUser;
} conv_dissolve_job_st;

static int bf_chat__db_withdraw_conv_queued(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                            dm_in int64 i64Now, dm_io conv_dissolve_job_st *pstJ)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64Cnt = 0;
  int iRc = dm_db_prep(
      pstDb, "SELECT COUNT(1) FROM chat_msg WHERE conv_id=?1 AND queue_state='QUEUED';", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i64Cnt = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (i64Cnt <= 0)
  {
    return DM_OK;
  }
  pstJ->pcWithdrawnUids =
      (char *)dm_calloc_tag((size_t)i64Cnt, BF_CHAT_UID_CAP, DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pcWithdrawnUids)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT msg_uid FROM chat_msg WHERE conv_id=?1 AND queue_state='QUEUED' "
                   "ORDER BY conv_seq ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (pstJ->u32WithdrawnCount < (uint32)i64Cnt))
  {
    const char *pcU = dm_db_col_text(pstStmt, 0);
    if ((NULL != pcU) && ('\0' != pcU[0]))
    {
      bf_chat__copy_str(pstJ->pcWithdrawnUids + ((size_t)pstJ->u32WithdrawnCount * BF_CHAT_UID_CAP),
                        BF_CHAT_UID_CAP, pcU);
      pstJ->u32WithdrawnCount++;
    }
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_msg SET queue_state='WITHDRAWN', updated_ms=?1 "
                   "WHERE conv_id=?2 AND queue_state='QUEUED';",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64Now);
    (void)dm_db_bind_int64(pstStmt, 2, i64ConvID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  return iRc;
}

static int bf_chat__conv_dissolve_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  conv_dissolve_job_st *pstJ = (conv_dissolve_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  char acKind[BF_CHAT_SHORT_CAP] = "";
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = dm_db_prep(pstDb, "SELECT conv_uid, kind FROM chat_conv WHERE id=?1;", &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ConvID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    dm_db_rollback(pstDb);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  bf_chat__copy_str(pstJ->acUid, sizeof(pstJ->acUid), dm_db_col_text(pstStmt, 0));
  bf_chat__copy_str(acKind, sizeof(acKind), dm_db_col_text(pstStmt, 1));
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  /* 仅限 named_group 允许解散 */
  if (0 != strcmp(acKind, "named_group"))
  {
    dm_db_rollback(pstDb);
    return DM_INVALID;
  }

  iRc = dm_db_prep(pstDb, "UPDATE chat_conv SET dissolved=1, updated_ms=?1 WHERE id=?2;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64Now);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ConvID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  /* 取消该群待处理排队，历史消息保留只读回看并同步退队状态 */
  if (DM_OK == iRc)
  {
    iRc = bf_chat__db_withdraw_conv_queued(pstDb, pstJ->i64ConvID, i64Now, pstJ);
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

static void bf_chat__conv_dissolve_done(dm_in int iRc, dm_io void *pvUser)
{
  conv_dissolve_job_st *pstJ = (conv_dissolve_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    char acPush[128];
    uint32 u32I = 0u;
    bf_chat__notify_sync_change("conv", pstJ->acUid, NULL);
    for (u32I = 0u; u32I < pstJ->u32WithdrawnCount; u32I++)
    {
      bf_chat__notify_sync_change("msg", pstJ->pcWithdrawnUids + ((size_t)u32I * BF_CHAT_UID_CAP),
                                  NULL);
    }
    (void)snprintf(acPush, sizeof(acPush), "{\"event\":\"conv_dissolved\",\"conv_id\":%lld}",
                   (long long)pstJ->i64ConvID);
    bf_chat__emit_push(BF_CHAT_TOPIC_CONV, "conv.dissolve", acPush);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  if (NULL != pstJ->pcWithdrawnUids)
  {
    dm_free_tag(pstJ->pcWithdrawnUids);
  }
  dm_free_tag(pstJ);
}

int bf_chat_conv_dissolve(dm_in int64 i64ConvID, dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  conv_dissolve_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64ConvID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (conv_dissolve_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ConvID = i64ConvID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__conv_dissolve_db_job, bf_chat__conv_dissolve_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
