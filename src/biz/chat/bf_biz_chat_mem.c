/**
 ******************************************************************************
 * @file    bf_biz_chat_mem.c
 * @brief   B2 双层记忆（4,000 Unicode 码点红线 / 单事务快照）与原生 AI 会话引用
 *          （chat_session_ref）持久化管理。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.mem"

#include "bf_biz_chat_priv.h"

#include <dm.h>
#include <dm/log.h>

#include <stdio.h>
#include <string.h>

/* ======================== 1. 双层记忆（4,000 Unicode 码点硬红线） ======================== */

typedef struct mem_job
{
  bool_t bIsWrite;
  char acScope[16];
  int64 i64BotID;
  char *pcContentIn;
  uint32 u32RunesIn;
  bf_chat_mem_st stOut;
  bf_chat_mem_cb pfDone;
  void *pvUser;
} mem_job_st;

static int bf_chat__mem_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  mem_job_st *pstJ = (mem_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  bf_chat__copy_str(pstJ->stOut.acScope, sizeof(pstJ->stOut.acScope), pstJ->acScope);
  pstJ->stOut.i64BotID = pstJ->i64BotID;

  if (pstJ->bIsWrite)
  {
    iRc = dm_db_begin(pstDb);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    if (0 == strcmp(pstJ->acScope, "global"))
    {
      iRc = dm_db_prep(pstDb,
                       "INSERT INTO chat_mem_global (id, content, updated_ms) VALUES (1, ?1, ?2) "
                       "ON CONFLICT(id) DO UPDATE SET content=?1, updated_ms=?2;",
                       &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_text(pstStmt, 1, pstJ->pcContentIn, -1);
        (void)dm_db_bind_int64(pstStmt, 2, i64Now);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
      }
    }
    else
    {
      iRc = dm_db_prep(pstDb,
                       "INSERT INTO chat_mem_bot (bot_id, content, updated_ms) VALUES (?1, ?2, ?3) "
                       "ON CONFLICT(bot_id) DO UPDATE SET content=?2, updated_ms=?3;",
                       &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
        (void)dm_db_bind_text(pstStmt, 2, pstJ->pcContentIn, -1);
        (void)dm_db_bind_int64(pstStmt, 3, i64Now);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
      }
    }
    if (DM_OK == iRc)
    {
      iRc = dm_db_commit(pstDb);
      if (DM_OK == iRc)
      {
        pstJ->stOut.pcContent = bf_chat__strdup(pstJ->pcContentIn);
        pstJ->stOut.u32RuneCount = pstJ->u32RunesIn;
        pstJ->stOut.i64UpdatedMs = i64Now;
      }
    }
    else
    {
      dm_db_rollback(pstDb);
    }
    return iRc;
  }

  /* 读取 */
  if (0 == strcmp(pstJ->acScope, "global"))
  {
    iRc =
        dm_db_prep(pstDb, "SELECT content, updated_ms FROM chat_mem_global WHERE id=1;", &pstStmt);
  }
  else
  {
    iRc = dm_db_prep(pstDb, "SELECT content, updated_ms FROM chat_mem_bot WHERE bot_id=?1;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
    }
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    const char *pcTxt = dm_db_col_text(pstStmt, 0);
    pstJ->stOut.pcContent = bf_chat__strdup((NULL != pcTxt) ? pcTxt : "");
    pstJ->stOut.i64UpdatedMs = dm_db_col_int64(pstStmt, 1);
  }
  else
  {
    pstJ->stOut.pcContent = bf_chat__strdup("");
    pstJ->stOut.i64UpdatedMs = 0;
  }
  dm_db_finalize(pstStmt);
  if (NULL == pstJ->stOut.pcContent)
  {
    return DM_ALLOC;
  }
  (void)bf_chat_utf8_count_runes(pstJ->stOut.pcContent, strlen(pstJ->stOut.pcContent),
                                 &pstJ->stOut.u32RuneCount);
  return DM_OK;
}

static void bf_chat__mem_done(dm_in int iRc, dm_io void *pvUser)
{
  mem_job_st *pstJ = (mem_job_st *)pvUser;
  if ((DM_OK == iRc) && pstJ->bIsWrite)
  {
    char acKey[64];
    if (0 == strcmp(pstJ->acScope, "global"))
    {
      bf_chat__notify_sync_change("mem_global", "global", NULL);
    }
    else
    {
      (void)snprintf(acKey, sizeof(acKey), "bot:%lld", (long long)pstJ->i64BotID);
      bf_chat__notify_sync_change("mem_bot", acKey, NULL);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  bf_chat_mem_free(&pstJ->stOut);
  if (NULL != pstJ->pcContentIn)
  {
    dm_free_tag(pstJ->pcContentIn);
  }
  dm_free_tag(pstJ);
}

int bf_chat_mem_get(dm_in const char *pcScope, dm_in int64 i64BotID, dm_in bf_chat_mem_cb pfDone,
                    dm_io void *pvUser)
{
  mem_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (NULL == pcScope)
  {
    return DM_INVALID;
  }
  if ((0 != strcmp(pcScope, "global")) && (0 != strcmp(pcScope, "bot")))
  {
    return DM_INVALID;
  }
  if ((0 == strcmp(pcScope, "bot")) && (i64BotID <= 0))
  {
    return DM_INVALID;
  }

  pstJ = (mem_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIsWrite = DM_FALSE;
  bf_chat__copy_str(pstJ->acScope, sizeof(pstJ->acScope), pcScope);
  pstJ->i64BotID = i64BotID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__mem_db_job, bf_chat__mem_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_mem_set(dm_in const char *pcScope, dm_in int64 i64BotID, dm_in const char *pcContent,
                    dm_in size_t uByteLen, dm_in bool_t bFromMcp, dm_in int64 i64ProjID,
                    dm_in int64 i64CallerBotID, dm_in bf_chat_mem_cb pfDone, dm_io void *pvUser)
{
  mem_job_st *pstJ = NULL;
  uint32 u32Runes = 0u;
  int iRc = DM_OK;

  if (NULL == pcScope)
  {
    return DM_INVALID;
  }
  if ((0 != strcmp(pcScope, "global")) && (0 != strcmp(pcScope, "bot")))
  {
    return DM_INVALID;
  }
  if ((0 == strcmp(pcScope, "bot")) && (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  /* MCP 调用写 global 记忆强制校验管理 Bot（04 册 §2.7 / TC-CLI-014） */
  if (bFromMcp && (0 == strcmp(pcScope, "global")) &&
      !bf_chat__is_manager_bot(i64ProjID, i64CallerBotID))
  {
    return BF_MCP_E_FORBIDDEN;
  }

  iRc = bf_chat_utf8_count_runes(pcContent, uByteLen, &u32Runes);
  if (DM_OK != iRc)
  {
    return DM_INVALID;
  }
  if (u32Runes > BF_CHAT_MEM_MAX_RUNES)
  {
    return BF_CHAT_E_MEM_TOO_LONG;
  }

  pstJ = (mem_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bIsWrite = DM_TRUE;
  bf_chat__copy_str(pstJ->acScope, sizeof(pstJ->acScope), pcScope);
  pstJ->i64BotID = i64BotID;
  pstJ->u32RunesIn = u32Runes;
  pstJ->pcContentIn = (char *)dm_malloc_tag(uByteLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pcContentIn)
  {
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }
  if ((uByteLen > 0u) && (NULL != pcContent))
  {
    memcpy(pstJ->pcContentIn, pcContent, uByteLen);
  }
  pstJ->pcContentIn[uByteLen] = '\0';
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_chat__mem_db_job, bf_chat__mem_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcContentIn);
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 2. BF-552: 单事务一次读齐双层记忆快照 ======================== */

typedef struct mem_snap_job
{
  int64 i64ProjID;
  int64 i64BotID;
  bf_chat_memory_snapshot_st stOut;
  bf_chat_memory_snapshot_cb pfDone;
  void *pvUser;
} mem_snap_job_st;

static int bf_chat__mem_snap_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  mem_snap_job_st *pstJ = (mem_snap_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;

  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT content, updated_ms FROM chat_mem_global WHERE id=1;", &pstStmt))
  {
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcTxt = dm_db_col_text(pstStmt, 0);
      if ((NULL != pcTxt) && ('\0' != pcTxt[0]))
      {
        pstJ->stOut.pcGlobalContent = bf_chat__strdup(pcTxt);
      }
      pstJ->stOut.i64GlobalUpdatedMs = dm_db_col_int64(pstStmt, 1);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if ((pstJ->i64BotID > 0) &&
      (DM_OK == dm_db_prep(pstDb, "SELECT content, updated_ms FROM chat_mem_bot WHERE bot_id=?1;",
                           &pstStmt)))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcTxt = dm_db_col_text(pstStmt, 0);
      if ((NULL != pcTxt) && ('\0' != pcTxt[0]))
      {
        pstJ->stOut.pcBotContent = bf_chat__strdup(pcTxt);
      }
      pstJ->stOut.i64BotUpdatedMs = dm_db_col_int64(pstStmt, 1);
    }
    dm_db_finalize(pstStmt);
  }
  return DM_OK;
}

static void bf_chat__mem_snap_done(dm_in int iRc, dm_io void *pvUser)
{
  mem_snap_job_st *pstJ = (mem_snap_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, (DM_OK == iRc) ? &pstJ->stOut : NULL, pstJ->pvUser);
  }
  if (NULL != pstJ->stOut.pcGlobalContent)
  {
    dm_free_tag(pstJ->stOut.pcGlobalContent);
  }
  if (NULL != pstJ->stOut.pcBotContent)
  {
    dm_free_tag(pstJ->stOut.pcBotContent);
  }
  dm_free_tag(pstJ);
}

int bf_chat_memory_snapshot_get(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                dm_in bf_chat_memory_snapshot_cb pfDone, dm_io void *pvUser)
{
  mem_snap_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (NULL == pfDone)
  {
    return DM_INVALID;
  }
  pstJ = (mem_snap_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__mem_snap_db_job, bf_chat__mem_snap_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 3. chat_session_ref 管理 ======================== */

typedef struct sess_op_job
{
  int iOp; /* 0=upsert, 1=rebind, 2=new */
  bf_chat_session_ref_st stIn;
  char acLocalDeviceID[BF_CHAT_DEV_CAP];
  char acActionId[96];
  bool_t bWriteHandoff;
  int64 i64SysMsgID;
  int64 i64SysSeq;
  int64 i64SysMs;
  char acSysMsgUID[BF_CHAT_UID_CAP];
  bool_t bSysDedupHit;
  bf_chat_rc_cb pfDone;
  void *pvUser;
} sess_op_job_st;

static int bf_chat__sess_op_seen_seq_db(dm_in dm_db_st *pstDb, dm_in const sess_op_job_st *pstJ,
                                        dm_in int64 i64Now)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb,
                       "UPDATE chat_session_ref "
                       "SET last_seen_conv_seq=MAX(last_seen_conv_seq, ?1), updated_ms=?2 "
                       "WHERE bot_id=?3 AND device_id=?4 AND vendor=?5;",
                       &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->stIn.i64LastSeenConvSeq);
    (void)dm_db_bind_int64(pstStmt, 2, i64Now);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->stIn.i64BotID);
    (void)dm_db_bind_text(pstStmt, 4, bf_chat__norm_sess_device_id(pstJ->stIn.acDeviceID), -1);
    (void)dm_db_bind_text(pstStmt, 5, pstJ->stIn.acVendor, -1);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  return iRc;
}

static int bf_chat__sess_op_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sess_op_job_st *pstJ = (sess_op_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if (0 == pstJ->iOp)
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_session_ref "
                     "(bot_id, device_id, vendor, native_sess_id, cwd_norm, skip_perms, "
                     " last_seen_conv_seq, created_ms, updated_ms) "
                     "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?8) "
                     "ON CONFLICT(bot_id, device_id, vendor) DO UPDATE SET "
                     "  native_sess_id=?4, cwd_norm=?5, skip_perms=?6, "
                     "  last_seen_conv_seq=MAX(chat_session_ref.last_seen_conv_seq, ?7), "
                     "  updated_ms=?8;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->stIn.i64BotID);
      (void)dm_db_bind_text(pstStmt, 2, bf_chat__norm_sess_device_id(pstJ->stIn.acDeviceID), -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->stIn.acVendor, -1);
      (void)dm_db_bind_text(pstStmt, 4, pstJ->stIn.acNativeSessID, -1);
      (void)dm_db_bind_text(pstStmt, 5, pstJ->stIn.acCwdNorm, -1);
      (void)dm_db_bind_int(pstStmt, 6, pstJ->stIn.bSkipPerms ? 1 : 0);
      (void)dm_db_bind_int64(pstStmt, 7, pstJ->stIn.i64LastSeenConvSeq);
      (void)dm_db_bind_int64(pstStmt, 8, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  else if (1 == pstJ->iOp)
  {
    bf_chat_bot_st stBot;
    iRc = bf_chat__db_load_bot(pstDb, pstJ->stIn.i64BotID, &stBot);
    if (DM_OK == iRc)
    {
      iRc = dm_db_prep(pstDb,
                       "INSERT INTO chat_session_ref "
                       "(bot_id, device_id, vendor, native_sess_id, cwd_norm, skip_perms, "
                       " created_ms, updated_ms) "
                       "VALUES (?1, ?2, ?3, ?4, '', ?5, ?6, ?6) "
                       "ON CONFLICT(bot_id, device_id, vendor) DO UPDATE SET "
                       "  native_sess_id=?4, skip_perms=?5, updated_ms=?6;",
                       &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstStmt, 1, pstJ->stIn.i64BotID);
        (void)dm_db_bind_text(pstStmt, 2, bf_chat__norm_sess_device_id(stBot.acExecDeviceID), -1);
        (void)dm_db_bind_text(pstStmt, 3, stBot.acVendor, -1);
        (void)dm_db_bind_text(pstStmt, 4, pstJ->stIn.acNativeSessID, -1);
        (void)dm_db_bind_int(pstStmt, 5, stBot.bSkipPerms ? 1 : 0);
        (void)dm_db_bind_int64(pstStmt, 6, i64Now);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
      }
    }
  }
  else if (3 == pstJ->iOp)
  {
    iRc = bf_chat__sess_op_seen_seq_db(pstDb, pstJ, i64Now);
  }
  else
  {
    if (DM_TRUE == pstJ->bWriteHandoff)
    {
      if (pstJ->stIn.i64ConvID > 0)
      {
        char acClientID[160];
        char acNonce[BF_CHAT_UID_CAP];
        bf_chat_sys_msg_in_st stSysIn;
        bf_chat_sys_msg_out_st stSysOut;
        if ('\0' != pstJ->acActionId[0])
        {
          (void)snprintf(acClientID, sizeof(acClientID), "sess_new:%lld:%lld:%s",
                         (long long)pstJ->stIn.i64ConvID, (long long)pstJ->stIn.i64BotID,
                         pstJ->acActionId);
        }
        else
        {
          bf_chat__gen_uuid(acNonce, sizeof(acNonce));
          (void)snprintf(acClientID, sizeof(acClientID), "sess_new:%lld:%lld:%s",
                         (long long)pstJ->stIn.i64ConvID, (long long)pstJ->stIn.i64BotID, acNonce);
        }
        memset(&stSysIn, 0, sizeof(stSysIn));
        stSysIn.i64ConvID = pstJ->stIn.i64ConvID;
        stSysIn.pcClientMsgID = acClientID;
        stSysIn.pcMsgKind = "compaction";
        stSysIn.pcBodyText = "已新建干净底层会话并记录交接摘要。";
        stSysIn.pcCardJson = "{\"mode\":\"session_new\"}";
        stSysIn.pcOriginDeviceID = pstJ->acLocalDeviceID;
        stSysIn.i64NowMs = i64Now;
        iRc = bf_chat__db_insert_system_msg_ex(pstDb, &stSysIn, &stSysOut);
        if (DM_OK == iRc)
        {
          pstJ->i64SysMsgID = stSysOut.i64MsgID;
          pstJ->i64SysSeq = stSysOut.i64ConvSeq;
          pstJ->i64SysMs = i64Now;
          bf_chat__copy_str(pstJ->acSysMsgUID, sizeof(pstJ->acSysMsgUID), stSysOut.acMsgUID);
          pstJ->bSysDedupHit = stSysOut.bDedupHit;
        }
      }
      if ((DM_OK == iRc) && (DM_FALSE == pstJ->bSysDedupHit))
      {
        bf_chat_soft_reset_in_st stSr;
        memset(&stSr, 0, sizeof(stSr));
        stSr.i64BotID = pstJ->stIn.i64BotID;
        stSr.i64ConvID = pstJ->stIn.i64ConvID;
        stSr.i64NowMs = i64Now;
        iRc = bf_chat__session_soft_reset_db(pstDb, &stSr);
      }
    }
    else
    {
      iRc = dm_db_prep(pstDb, "DELETE FROM chat_session_ref WHERE bot_id=?1;", &pstStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstStmt, 1, pstJ->stIn.i64BotID);
        iRc = dm_db_step(pstStmt);
        dm_db_finalize(pstStmt);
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

static void bf_chat__sess_op_done(dm_in int iRc, dm_io void *pvUser)
{
  sess_op_job_st *pstJ = (sess_op_job_st *)pvUser;
  if ((DM_OK == iRc) && (2 == pstJ->iOp))
  {
    if (DM_FALSE == pstJ->bWriteHandoff)
    {
      bf_chat__redline_clear_mem(pstJ->stIn.i64BotID, pstJ->stIn.i64ConvID);
    }
    else if ((pstJ->i64SysMsgID > 0) && (DM_FALSE == pstJ->bSysDedupHit))
    {
      bf_chat_msg_send_out_st stM;
      memset(&stM, 0, sizeof(stM));
      stM.i64MsgID = pstJ->i64SysMsgID;
      stM.i64ConvSeq = pstJ->i64SysSeq;
      stM.eQueueState = BF_QSTATE_SENT;
      bf_chat__copy_str(stM.acMsgUID, sizeof(stM.acMsgUID), pstJ->acSysMsgUID);
      bf_chat__emit_msg_created_push(&stM, pstJ->stIn.i64ConvID, 0, pstJ->i64SysMs, "compaction",
                                     "", "已新建干净底层会话并记录交接摘要。", "[]",
                                     "{\"mode\":\"session_new\"}");
      if ('\0' != pstJ->acSysMsgUID[0])
      {
        bf_chat__notify_sync_change("msg", pstJ->acSysMsgUID, NULL);
      }
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_session_upsert(dm_in const bf_chat_session_ref_st *pstIn, dm_in bf_chat_rc_cb pfDone,
                           dm_io void *pvUser)
{
  sess_op_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64BotID <= 0) || ('\0' == pstIn->acDeviceID[0]) ||
      ('\0' == pstIn->acVendor[0]) || ('\0' == pstIn->acNativeSessID[0]))
  {
    return DM_INVALID;
  }
  pstJ = (sess_op_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->iOp = 0;
  pstJ->stIn = *pstIn;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__sess_op_db_job, bf_chat__sess_op_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_session_update_seen_seq(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                                    dm_in const char *pcVendor, dm_in int64 i64LastSeenConvSeq,
                                    dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  sess_op_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64BotID <= 0) || bf_chat__str_blank(pcVendor) || (i64LastSeenConvSeq < 0))
  {
    return DM_INVALID;
  }
  pstJ = (sess_op_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->iOp = 3;
  pstJ->stIn.i64BotID = i64BotID;
  bf_chat__copy_str(pstJ->stIn.acDeviceID, sizeof(pstJ->stIn.acDeviceID),
                    (NULL != pcDeviceID) ? pcDeviceID : "");
  bf_chat__copy_str(pstJ->stIn.acVendor, sizeof(pstJ->stIn.acVendor), pcVendor);
  pstJ->stIn.i64LastSeenConvSeq = i64LastSeenConvSeq;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__sess_op_db_job, bf_chat__sess_op_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_session_rebind(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                           dm_in const char *pcNativeSessID, dm_in bf_chat_rc_cb pfDone,
                           dm_io void *pvUser)
{
  sess_op_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64BotID <= 0) || bf_chat__str_blank(pcNativeSessID))
  {
    return DM_INVALID;
  }
  pstJ = (sess_op_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->iOp = 1;
  pstJ->stIn.i64BotID = i64BotID;
  pstJ->stIn.i64ConvID = i64ConvID;
  bf_chat__copy_str(pstJ->stIn.acNativeSessID, sizeof(pstJ->stIn.acNativeSessID), pcNativeSessID);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__sess_op_db_job, bf_chat__sess_op_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_session_new_ex(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in bool_t bWriteHandoff,
                           dm_in const char *pcActionIdOpt, dm_in bf_chat_rc_cb pfDone,
                           dm_io void *pvUser)
{
  sess_op_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (sess_op_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->iOp = 2;
  pstJ->stIn.i64BotID = i64BotID;
  pstJ->stIn.i64ConvID = i64ConvID;
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    g_stBfChatMgr.acLocalDeviceID);
  if ((NULL != pcActionIdOpt) && ('\0' != pcActionIdOpt[0]))
  {
    bf_chat__copy_str(pstJ->acActionId, sizeof(pstJ->acActionId), pcActionIdOpt);
  }
  pstJ->bWriteHandoff = bWriteHandoff;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__sess_op_db_job, bf_chat__sess_op_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_session_new(dm_in int64 i64BotID, dm_in int64 i64ConvID, dm_in bool_t bWriteHandoff,
                        dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  return bf_chat_session_new_ex(i64BotID, i64ConvID, bWriteHandoff, NULL, pfDone, pvUser);
}

typedef struct sess_list_job
{
  int64 i64BotID;
  bf_chat_session_ref_st *pastSess;
  uint32 u32Count;
  bf_chat_sess_list_cb pfDone;
  void *pvUser;
} sess_list_job_st;

static int bf_chat__sess_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sess_list_job_st *pstJ = (sess_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cap = 64u;
  int iRc = DM_OK;

  pstJ->pastSess = (bf_chat_session_ref_st *)dm_calloc_tag(u32Cap, sizeof(bf_chat_session_ref_st),
                                                           DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pastSess)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id, bot_id, device_id, vendor, native_sess_id, cwd_norm, "
                   "       skip_perms, created_ms, updated_ms, last_seen_conv_seq "
                   "FROM chat_session_ref WHERE bot_id=?1 AND native_sess_id != '' "
                   "ORDER BY updated_ms DESC, id DESC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (pstJ->u32Count < u32Cap))
  {
    bf_chat_session_ref_st *pstS = &pstJ->pastSess[pstJ->u32Count++];
    pstS->i64ID = dm_db_col_int64(pstStmt, 0);
    pstS->i64BotID = dm_db_col_int64(pstStmt, 1);
    pstS->i64ConvID = 0;
    bf_chat__copy_str(pstS->acDeviceID, sizeof(pstS->acDeviceID), dm_db_col_text(pstStmt, 2));
    bf_chat__copy_str(pstS->acVendor, sizeof(pstS->acVendor), dm_db_col_text(pstStmt, 3));
    bf_chat__copy_str(pstS->acNativeSessID, sizeof(pstS->acNativeSessID),
                      dm_db_col_text(pstStmt, 4));
    bf_chat__copy_str(pstS->acCwdNorm, sizeof(pstS->acCwdNorm), dm_db_col_text(pstStmt, 5));
    pstS->bSkipPerms = (0 != dm_db_col_int(pstStmt, 6)) ? DM_TRUE : DM_FALSE;
    pstS->i64CreatedMs = dm_db_col_int64(pstStmt, 7);
    pstS->i64UpdatedMs = dm_db_col_int64(pstStmt, 8);
    pstS->i64LastSeenConvSeq = dm_db_col_int64(pstStmt, 9);
  }
  dm_db_finalize(pstStmt);
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static void bf_chat__sess_list_done(dm_in int iRc, dm_io void *pvUser)
{
  sess_list_job_st *pstJ = (sess_list_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pastSess, pstJ->u32Count, pstJ->pvUser);
  }
  if (NULL != pstJ->pastSess)
  {
    dm_free_tag(pstJ->pastSess);
  }
  dm_free_tag(pstJ);
}

int bf_chat_session_list(dm_in int64 i64BotID, dm_in bf_chat_sess_list_cb pfDone,
                         dm_io void *pvUser)
{
  sess_list_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (sess_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64BotID = i64BotID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__sess_list_db_job, bf_chat__sess_list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
