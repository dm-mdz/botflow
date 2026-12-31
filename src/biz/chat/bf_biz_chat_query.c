/**
 ******************************************************************************
 * @file    bf_biz_chat_query.c
 * @brief   B2 对话模块只读 DB 查询接口（bot/conv UID 与 proj_id）、同步消息缺失附件
 *          索引与拉取触发，以及 B2 6 项项目级实体 proj_uid 解析（严守 BF-ARCH-01/02）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.query"

#include "bf_biz_chat_priv.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/json.h>
#include <dm/mem.h>
#include <dm/utf8.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ======================== 跨模块只读 DB 线程查询（归位 biz/chat） ======================== */

int bf_chat_bot_get_uid_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID, dm_out char *pcUidOut,
                           dm_in size_t uCap)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_NOT_FOUND;

  if ((NULL == pstDb) || (i64BotID <= 0) || (NULL == pcUidOut) || (0u == uCap))
  {
    return DM_INVALID;
  }
  pcUidOut[0] = '\0';
  if (DM_OK == dm_db_prep(pstDb, "SELECT bot_uid FROM chat_bot WHERE id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_chat__copy_str(pcUidOut, uCap, dm_db_col_text(pstStmt, 0));
      iRc = DM_OK;
    }
    dm_db_finalize(pstStmt);
  }
  return iRc;
}

int bf_chat_conv_get_uid_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID, dm_out char *pcUidOut,
                            dm_in size_t uCap)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_NOT_FOUND;

  if ((NULL == pstDb) || (i64ConvID <= 0) || (NULL == pcUidOut) || (0u == uCap))
  {
    return DM_INVALID;
  }
  pcUidOut[0] = '\0';
  if (DM_OK == dm_db_prep(pstDb, "SELECT conv_uid FROM chat_conv WHERE id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_chat__copy_str(pcUidOut, uCap, dm_db_col_text(pstStmt, 0));
      iRc = DM_OK;
    }
    dm_db_finalize(pstStmt);
  }
  return iRc;
}

int64 bf_chat_bot_find_id_by_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcBotUid)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64ID = 0;

  if ((NULL == pstDb) || (NULL == pcBotUid) || ('\0' == pcBotUid[0]))
  {
    return 0;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;", &pstStmt))
  {
    (void)dm_db_bind_text(pstStmt, 1, pcBotUid, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i64ID = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  return i64ID;
}

int64 bf_chat_conv_find_id_by_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcConvUid)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64ID = 0;

  if ((NULL == pstDb) || (NULL == pcConvUid) || ('\0' == pcConvUid[0]))
  {
    return 0;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT id FROM chat_conv WHERE conv_uid=?1;", &pstStmt))
  {
    (void)dm_db_bind_text(pstStmt, 1, pcConvUid, -1);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i64ID = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  return i64ID;
}

int64 bf_chat_conv_get_proj_id_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64ProjID = 0;

  if ((NULL == pstDb) || (i64ConvID <= 0))
  {
    return 0;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT proj_id FROM chat_conv WHERE id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      i64ProjID = dm_db_col_int64(pstStmt, 0);
    }
    dm_db_finalize(pstStmt);
  }
  return i64ProjID;
}

/* ======================== 同步消息缺失附件扫描与自动拉取 ======================== */

typedef struct bf__chat_missing_blob_job
{
  uint32 u32Count;
  char aacMissing[16][65];
} bf__chat_missing_blob_job_st;

static void bf__chat_index_attach_item_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                          dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                          dm_in const dm_json_val_t *pstR, dm_in uint32 u32I,
                                          dm_in const char *pcSha)
{
  char acPtr[48];
  char acBackfillSha[65];
  const char *pcPath = NULL;
  const char *pcName = NULL;
  const char *pcMime = NULL;
  const char *pcIdxPath = NULL;
  const char *pcEffSha = pcSha;
  int64 i64Size = 0;

  if (i64ProjID <= 0)
  {
    return;
  }
  (void)snprintf(acPtr, sizeof(acPtr), "/%u/path", (unsigned)u32I);
  pcPath = dm_json_str(pstR, acPtr, NULL);
  (void)snprintf(acPtr, sizeof(acPtr), "/%u/name", (unsigned)u32I);
  pcName = dm_json_str(pstR, acPtr, NULL);
  pcIdxPath = ((NULL != pcPath) && ('\0' != pcPath[0]))
                  ? pcPath
                  : (((NULL != pcName) && ('\0' != pcName[0])) ? pcName : pcSha);
  if ((NULL == pcIdxPath) || ('\0' == pcIdxPath[0]))
  {
    return;
  }
  (void)snprintf(acPtr, sizeof(acPtr), "/%u/mime_type", (unsigned)u32I);
  pcMime = dm_json_str(pstR, acPtr, NULL);
  (void)snprintf(acPtr, sizeof(acPtr), "/%u/size_bytes", (unsigned)u32I);
  i64Size = dm_json_int(pstR, acPtr, 0);
  /* BF-389: 若本机存在源附件文件，顺手补齐 CAS 与 blob_index，防止源端漏登导致跨机拉取失败 */
  memset(acBackfillSha, 0, sizeof(acBackfillSha));
  if ((NULL != pcPath) && ('\0' != pcPath[0]) &&
      (DM_OK == blob_index_ensure_local_file_db(pstDb, pcPath, pcSha, pcMime, "local",
                                                acBackfillSha, sizeof(acBackfillSha))) &&
      ((NULL == pcEffSha) || ('\0' == pcEffSha[0])) && ('\0' != acBackfillSha[0]))
  {
    pcEffSha = acBackfillSha;
  }
  (void)bf_biz_tool_attach_upsert_meta_db(pstDb, i64ProjID, i64BotID, i64ConvID, pcIdxPath,
                                          pcEffSha, pcMime, i64Size, "managed", NULL);
}

static void bf__chat_scan_attach_json_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                         dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                         dm_in const char *pcA,
                                         dm_io bf__chat_missing_blob_job_st *pstJ)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstD = dm_json_read(pcA, strlen(pcA), 65536u, &iErr);
  uint32 u32I = 0u;

  if (NULL == pstD)
  {
    return;
  }
  for (u32I = 0u; (u32I < 16u) && (pstJ->u32Count < 16u); u32I++)
  {
    const dm_json_val_t *pstR = dm_json_doc_root(pstD);
    char acPtr[40];
    const char *pcSha = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "/%u/sha256", (unsigned)u32I);
    pcSha = dm_json_str(pstR, acPtr, NULL);
    if (NULL == pcSha)
    {
      (void)snprintf(acPtr, sizeof(acPtr), "/%u/path", (unsigned)u32I);
      if (NULL == dm_json_str(pstR, acPtr, NULL))
      {
        break;
      }
    }
    bf__chat_index_attach_item_db(pstDb, i64ProjID, i64BotID, i64ConvID, pstR, u32I, pcSha);
    if ((NULL == pcSha) || (64u != strlen(pcSha)))
    {
      continue;
    }
    if (DM_FALSE == blob_index_exists_db(pstDb, pcSha))
    {
      bf_chat__copy_str(pstJ->aacMissing[pstJ->u32Count++], 65u, pcSha);
    }
  }
  dm_json_doc_free(pstD);
}

static int bf__chat_scan_missing_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__chat_missing_blob_job_st *pstJ = (bf__chat_missing_blob_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;

  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT m.conv_id, COALESCE(c.proj_id,0), m.sender_bot_id, "
                          "m.attachments_json FROM chat_msg m "
                          "LEFT JOIN chat_conv c ON c.id = m.conv_id "
                          "WHERE m.attachments_json != '[]' AND m.attachments_json != '' "
                          "ORDER BY m.id DESC LIMIT 16;",
                          &pstS))
  {
    return DM_OK;
  }
  while ((DM_DB_ROW == dm_db_step(pstS)) && (pstJ->u32Count < 16u))
  {
    int64 i64ConvID = dm_db_col_int64(pstS, 0);
    int64 i64ProjID = dm_db_col_int64(pstS, 1);
    int64 i64BotID = dm_db_col_int64(pstS, 2);
    const char *pcA = dm_db_col_text(pstS, 3);
    if ((NULL != pcA) && ('\0' != pcA[0]))
    {
      bf__chat_scan_attach_json_db(pstDb, i64ProjID, i64BotID, i64ConvID, pcA, pstJ);
    }
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void bf__chat_scan_missing_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__chat_missing_blob_job_st *pstJ = (bf__chat_missing_blob_job_st *)pvUser;
  uint32 u32I = 0u;

  if ((DM_OK == iRc) && (NULL != pstJ))
  {
    for (u32I = 0u; u32I < pstJ->u32Count; u32I++)
    {
      char acReq[160];
      int iLen = snprintf(acReq, sizeof(acReq), "{\"sha256\":\"%s\",\"req_id\":\"pull_%.12s\"}",
                          pstJ->aacMissing[u32I], pstJ->aacMissing[u32I]);
      if ((iLen > 0) && ((size_t)iLen < sizeof(acReq)))
      {
        (void)bf_svc_sync_send_blob(NULL, BF_BLOB_SUB_ATTACH_REQ, acReq, (uint32)iLen);
      }
    }
  }
  if (NULL != pstJ)
  {
    dm_free_tag(pstJ);
  }
}

void bf_chat_trigger_missing_blob_pull(void)
{
  bf__chat_missing_blob_job_st *pstJob =
      (bf__chat_missing_blob_job_st *)dm_calloc_tag(1u, sizeof(*pstJob), DM_MEM_TAG_SCENARIO);
  if ((NULL != pstJob) &&
      (DM_OK != dm_db_submit(bf__chat_scan_missing_db_job, bf__chat_scan_missing_done, pstJob)))
  {
    dm_free_tag(pstJob);
  }
}

/* ======================== B2 默认 L3 业务钩子装配 ======================== */

static bool_t bf__chat_hook_is_mgr_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                       dm_io void *pvUser)
{
  (void)pvUser;
  return bf_ws_is_manager_bot(i64ProjID, i64BotID);
}

static bool_t bf__chat_hook_is_bot_paused(dm_in int64 i64BotID, dm_out char *pcReason,
                                          dm_in size_t uCap, dm_io void *pvUser)
{
  (void)pvUser;
  return bf_task_is_bot_paused(i64BotID, pcReason, uCap);
}

static int bf__chat_hook_pause_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                   dm_in const char *pcReason, dm_io void *pvUser)
{
  char acBotID[32];
  (void)pvUser;
  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  (void)snprintf(acBotID, sizeof(acBotID), "%lld", (long long)i64BotID);
  return bf_task_pause("bot", acBotID, i64ProjID,
                       ((NULL != pcReason) && ('\0' != pcReason[0])) ? pcReason : "slash /pause",
                       DM_TRUE, NULL, NULL);
}

static void bf__chat_apply_skill_spec(dm_in const char *pcSpecJson, dm_io bf_slash_cmd_st *pstC)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcTrig = NULL;
  const char *pcSum = NULL;
  const char *pcDesc = NULL;
  const char *pcHint = NULL;

  if ((NULL == pcSpecJson) || ('\0' == pcSpecJson[0]))
  {
    return;
  }
  pstDoc = dm_json_read(pcSpecJson, strlen(pcSpecJson), 8192u, &iErr);
  if (NULL == pstDoc)
  {
    return;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcTrig = dm_json_str(pstR, "/trigger_name", "");
  pcSum = dm_json_str(pstR, "/summary", "");
  pcDesc = dm_json_str(pstR, "/description", "");
  pcHint = dm_json_str(pstR, "/arg_hint", "");
  if ('\0' != pcTrig[0])
  {
    bf_chat__copy_str(pstC->acName, sizeof(pstC->acName), pcTrig);
  }
  if ('\0' != pcSum[0])
  {
    bf_chat__copy_str(pstC->acDesc, sizeof(pstC->acDesc), pcSum);
  }
  else if ('\0' != pcDesc[0])
  {
    bf_chat__copy_str(pstC->acDesc, sizeof(pstC->acDesc), pcDesc);
  }
  if ('\0' != pcHint[0])
  {
    bf_chat__copy_str(pstC->acArgHint, sizeof(pstC->acArgHint), pcHint);
  }
  dm_json_doc_free(pstDoc);
}

static bool_t bf__chat_fill_slash_prompt(dm_in const bf_acct_asset_item_st *pstItem,
                                         dm_out bf_slash_cmd_st *pstOut)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcMode = "slash_template";
  const char *pcCat = "";
  const char *pcContent = "";

  if ((NULL == pstItem) || ('\0' == pstItem->acName[0]))
  {
    return DM_FALSE;
  }
  if ('\0' != pstItem->acSpecJson[0])
  {
    pstDoc = dm_json_read(pstItem->acSpecJson, strlen(pstItem->acSpecJson), 16384u, &iErr);
    if (NULL != pstDoc)
    {
      pstR = dm_json_doc_root(pstDoc);
      pcMode = dm_json_str(pstR, "/mode", "slash_template");
      pcCat = dm_json_str(pstR, "/category", "");
      pcContent = dm_json_str(pstR, "/content", "");
    }
  }
  if (0 != strcmp(pcMode, "slash_template"))
  {
    if (NULL != pstDoc)
    {
      dm_json_doc_free(pstDoc);
    }
    return DM_FALSE;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->eLayer = BF_SLASH_L3_SKILL;
  bf_chat__copy_str(pstOut->acName, sizeof(pstOut->acName), pstItem->acName);
  bf_chat__copy_str(pstOut->acSource, sizeof(pstOut->acSource), "prompt");
  if ('\0' != pcContent[0])
  {
    bf_chat__copy_str(pstOut->acDesc, sizeof(pstOut->acDesc), pcContent);
  }
  else if ('\0' != pcCat[0])
  {
    bf_chat__copy_str(pstOut->acDesc, sizeof(pstOut->acDesc), pcCat);
  }
  else
  {
    bf_chat__copy_str(pstOut->acDesc, sizeof(pstOut->acDesc), pstItem->acName);
  }
  if (NULL != pstDoc)
  {
    dm_json_doc_free(pstDoc);
  }
  return DM_TRUE;
}

static int bf__chat_hook_list_skills(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                     dm_out bf_slash_cmd_st *pastOut, dm_in uint32 u32Cap,
                                     dm_out uint32 *pu32Count, dm_io void *pvUser)
{
  bf_acct_asset_item_st astItems[64];
  uint32 u32Cnt = 0u;
  uint32 u32Out = 0u;
  uint32 u32I = 0u;

  (void)pvUser;
  if ((NULL == pastOut) || (NULL == pu32Count))
  {
    return DM_INVALID;
  }
  *pu32Count = 0u;
  if (0u == u32Cap)
  {
    return DM_OK;
  }

  if (i64BotID <= 0)
  {
    u32Cnt = catalog_skills_cache_list(astItems, (uint32)ARRAY_SIZE(astItems));
  }
  else
  {
    u32Cnt = catalog_assets_for_bot(i64ProjID, i64BotID, "skill", astItems,
                                    (uint32)ARRAY_SIZE(astItems));
  }
  for (u32I = 0u; (u32I < u32Cnt) && (u32Out < u32Cap); u32I++)
  {
    bf_slash_cmd_st *pstC = &pastOut[u32Out];
    if ('\0' == astItems[u32I].acName[0])
    {
      continue;
    }
    memset(pstC, 0, sizeof(*pstC));
    pstC->eLayer = BF_SLASH_L3_SKILL;
    bf_chat__copy_str(pstC->acName, sizeof(pstC->acName), astItems[u32I].acName);
    bf_chat__copy_str(pstC->acSource, sizeof(pstC->acSource),
                      ('\0' != astItems[u32I].acSource[0]) ? astItems[u32I].acSource : "skill");
    bf_chat__copy_str(pstC->acDesc, sizeof(pstC->acDesc), astItems[u32I].acName);
    bf__chat_apply_skill_spec(astItems[u32I].acSpecJson, pstC);
    u32Out++;
  }

  if (i64BotID > 0)
  {
    u32Cnt = catalog_assets_for_bot(i64ProjID, i64BotID, "prompt", astItems,
                                    (uint32)ARRAY_SIZE(astItems));
    for (u32I = 0u; (u32I < u32Cnt) && (u32Out < u32Cap); u32I++)
    {
      if (DM_TRUE == bf__chat_fill_slash_prompt(&astItems[u32I], &pastOut[u32Out]))
      {
        u32Out++;
      }
    }
  }
  *pu32Count = u32Out;
  return DM_OK;
}

void bf_chat_wire_default_hooks(dm_io bf_biz_chat_hooks_st *pstHooks)
{
  if (NULL == pstHooks)
  {
    return;
  }
  if (NULL == pstHooks->pfIsBotPaused)
  {
    pstHooks->pfIsBotPaused = bf__chat_hook_is_bot_paused;
  }
  if (NULL == pstHooks->pfIsManagerBot)
  {
    pstHooks->pfIsManagerBot = bf__chat_hook_is_mgr_bot;
  }
  if (NULL == pstHooks->pfListSkills)
  {
    pstHooks->pfListSkills = bf__chat_hook_list_skills;
  }
  if (NULL == pstHooks->pfOnPauseBot)
  {
    pstHooks->pfOnPauseBot = bf__chat_hook_pause_bot;
  }
  if (NULL == pstHooks->pfIsDeviceOnline)
  {
    pstHooks->pfIsDeviceOnline = bf_chat__hook_is_device_online;
  }
}

/* ======================== BF-531: B2 6 项项目级实体 proj_uid 解析 ======================== */

static bool_t chat_sync__resolve_proj_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                             dm_in const char *pcJsonOpt, dm_in const char *pcSql,
                                             dm_out char *pcProjUidOut, dm_in size_t uCap)
{
  dm_stmt_st *pstS = NULL;
  bool_t bFound = DM_FALSE;

  if ((NULL == pcProjUidOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcProjUidOut[0] = '\0';
  if ((NULL != pcJsonOpt) && ('\0' != pcJsonOpt[0]))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(pcJsonOpt, strlen(pcJsonOpt), 131072u, &iErr);
    if (NULL != pstDoc)
    {
      const char *pcP = dm_json_str(dm_json_doc_root(pstDoc), "/proj_uid", "");
      if ('\0' != pcP[0])
      {
        bf_chat__copy_str(pcProjUidOut, uCap, pcP);
        bFound = DM_TRUE;
      }
      dm_json_doc_free(pstDoc);
    }
  }
  if ((DM_FALSE == bFound) && (NULL != pstDb) && (NULL != pcUid) && ('\0' != pcUid[0]) &&
      (DM_OK == dm_db_prep(pstDb, pcSql, &pstS)))
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcP = dm_db_col_text(pstS, 0);
      if ((NULL != pcP) && ('\0' != pcP[0]))
      {
        bf_chat__copy_str(pcProjUidOut, uCap, pcP);
        bFound = DM_TRUE;
      }
    }
    dm_db_finalize(pstS);
  }
  return bFound;
}

bool_t bf_chat__sync_resolve_role_proj(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                       dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                       dm_in size_t uCap, dm_io void *pvCtx)
{
  (void)pvCtx;
  return chat_sync__resolve_proj_uid_db(
      pstDb, pcUid, pcJsonOpt,
      "SELECT p.proj_uid FROM chat_role r JOIN chat_proj p ON p.id=r.proj_id WHERE r.role_uid=?1;",
      pcOut, uCap);
}

bool_t bf_chat__sync_resolve_group_proj(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                        dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                        dm_in size_t uCap, dm_io void *pvCtx)
{
  (void)pvCtx;
  return chat_sync__resolve_proj_uid_db(pstDb, pcUid, pcJsonOpt,
                                        "SELECT p.proj_uid FROM chat_group g JOIN chat_proj p "
                                        "ON p.id=g.proj_id WHERE g.group_uid=?1;",
                                        pcOut, uCap);
}

bool_t bf_chat__sync_resolve_bot_proj(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                      dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                      dm_in size_t uCap, dm_io void *pvCtx)
{
  (void)pvCtx;
  return chat_sync__resolve_proj_uid_db(
      pstDb, pcUid, pcJsonOpt,
      "SELECT p.proj_uid FROM chat_bot b JOIN chat_proj p ON p.id=b.proj_id WHERE b.bot_uid=?1;",
      pcOut, uCap);
}

bool_t bf_chat__sync_resolve_conv_proj(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                       dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                       dm_in size_t uCap, dm_io void *pvCtx)
{
  (void)pvCtx;
  return chat_sync__resolve_proj_uid_db(
      pstDb, pcUid, pcJsonOpt,
      "SELECT p.proj_uid FROM chat_conv c JOIN chat_proj p ON p.id=c.proj_id WHERE c.conv_uid=?1;",
      pcOut, uCap);
}

bool_t bf_chat__sync_resolve_msg_proj(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                      dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                      dm_in size_t uCap, dm_io void *pvCtx)
{
  (void)pvCtx;
  return chat_sync__resolve_proj_uid_db(pstDb, pcUid, pcJsonOpt,
                                        "SELECT p.proj_uid FROM chat_msg m JOIN chat_conv c "
                                        "ON c.id=m.conv_id JOIN chat_proj p ON p.id=c.proj_id "
                                        "WHERE m.msg_uid=?1;",
                                        pcOut, uCap);
}

bool_t bf_chat__sync_resolve_mem_bot_proj_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                             dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                             dm_in size_t uCap, dm_io void *pvCtx)
{
  (void)pvCtx;
  if ((NULL != pcUid) && (0 == strncmp(pcUid, "bot:", 4u)) && (NULL != pstDb))
  {
    int64 i64BotID = strtoll(pcUid + 4u, NULL, 10);
    if ((i64BotID > 0) && (NULL != pcOut) && (uCap > 0u))
    {
      dm_stmt_st *pstS = NULL;
      pcOut[0] = '\0';
      if (DM_OK == dm_db_prep(pstDb,
                              "SELECT p.proj_uid FROM chat_bot b JOIN chat_proj p "
                              "ON p.id=b.proj_id WHERE b.id=?1;",
                              &pstS))
      {
        (void)dm_db_bind_int64(pstS, 1, i64BotID);
        if (DM_DB_ROW == dm_db_step(pstS))
        {
          bf_chat__copy_str(pcOut, uCap, dm_db_col_text(pstS, 0));
        }
        dm_db_finalize(pstS);
      }
      if ('\0' != pcOut[0])
      {
        return DM_TRUE;
      }
    }
  }
  return chat_sync__resolve_proj_uid_db(
      pstDb, pcUid, pcJsonOpt,
      "SELECT p.proj_uid FROM chat_bot b JOIN chat_proj p ON p.id=b.proj_id WHERE b.bot_uid=?1;",
      pcOut, uCap);
}

int bf_chat_conv_check_member_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                 dm_out int64 *pi64ProjIDOut, dm_out bool_t *pbIsMemberOut)
{
  bool_t bDissolved = DM_FALSE;
  int64 i64ProjID = 0;
  char acKind[32];
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (NULL != pi64ProjIDOut)
    *pi64ProjIDOut = 0;
  if (NULL != pbIsMemberOut)
    *pbIsMemberOut = DM_FALSE;
  if ((NULL == pstDb) || (i64ConvID <= 0) || (i64BotID <= 0))
    return DM_INVALID;

  memset(acKind, 0, sizeof(acKind));
  iRc = bf_chat__db_is_conv_dissolved(pstDb, i64ConvID, &bDissolved, &i64ProjID, acKind,
                                      sizeof(acKind));
  if (DM_OK != iRc)
    return iRc;
  if (DM_TRUE == bDissolved)
    return BF_CHAT_E_DISSOLVED;
  if (NULL != pi64ProjIDOut)
    *pi64ProjIDOut = i64ProjID;

  iRc = dm_db_prep(pstDb, "SELECT 1 FROM chat_conv_member WHERE conv_id=?1 AND bot_id=?2 LIMIT 1;",
                   &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
  (void)dm_db_bind_int64(pstStmt, 2, i64BotID);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    if (NULL != pbIsMemberOut)
      *pbIsMemberOut = DM_TRUE;
    return DM_OK;
  }
  return (DM_DB_DONE == iRc) ? DM_OK : iRc;
}

int bf_chat_list_scope_bots_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID, dm_in int64 i64ConvID,
                               dm_out int64 *pi64BotIDsOut,
                               dm_out char (*paacBotUidsOut)[BF_CHAT_UID_CAP], dm_in uint32 u32Cap,
                               dm_out uint32 *pu32CountOut)
{
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  if (NULL != pu32CountOut)
    *pu32CountOut = 0u;
  if ((NULL == pstDb) || (NULL == pu32CountOut) || (0u == u32Cap) ||
      ((i64ProjID <= 0) && (i64ConvID <= 0)))
    return DM_INVALID;

  if (i64ConvID > 0)
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT b.id, b.bot_uid FROM chat_conv_member m "
                     "JOIN chat_bot b ON b.id=m.bot_id "
                     "WHERE m.conv_id=?1 AND (?2<=0 OR b.proj_id=?2) "
                     "ORDER BY b.id ASC LIMIT ?3;",
                     &pstStmt);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
    (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 3, (int64)u32Cap);
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "SELECT id, bot_uid FROM chat_bot WHERE proj_id=?1 "
                     "ORDER BY id ASC LIMIT ?2;",
                     &pstStmt);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_int64(pstStmt, 1, i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 2, (int64)u32Cap);
  }
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32Cnt < u32Cap))
  {
    if (NULL != pi64BotIDsOut)
      pi64BotIDsOut[u32Cnt] = dm_db_col_int64(pstStmt, 0);
    if (NULL != paacBotUidsOut)
      bf_chat__copy_str(paacBotUidsOut[u32Cnt], BF_CHAT_UID_CAP, dm_db_col_text(pstStmt, 1));
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  *pu32CountOut = u32Cnt;
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

int bf_chat_list_active_local_sessions_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                          dm_in const char *pcLocalDeviceID,
                                          dm_out bf_chat_active_sess_item_st *pastOut,
                                          dm_in uint32 u32Cap, dm_out uint32 *pu32CountOut)
{
  dm_stmt_st *pstStmt = NULL;
  const char *pcDev = NULL;
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  if (NULL != pu32CountOut)
    *pu32CountOut = 0u;
  if ((NULL == pstDb) || (i64BotID <= 0) || (NULL == pastOut) || (0u == u32Cap) ||
      (NULL == pu32CountOut))
    return DM_INVALID;

  pcDev = bf_chat__norm_sess_device_id(pcLocalDeviceID);
  iRc = dm_db_prep(pstDb,
                   "SELECT s.vendor, s.native_sess_id, LENGTH(CAST(s.native_sess_id AS BLOB)) "
                   "FROM chat_session_ref s "
                   "JOIN chat_bot b ON b.id = s.bot_id "
                   "LEFT JOIN chat_bot_device_binding d "
                   "  ON d.bot_id = s.bot_id AND d.device_id = s.device_id AND d.enabled = 1 "
                   "WHERE s.bot_id = ?1 "
                   "  AND s.native_sess_id != '' "
                   "  AND NOT (b.ephemeral = 1 AND b.retired_ms > 0) "
                   "  AND (s.device_id = ?2 "
                   "       OR ((?2 = 'local' OR ?2 = 'dev_local') "
                   "           AND s.device_id IN ('local', 'dev_local'))) "
                   "  AND (d.vendor IS NULL OR d.vendor = '' OR s.vendor = d.vendor) "
                   "ORDER BY s.updated_ms DESC, s.id DESC "
                   "LIMIT ?3;",
                   &pstStmt);
  if (DM_OK != iRc)
    return iRc;

  (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
  (void)dm_db_bind_text(pstStmt, 2, pcDev, -1);
  (void)dm_db_bind_int64(pstStmt, 3, (int64)u32Cap);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32Cnt < u32Cap))
  {
    const char *pcVendor = dm_db_col_text(pstStmt, 0);
    const char *pcSess = dm_db_col_text(pstStmt, 1);
    int64 i64RawBytes = dm_db_col_int64(pstStmt, 2);
    size_t uSessLen = (NULL != pcSess) ? strlen(pcSess) : 0u;

    memset(&pastOut[u32Cnt], 0, sizeof(pastOut[u32Cnt]));
    bf_chat__copy_str(pastOut[u32Cnt].acVendor, sizeof(pastOut[u32Cnt].acVendor), pcVendor);
    if ((i64RawBytes > (int64)BF_CHAT_NATIVE_SESS_ID_MAX) ||
        (uSessLen > (size_t)BF_CHAT_NATIVE_SESS_ID_MAX))
    {
      /* 拷贝前先校验原始字节长度，显式标出 >127B 超长会话 ID，杜绝 bf_chat__copy_str 静默截断 */
      pastOut[u32Cnt].bSessIdOverlong = DM_TRUE;
      pastOut[u32Cnt].acNativeSessID[0] = '\0';
    }
    else if ((i64RawBytes <= 0) || (uSessLen != (size_t)i64RawBytes))
    {
      pastOut[u32Cnt].acNativeSessID[0] = '\0';
    }
    else
    {
      memcpy(pastOut[u32Cnt].acNativeSessID, pcSess, uSessLen + 1u);
    }
    u32Cnt++;
  }
  dm_db_finalize(pstStmt);
  *pu32CountOut = u32Cnt;
  return ((DM_DB_ROW == iRc) || (DM_DB_DONE == iRc)) ? DM_OK : iRc;
}

static bool_t bf__chat_is_lower_sha64(dm_in const char *pcHex)
{
  size_t uI = 0u;
  if (NULL == pcHex)
    return DM_FALSE;
  for (uI = 0u; uI < 64u; uI++)
  {
    char cCh = pcHex[uI];
    if (!(((cCh >= '0') && (cCh <= '9')) || ((cCh >= 'a') && (cCh <= 'f'))))
      return DM_FALSE;
  }
  return ('\0' == pcHex[64]) ? DM_TRUE : DM_FALSE;
}

int bf_chat__index_attach_json_checked_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                          dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                          dm_in const char *pcAttachmentsJson)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  uint32 u32I = 0u;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  if ((NULL == pcAttachmentsJson) || ('\0' == pcAttachmentsJson[0]) ||
      (0 == strcmp(pcAttachmentsJson, "[]")))
    return DM_OK;
  if ((NULL == pstDb) || (i64ProjID <= 0))
    return DM_INVALID;

  pstDoc = dm_json_read(pcAttachmentsJson, strlen(pcAttachmentsJson), 65536u, NULL);
  if (NULL == pstDoc)
    return DM_INVALID;
  pstR = dm_json_doc_root(pstDoc);

  for (u32I = 0u; u32I < 16u; u32I++)
  {
    char acPtr[64];
    const char *pcSha = NULL;
    const char *pcPath = NULL;
    const char *pcMime = NULL;
    const char *pcOrig = NULL;
    int64 i64Sz = 0;
    bf_blob_index_rec_st stRec;

    (void)snprintf(acPtr, sizeof(acPtr), "/%u/sha256", (unsigned)u32I);
    pcSha = dm_json_str(pstR, acPtr, NULL);
    (void)snprintf(acPtr, sizeof(acPtr), "/%u/path", (unsigned)u32I);
    pcPath = dm_json_str(pstR, acPtr, NULL);
    if ((NULL == pcSha) && (NULL == pcPath))
      break;
    (void)snprintf(acPtr, sizeof(acPtr), "/%u/size_bytes", (unsigned)u32I);
    i64Sz = dm_json_int(pstR, acPtr, 0);
    if ((DM_FALSE == bf__chat_is_lower_sha64(pcSha)) || (NULL == pcPath) || ('\0' == pcPath[0]) ||
        (i64Sz <= 0))
    {
      dm_json_doc_free(pstDoc);
      return DM_INVALID;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/%u/mime_type", (unsigned)u32I);
    pcMime = dm_json_str(pstR, acPtr, "application/octet-stream");
    (void)snprintf(acPtr, sizeof(acPtr), "/%u/origin_device_id", (unsigned)u32I);
    pcOrig = dm_json_str(pstR, acPtr, "local");

    memset(&stRec, 0, sizeof(stRec));
    stRec.pcSha256Hex = pcSha;
    stRec.pcOriginDeviceID = (('\0' != pcOrig[0]) ? pcOrig : "local");
    stRec.i64SizeBytes = i64Sz;
    stRec.pcMimeType = (('\0' != pcMime[0]) ? pcMime : "application/octet-stream");
    stRec.pcLocalCachedPath = pcPath;
    stRec.i64LastAccessMs = i64Now;

    iRc = blob_index_upsert(pstDb, &stRec);
    if (DM_OK != iRc)
    {
      dm_json_doc_free(pstDoc);
      return iRc;
    }
    iRc = bf_biz_tool_attach_upsert_meta_db(pstDb, i64ProjID, i64BotID, i64ConvID, pcPath, pcSha,
                                            stRec.pcMimeType, i64Sz, "managed", NULL);
    if (DM_OK != iRc)
    {
      dm_json_doc_free(pstDoc);
      return iRc;
    }
  }
  dm_json_doc_free(pstDoc);
  return DM_OK;
}

/* ======================== BF-869: 5938 chat.bot_timeline.list ======================== */

#define BF_CHAT_TL_CONV_META_MAX 64u

typedef struct bf_tl_conv_meta
{
  int64 i64ConvID;
  char acTitle[BF_CHAT_NAME_CAP];
  char acKind[BF_CHAT_SHORT_CAP];
  bool_t bIsGroup;
  bool_t bCrossProject;
  char acPeerProjName[64];
} bf_tl_conv_meta_st;

typedef struct bf_tl_list_job
{
  bf_chat_bot_timeline_in_st stIn;
  bool_t bBotExecOffline;
  bf_jbuf_st stOutJson;
  bf_chat_raw_json_cb pfDone;
  void *pvUser;
} bf_tl_list_job_st;

static bool_t bf_tl__kind_matches_mask(dm_in const char *pcKind, dm_in uint32 u32Mask)
{
  if (0u == u32Mask)
    return DM_TRUE;
  if ((NULL != pcKind) && (0 == strcmp(pcKind, "dm_human")))
    return (0u != (u32Mask & BF_CHAT_TL_KIND_DM_HUMAN)) ? DM_TRUE : DM_FALSE;
  if ((NULL != pcKind) && (0 == strcmp(pcKind, "dm_bot")))
    return (0u != (u32Mask & BF_CHAT_TL_KIND_DM_BOT)) ? DM_TRUE : DM_FALSE;
  return (0u != (u32Mask & BF_CHAT_TL_KIND_GROUP)) ? DM_TRUE : DM_FALSE;
}

static void bf_tl__collect_conv_meta_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                        dm_in int64 i64AnchorProjID, dm_in int64 i64ConvID,
                                        dm_in int64 i64ConvProjID, dm_in const char *pcKind,
                                        dm_in const char *pcTitle,
                                        dm_io bf_tl_conv_meta_st *pastMeta, dm_io uint32 *pu32Cnt)
{
  uint32 u32I = 0u;
  bf_tl_conv_meta_st *pstM = NULL;
  dm_stmt_st *pstS = NULL;

  for (u32I = 0u; u32I < *pu32Cnt; u32I++)
  {
    if (pastMeta[u32I].i64ConvID == i64ConvID)
      return;
  }
  if (*pu32Cnt >= BF_CHAT_TL_CONV_META_MAX)
    return;
  pstM = &pastMeta[(*pu32Cnt)++];
  memset(pstM, 0, sizeof(*pstM));
  pstM->i64ConvID = i64ConvID;
  bf_chat__copy_str(pstM->acTitle, sizeof(pstM->acTitle), (NULL != pcTitle) ? pcTitle : "");
  bf_chat__copy_str(pstM->acKind, sizeof(pstM->acKind), (NULL != pcKind) ? pcKind : "");
  pstM->bIsGroup =
      ((0 != strcmp(pstM->acKind, "dm_human")) && (0 != strcmp(pstM->acKind, "dm_bot"))) ? DM_TRUE
                                                                                         : DM_FALSE;
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT b.proj_id, COALESCE(p.name,'') FROM chat_conv_member cm "
                          "JOIN chat_bot b ON b.id=cm.bot_id "
                          "LEFT JOIN chat_proj p ON p.id=b.proj_id "
                          "WHERE cm.conv_id=?1 AND cm.bot_id!=?2;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ConvID);
    (void)dm_db_bind_int64(pstS, 2, i64BotID);
    while (DM_DB_ROW == dm_db_step(pstS))
    {
      int64 i64PeerProj = dm_db_col_int64(pstS, 0);
      if ((i64PeerProj > 0) && (i64PeerProj != i64AnchorProjID))
      {
        pstM->bCrossProject = DM_TRUE;
        bf_chat__copy_str(pstM->acPeerProjName, sizeof(pstM->acPeerProjName),
                          dm_db_col_text(pstS, 1));
        break;
      }
    }
    dm_db_finalize(pstS);
  }
  if ((DM_FALSE == pstM->bCrossProject) && (i64ConvProjID > 0) &&
      (i64ConvProjID != i64AnchorProjID))
  {
    pstM->bCrossProject = DM_TRUE;
    if (DM_OK == dm_db_prep(pstDb, "SELECT COALESCE(name,'') FROM chat_proj WHERE id=?1;", &pstS))
    {
      (void)dm_db_bind_int64(pstS, 1, i64ConvProjID);
      if (DM_DB_ROW == dm_db_step(pstS))
        bf_chat__copy_str(pstM->acPeerProjName, sizeof(pstM->acPeerProjName),
                          dm_db_col_text(pstS, 0));
      dm_db_finalize(pstS);
    }
  }
}

static void bf_q__kv_s(dm_io bf_jbuf_st *pstB, dm_in const char *pcK, dm_in const char *pcV)
{
  (void)bf_jbuf_append_s(pstB, pcK);
  (void)bf_jbuf_append_json_str(pstB, (NULL != pcV) ? pcV : "");
}

static void bf_q__kv_i(dm_io bf_jbuf_st *pstB, dm_in const char *pcK, dm_in int64 i64V)
{
  (void)bf_jbuf_append_s(pstB, pcK);
  (void)bf_jbuf_append_i64(pstB, i64V);
}

static void bf_tl__append_item_from_stmt(dm_in dm_stmt_st *pstS, dm_in bool_t bExecOffline,
                                         dm_in bool_t bComma, dm_io bf_jbuf_st *pstB)
{
  int64 i64MsgID = dm_db_col_int64(pstS, 0);
  int64 i64ConvID = dm_db_col_int64(pstS, 2);
  const char *pcST = dm_db_col_text(pstS, 7);
  const char *pcMK = dm_db_col_text(pstS, 9);
  const char *pcBody = dm_db_col_text(pstS, 10);
  const char *pcCard = dm_db_col_text(pstS, 11);
  const char *pcAtt = dm_db_col_text(pstS, 12);
  bf_queue_state_en eQS = bf_chat__qstate_parse(dm_db_col_text(pstS, 14));
  bf_chat_notice_class_st stNotice;
  bool_t bCanW = DM_FALSE;
  bool_t bCanP = DM_FALSE;
  const char *pcEff = bf_chat_project_effective_qstate(
      eQS, i64ConvID, i64MsgID, dm_db_col_text(pstS, 15), bExecOffline, &bCanW, &bCanP);

  (void)bf_chat_classify_notice_kind(pcST, pcMK, pcBody, pcCard, &stNotice);
  if (DM_TRUE == bComma)
    (void)bf_jbuf_append_c(pstB, ',');
  bf_q__kv_i(pstB, "{\"msg_id\":", i64MsgID);
  bf_q__kv_s(pstB, ",\"msg_uid\":", dm_db_col_text(pstS, 1));
  bf_q__kv_i(pstB, ",\"conv_id\":", i64ConvID);
  bf_q__kv_s(pstB, ",\"conv_uid\":", dm_db_col_text(pstS, 3));
  bf_q__kv_s(pstB, ",\"conv_kind\":", dm_db_col_text(pstS, 4));
  bf_q__kv_s(pstB, ",\"conv_title\":", dm_db_col_text(pstS, 5));
  bf_q__kv_i(pstB, ",\"conv_seq\":", dm_db_col_int64(pstS, 6));
  bf_q__kv_s(pstB, ",\"sender_type\":", pcST);
  bf_q__kv_i(pstB, ",\"sender_bot_id\":", dm_db_col_int64(pstS, 8));
  bf_q__kv_s(pstB, ",\"msg_kind\":", pcMK);
  bf_chat_timeline_append_notice_fields(pstB, &stNotice);
  bf_q__kv_s(pstB, ",\"body_text\":", pcBody);
  (void)bf_jbuf_append_s(pstB, ",\"blocks\":");
  (void)bf_chat_timeline_append_blocks_json(pstB, dm_db_col_text(pstS, 13));
  (void)bf_jbuf_append_s(pstB, ",\"attachments\":");
  (void)bf_jbuf_append_s(pstB, ((NULL != pcAtt) && ('[' == pcAtt[0])) ? pcAtt : "[]");
  bf_q__kv_s(pstB, ",\"queue_state\":", pcEff);
  bf_q__kv_s(pstB, ",\"effective_queue_state\":", pcEff);
  (void)bf_jbuf_append_s(pstB, bCanW ? ",\"can_withdraw\":true" : ",\"can_withdraw\":false");
  (void)bf_jbuf_append_s(pstB, bCanP ? ",\"can_promote\":true" : ",\"can_promote\":false");
  bf_q__kv_i(pstB, ",\"fed_turn_id\":", dm_db_col_int64(pstS, 16));
  bf_q__kv_i(pstB, ",\"created_ms\":", dm_db_col_int64(pstS, 17));
  bf_q__kv_i(pstB, ",\"finished_at_ms\":", dm_db_col_int64(pstS, 18));
  (void)bf_jbuf_append_c(pstB, '}');
}

static void bf_tl__append_conv_meta_obj(dm_in const bf_tl_conv_meta_st *pastMeta,
                                        dm_in uint32 u32Cnt, dm_io bf_jbuf_st *pstB)
{
  uint32 u32I = 0u;
  (void)bf_jbuf_append_s(pstB, ",\"conv_meta\":{");
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    char acKey[40];
    if (u32I > 0u)
      (void)bf_jbuf_append_c(pstB, ',');
    (void)snprintf(acKey, sizeof(acKey), "\"%lld\":{", (long long)pastMeta[u32I].i64ConvID);
    (void)bf_jbuf_append_s(pstB, acKey);
    bf_q__kv_s(pstB, "\"title\":", pastMeta[u32I].acTitle);
    bf_q__kv_s(pstB, ",\"kind\":", pastMeta[u32I].acKind);
    (void)bf_jbuf_append_s(pstB,
                           pastMeta[u32I].bIsGroup ? ",\"is_group\":true" : ",\"is_group\":false");
    (void)bf_jbuf_append_s(pstB, pastMeta[u32I].bCrossProject ? ",\"cross_project\":true"
                                                              : ",\"cross_project\":false");
    bf_q__kv_s(pstB, ",\"peer_proj_name\":", pastMeta[u32I].acPeerProjName);
    (void)bf_jbuf_append_c(pstB, '}');
  }
  (void)bf_jbuf_append_c(pstB, '}');
}

static int bf_tl__bot_timeline_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_tl_list_job_st *pstJ = (bf_tl_list_job_st *)pvUser;
  bf_tl_conv_meta_st *pastMeta = NULL;
  uint32 u32MetaCnt = 0u;
  uint32 u32Emitted = 0u;
  bool_t bHasMore = DM_FALSE;
  int64 i64LastTs = 0;
  int64 i64LastID = 0;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  pastMeta = (bf_tl_conv_meta_st *)dm_calloc_tag(BF_CHAT_TL_CONV_META_MAX, sizeof(*pastMeta),
                                                 DM_MEM_TAG_SCENARIO);
  if (NULL == pastMeta)
    return DM_ALLOC;
  iRc = bf_jbuf_init(&pstJ->stOutJson, 1024u, DM_MEM_TAG_SCENARIO);
  if (DM_OK != iRc)
  {
    dm_free_tag(pastMeta);
    return iRc;
  }
  (void)bf_jbuf_append_s(&pstJ->stOutJson, "{\"bot_id\":");
  (void)bf_jbuf_append_i64(&pstJ->stOutJson, pstJ->stIn.i64BotID);
  (void)bf_jbuf_append_s(&pstJ->stOutJson, ",\"proj_id\":");
  (void)bf_jbuf_append_i64(&pstJ->stOutJson, pstJ->stIn.i64ProjID);
  (void)bf_jbuf_append_s(&pstJ->stOutJson, ",\"items\":[");

  iRc = dm_db_prep(pstDb,
                   "SELECT m.id, m.msg_uid, m.conv_id, c.conv_uid, c.kind, c.title, m.conv_seq,"
                   "       m.sender_type, m.sender_bot_id, m.msg_kind, m.body_text, m.card_json,"
                   "       m.attachments_json, m.blocks_json, m.queue_state, m.status,"
                   "       m.fed_turn_id, m.created_ms, m.finished_at_ms, c.proj_id "
                   "FROM chat_msg m "
                   "JOIN chat_conv c ON c.id = m.conv_id "
                   "LEFT JOIN chat_conv_member cm ON cm.conv_id = m.conv_id AND cm.bot_id = ?1 "
                   "WHERE m.queue_state != 'WITHDRAWN' "
                   "  AND (cm.bot_id IS NOT NULL OR (m.sender_bot_id = ?1 AND c.proj_id = ?2)) "
                   "  AND (?3 <= 0 OR m.created_ms < ?3 OR (m.created_ms = ?3 AND m.id < ?4)) "
                   "ORDER BY m.created_ms DESC, m.id DESC;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->stIn.i64BotID);
    (void)dm_db_bind_int64(pstS, 2, pstJ->stIn.i64ProjID);
    (void)dm_db_bind_int64(pstS, 3, pstJ->stIn.i64BeforeTsMs);
    (void)dm_db_bind_int64(pstS, 4, pstJ->stIn.i64BeforeMsgID);
    while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
    {
      const char *pcKind = dm_db_col_text(pstS, 4);
      if (DM_FALSE == bf_tl__kind_matches_mask(pcKind, pstJ->stIn.u32KindMask))
        continue;
      if (u32Emitted >= pstJ->stIn.u32Limit)
      {
        bHasMore = DM_TRUE;
        break;
      }
      bf_tl__append_item_from_stmt(pstS, pstJ->bBotExecOffline, (u32Emitted > 0u),
                                   &pstJ->stOutJson);
      bf_tl__collect_conv_meta_db(pstDb, pstJ->stIn.i64BotID, pstJ->stIn.i64ProjID,
                                  dm_db_col_int64(pstS, 2), dm_db_col_int64(pstS, 19), pcKind,
                                  dm_db_col_text(pstS, 5), pastMeta, &u32MetaCnt);
      i64LastID = dm_db_col_int64(pstS, 0);
      i64LastTs = dm_db_col_int64(pstS, 17);
      u32Emitted++;
    }
    dm_db_finalize(pstS);
    if ((DM_DB_ROW == iRc) || (DM_DB_DONE == iRc))
      iRc = DM_OK;
  }
  (void)bf_jbuf_append_c(&pstJ->stOutJson, ']');
  bf_tl__append_conv_meta_obj(pastMeta, u32MetaCnt, &pstJ->stOutJson);
  (void)bf_jbuf_append_s(&pstJ->stOutJson, bHasMore ? ",\"has_more\":true,\"next_cursor\":{"
                                                    : ",\"has_more\":false,\"next_cursor\":null}");
  if (DM_TRUE == bHasMore)
  {
    bf_q__kv_i(&pstJ->stOutJson, "\"before_ts_ms\":", i64LastTs);
    bf_q__kv_i(&pstJ->stOutJson, ",\"before_msg_id\":", i64LastID);
    (void)bf_jbuf_append_s(&pstJ->stOutJson, "}}");
  }
  dm_free_tag(pastMeta);
  return (DM_OK != iRc) ? iRc : ((DM_TRUE == pstJ->stOutJson.bOom) ? DM_ALLOC : DM_OK);
}

static void bf_tl__bot_timeline_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_tl_list_job_st *pstJ = (bf_tl_list_job_st *)pvUser;
  if (NULL == pstJ)
    return;
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, pstJ->stOutJson.pcBuf, pstJ->stOutJson.uLen, pstJ->pvUser);
  bf_jbuf_fini(&pstJ->stOutJson);
  dm_free_tag(pstJ);
}

int bf_chat_bot_timeline_list_json(dm_in const bf_chat_bot_timeline_in_st *pstIn,
                                   dm_in bf_chat_raw_json_cb pfDone, dm_io void *pvUser)
{
  bf_tl_list_job_st *pstJ = NULL;
  uint32 u32Lim = 50u;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64BotID <= 0) || (pstIn->i64ProjID <= 0))
    return DM_INVALID;
  if (pstIn->u32Limit > 0u)
    u32Lim = (pstIn->u32Limit > 100u) ? 100u : pstIn->u32Limit;
  pstJ = (bf_tl_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->stIn = *pstIn;
  pstJ->stIn.u32Limit = u32Lim;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  {
    char acExecDev[BF_CHAT_DEV_CAP];
    acExecDev[0] = '\0';
    if (DM_OK ==
        bf_chat_bot_get_exec_info(pstIn->i64BotID, acExecDev, sizeof(acExecDev), NULL, NULL, 0u))
      pstJ->bBotExecOffline = !bf_chat__is_device_online(acExecDev);
  }
  iRc = dm_db_submit(bf_tl__bot_timeline_db_job, bf_tl__bot_timeline_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

/* ======================== BF-869: Notice & Batch-Rollup Classifier ======================== */

static bool_t bf_q__any_ci(dm_in const char *pcHay, dm_in const char *const *papcK,
                           dm_in size_t uCnt)
{
  size_t uI = 0u;
  for (uI = 0u; uI < uCnt; uI++)
  {
    if (DM_TRUE == bf_contains_ci(pcHay, papcK[uI]))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf_q__copy_slice(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc,
                             dm_in size_t uLen)
{
  if (uLen >= uCap)
    uLen = dm_utf8_safe_len(pcSrc, uLen, uCap - 1u);
  memcpy(pcDst, pcSrc, uLen);
  pcDst[uLen] = '\0';
}

static void bf_q__parse_batch_item(dm_in const char *pcRest, dm_in const char *pcNext,
                                   dm_io bf_chat_batch_review_item_st *pstIt)
{
  const char *pcOpen = NULL;
  const char *pcClose = NULL;
  const char *pcDet = NULL;
  size_t uL = 0u;

  while (' ' == *pcRest)
    pcRest++;
  pcOpen = strchr(pcRest, '(');
  pcClose = (NULL != pcOpen) ? strchr(pcOpen + 1, ')') : NULL;
  if ((NULL == pcOpen) || (NULL == pcClose) || (pcClose >= pcNext))
    return;
  uL = (size_t)(pcOpen - pcRest);
  while ((uL > 0u) && (' ' == pcRest[uL - 1u]))
    uL--;
  bf_q__copy_slice(pstIt->acTitle, sizeof(pstIt->acTitle), pcRest, uL);
  bf_q__copy_slice(pstIt->acStatus, sizeof(pstIt->acStatus), pcOpen + 1,
                   (size_t)(pcClose - pcOpen - 1));
  pcDet = pcClose + 1;
  while ((pcDet < pcNext) &&
         ((' ' == *pcDet) || (':' == *pcDet) || (0 == strncmp(pcDet, "\xEF\xBC\x9A", 3u))))
    pcDet += (0 == strncmp(pcDet, "\xEF\xBC\x9A", 3u)) ? 3u : 1u;
  if (pcDet < pcNext)
  {
    uL = (size_t)(pcNext - pcDet);
    while ((uL > 0u) && (('\r' == pcDet[uL - 1u]) || (' ' == pcDet[uL - 1u])))
      uL--;
    bf_q__copy_slice(pstIt->acDetail, sizeof(pstIt->acDetail), pcDet, uL);
  }
}

static void bf_q__parse_batch_review(dm_in const char *pcBody,
                                     dm_out bf_chat_batch_review_meta_st *pstB)
{
  const char *pcNl = NULL;
  long long llBid = 0;
  unsigned uDone = 0u;
  unsigned uTot = 0u;
  int iN = 0;

  if ((NULL == pcBody) ||
      (3 != sscanf(pcBody,
                   "[\xE6\x89\xB9\xE6\xAC\xA1\xE6\x8F\x90\xE5\xAE\xA1\xE6\xB1\x87\xE6\x80\xBB "
                   "#%lld] \xE8\xBF\x9B\xE5\xBA\xA6 %u/%u%n",
                   &llBid, &uDone, &uTot, &iN)))
    return;
  pstB->bPresent = DM_TRUE;
  pstB->i64BatchID = (int64)llBid;
  pstB->u32DoneCount = (uint32)uDone;
  pstB->u32TotalCount = (uint32)uTot;
  pcNl = strchr(pcBody, '\n');
  if (iN > 0)
  {
    const char *pcNote = pcBody + iN;
    size_t uL = 0u;
    while ((' ' == *pcNote) || ('(' == *pcNote) || (0 == strncmp(pcNote, "\xEF\xBC\x88", 3u)))
      pcNote += (0 == strncmp(pcNote, "\xEF\xBC\x88", 3u)) ? 3u : 1u;
    uL = ((NULL != pcNl) && (pcNote <= pcNl)) ? (size_t)(pcNl - pcNote)
                                              : ((NULL == pcNl) ? strlen(pcNote) : 0u);
    while ((uL > 0u) &&
           (('\r' == pcNote[uL - 1u]) || (')' == pcNote[uL - 1u]) || (' ' == pcNote[uL - 1u])))
      uL--;
    if ((uL >= 3u) && (0 == memcmp(pcNote + uL - 3u, "\xEF\xBC\x89", 3u)))
      uL -= 3u;
    bf_q__copy_slice(pstB->acStatusNote, sizeof(pstB->acStatusNote), pcNote, uL);
  }
  while ((NULL != pcNl) && ('\0' != pcNl[1]))
  {
    const char *pcLine = pcNl + 1;
    const char *pcTrunc = strstr(pcLine, "(\xE5\xB7\xB2\xE6\x88\xAA\xE6\x96\xAD)");
    long long llTid = 0;
    long long llBot = 0;
    int iP = 0;
    pcNl = strchr(pcLine, '\n');
    if ((NULL != pcTrunc) && ((NULL == pcNl) || (pcTrunc < pcNl)))
      pstB->bTruncated = DM_TRUE;
    else if ((pstB->u32ItemCount < BF_CHAT_BATCH_REVIEW_ITEMS_MAX) &&
             (2 == sscanf(pcLine, "- #%lld [bot=%lld]%n", &llTid, &llBot, &iP)))
    {
      bf_chat_batch_review_item_st *pstIt = &pstB->astItems[pstB->u32ItemCount++];
      pstIt->i64TaskID = (int64)llTid;
      pstIt->i64BotID = (int64)llBot;
      bf_q__parse_batch_item(pcLine + iP, (NULL != pcNl) ? pcNl : (pcLine + strlen(pcLine)), pstIt);
    }
  }
}

static void bf_q__build_collapsed_summary(dm_in const char *pcBody,
                                          dm_in const bf_chat_batch_review_meta_st *pstBatch,
                                          dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uO = 0u;
  bool_t bSp = DM_TRUE;
  const char *pcP = pcBody;

  pcOut[0] = '\0';
  if ((NULL != pstBatch) && (DM_TRUE == pstBatch->bPresent))
  {
    const char *pcSuf = (NULL != strstr(pstBatch->acStatusNote, "\xE9\xAA\x8C\xE6\x94\xB6"))
                            ? " \xC2\xB7 \xE5\xBE\x85\xE9\xAA\x8C\xE6\x94\xB6"
                            : "";
    (void)snprintf(pcOut, uCap,
                   "\xE6\x89\xB9\xE6\xAC\xA1\xE6\x8F\x90\xE5\xAE\xA1\xE6\xB1\x87\xE6\x80\xBB "
                   "\xC2\xB7 \xE8\xBF\x9B\xE5\xBA\xA6 %u/%u%s",
                   (unsigned)pstBatch->u32DoneCount, (unsigned)pstBatch->u32TotalCount, pcSuf);
    return;
  }
  while ((NULL != pcP) && ('\0' != *pcP) && (uO + 4u < uCap))
  {
    unsigned char uC = (unsigned char)*pcP++;
    if (('\n' == uC) || ('\r' == uC) || ('\t' == uC) || (' ' == uC))
    {
      if (DM_FALSE == bSp)
      {
        pcOut[uO++] = ' ';
        bSp = DM_TRUE;
      }
      continue;
    }
    if (('`' != uC) && ('*' != uC))
    {
      pcOut[uO++] = (char)uC;
      bSp = DM_FALSE;
    }
  }
  while ((uO > 0u) && (' ' == pcOut[uO - 1u]))
    uO--;
  pcOut[dm_utf8_safe_len(pcOut, uO, (uO < 180u) ? uO : 180u)] = '\0';
}

const char *bf_chat_classify_notice_kind(dm_in const char *pcSenderType,
                                         dm_in const char *pcMsgKind, dm_in const char *pcBodyText,
                                         dm_in const char *pcCardJson,
                                         dm_out bf_chat_notice_class_st *pstOutOpt)
{
  static const char *const s_apcDecC[] = {"\"kind\":\"decision\"", "\"kind\":\"task_decision\"",
                                          "\"kind\":\"approval\""};
  static const char *const s_apcDecB[] = {"\xE5\x86\xB3\xE7\xAD\x96\xE5\xAE\xA1\xE6\x89\xB9",
                                          "\xE4\xBA\xBA\xE5\xB7\xA5\xE5\x86\xB3\xE7\xAD\x96",
                                          "\xE5\xBE\x85\xE5\xAE\xA1\xE6\x89\xB9"};
  static const char *const s_apcWrnC[] = {"breaker", "\"kind\":\"error\"", "\"kind\":\"takeover\"",
                                          "\"kind\":\"auth_required\""};
  static const char *const s_apcWrnB[] = {
      "boot_resume_breaker",
      "[FATAL]",
      "[ERROR]",
      "\xE7\x86\x94\xE6\x96\xAD",
      "\xE6\x9A\x82\xE5\x81\x9C\xE8\x87\xAA\xE5\x8A\xA8\xE6\x81\xA2\xE5\xA4\x8D",
      "\xE4\xB8\xA5\xE9\x87\x8D\xE6\x8A\xA5\xE9\x94\x99",
      "\xE8\x87\xB4\xE5\x91\xBD\xE9\x94\x99\xE8\xAF\xAF"};
  bf_chat_notice_class_st stCls;
  const char *pcST = (NULL != pcSenderType) ? pcSenderType : "";
  const char *pcMK = (NULL != pcMsgKind) ? pcMsgKind : "";
  const char *pcB = (NULL != pcBodyText) ? pcBodyText : "";
  const char *pcCard = (NULL != pcCardJson) ? pcCardJson : "";
  const char *pcKind = "none";

  memset(&stCls, 0, sizeof(stCls));
  if ((0 == strcmp(pcMK, "session_handoff")) || (NULL != strstr(pcCard, "\"kind\":\"handoff\"")))
    pcKind = "handoff";
  else if ((0 == strcmp(pcMK, "compaction")) || (0 == strcmp(pcST, "compaction")) ||
           (NULL != strstr(pcCard, "\"kind\":\"compaction\"")))
    pcKind = "compact";
  else if (0 == strncmp(pcB,
                        "[\xE6\x89\xB9\xE6\xAC\xA1\xE6\x8F\x90\xE5\xAE\xA1\xE6\xB1\x87\xE6\x80\xBB",
                        19u))
  {
    pcKind = "batch_rollup";
    bf_q__parse_batch_review(pcB, &stCls.stBatchReview);
  }
  else if (0 == strncmp(pcB, "[\xE4\xBB\xBB\xE5\x8A\xA1\xE6\xB4\xBE\xE5\x8F\x91", 13u))
    pcKind = "task_dispatch";
  else if (0 == strncmp(pcB, "[\xE4\xBB\xBB\xE5\x8A\xA1\xE6\x8F\x90\xE5\xAE\xA1", 13u))
    pcKind = "task_submit";
  else if ((0 == strncmp(pcB, "[\xE4\xBB\xBB\xE5\x8A\xA1\xE9\xAA\x8C\xE6\x94\xB6", 13u)) ||
           (0 == strncmp(pcB, "[\xE4\xBB\xBB\xE5\x8A\xA1\xE9\x80\x9A\xE8\xBF\x87", 13u)) ||
           (0 == strncmp(pcB, "[\xE4\xBB\xBB\xE5\x8A\xA1\xE9\xA9\xB3\xE5\x9B\x9E", 13u)))
    pcKind = "task_review";
  else if (bf_q__any_ci(pcCard, s_apcDecC, ARRAY_SIZE(s_apcDecC)) ||
           bf_q__any_ci(pcB, s_apcDecB, ARRAY_SIZE(s_apcDecB)))
    pcKind = (stCls.bIsCritical = DM_TRUE, "decision");
  else if ((0 == strncmp(pcB, "[\xE5\xAE\x9A\xE6\x97\xB6\xE4\xBB\xBB\xE5\x8A\xA1", 13u)) ||
           (0 == strncmp(pcB, "[\xE6\x97\xA5\xE7\xA8\x8B", 7u)) ||
           (NULL != strstr(pcCard, "\"kind\":\"schedule\"")))
    pcKind = "schedule";
  else if (bf_q__any_ci(pcCard, s_apcWrnC, ARRAY_SIZE(s_apcWrnC)) ||
           bf_q__any_ci(pcB, s_apcWrnB, ARRAY_SIZE(s_apcWrnB)))
    pcKind = (stCls.bIsCritical = DM_TRUE, "system_warn");
  else if ((0 == strcmp(pcST, "system")) || (0 == strcmp(pcMK, "notice")) ||
           (0 == strcmp(pcMK, "system")))
    pcKind = "other";

  if ((NULL != strstr(pcCard, "\"abort_reason\"")) || (NULL != strstr(pcCard, "\"error_code\"")))
    stCls.bIsCritical = DM_TRUE;
  bf_chat__copy_str(stCls.acNoticeKind, sizeof(stCls.acNoticeKind), pcKind);
  if (0 != strcmp(pcKind, "none"))
    bf_q__build_collapsed_summary(pcB, &stCls.stBatchReview, stCls.acCollapsedSummary,
                                  sizeof(stCls.acCollapsedSummary));
  if (NULL != pstOutOpt)
    *pstOutOpt = stCls;
  return pcKind;
}
