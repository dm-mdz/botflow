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
