/**
 ******************************************************************************
 * @file    bf_biz_chat_attach.c
 * @brief   B2 对话附件异步 DB 作业实现（从 L3 file_http / mcp_chat_attach 剥离）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.attach"

#include "biz/chat/bf_biz_chat_attach.h"
#include "biz/tool/bf_biz_tool.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "svc/blob/bf_svc_blob_index.h"

#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

typedef struct bf__chat_att_meta_job
{
  char acSha[65];
  char acOrigin[64];
  int64 i64SizeBytes;
  char acMime[128];
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  char acAttachPath[1024];
} bf__chat_att_meta_job_st;

typedef struct bf__chat_msg_att_job
{
  int64 i64ConvID;
  int64 i64BotID;
  char acOrigin[64];
  char *pcJson;
} bf__chat_msg_att_job_st;

typedef struct bf__chat_att_preflight_job
{
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  bool_t bCheckConvMember;
  char acLocalDev[64];
  bf_chat_attach_preflight_out_st stOut;
  bf_chat_attach_preflight_cb pfDone;
  void *pvUser;
} bf__chat_att_preflight_job_st;

static void bf__chat_att_ensure_and_upsert_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                              dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                              dm_in const char *pcPath, dm_in const char *pcShaOpt,
                                              dm_in const char *pcMimeOpt, dm_in int64 i64Size,
                                              dm_in const char *pcOrigin)
{
  char acEnsuredSha[65];
  const char *pcEffSha = pcShaOpt;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return;
  memset(acEnsuredSha, 0, sizeof(acEnsuredSha));
  if ((DM_OK == blob_index_ensure_local_file_db(pstDb, pcPath, pcShaOpt, pcMimeOpt, pcOrigin,
                                                acEnsuredSha, sizeof(acEnsuredSha))) &&
      ((NULL == pcEffSha) || ('\0' == pcEffSha[0])) && ('\0' != acEnsuredSha[0]))
    pcEffSha = acEnsuredSha;
  if (i64ProjID > 0)
    (void)bf_biz_tool_attach_upsert_meta_db(pstDb, i64ProjID, i64BotID, i64ConvID, pcPath, pcEffSha,
                                            pcMimeOpt, i64Size, "managed", NULL);
}

static int bf__chat_att_meta_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf__chat_att_meta_job_st *pstJ = (const bf__chat_att_meta_job_st *)pvUser;
  if ((NULL != pstDb) && (NULL != pstJ))
    bf__chat_att_ensure_and_upsert_db(pstDb, pstJ->i64ProjID, pstJ->i64BotID, pstJ->i64ConvID,
                                      pstJ->acAttachPath, pstJ->acSha, pstJ->acMime,
                                      pstJ->i64SizeBytes, pstJ->acOrigin);
  return DM_OK;
}

static void bf__chat_att_meta_done(dm_in int iRc, dm_io void *pvUser)
{
  if (DM_OK != iRc)
  {
    const bf__chat_att_meta_job_st *pstJ = (const bf__chat_att_meta_job_st *)pvUser;
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "BLOB_IDX_DB_FAIL",
                                  .i64ConvID = (NULL != pstJ) ? pstJ->i64ConvID : 0,
                                  .i32Rc = iRc}),
                "proj=%lld err=%s", (NULL != pstJ) ? (long long)pstJ->i64ProjID : 0LL,
                dm_errno_str(iRc));
  }
  dm_free_tag(pvUser);
}

void bf_biz_chat_attach_meta_submit_async(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                          dm_in int64 i64ConvID, dm_in const char *pcFilePath,
                                          dm_in const char *pcSha256Opt,
                                          dm_in const char *pcMimeOpt, dm_in int64 i64SizeBytes,
                                          dm_in const char *pcLocalDevOpt)
{
  bf__chat_att_meta_job_st *pstJ = NULL;
  if ((i64ProjID <= 0) || (NULL == pcFilePath) || ('\0' == pcFilePath[0]))
    return;
  pstJ = (bf__chat_att_meta_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return;
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64SizeBytes = i64SizeBytes;
  bf_str_copy(pstJ->acAttachPath, sizeof(pstJ->acAttachPath), pcFilePath);
  bf_str_copy(pstJ->acSha, sizeof(pstJ->acSha), (NULL != pcSha256Opt) ? pcSha256Opt : "");
  bf_str_copy(pstJ->acOrigin, sizeof(pstJ->acOrigin),
              ((NULL != pcLocalDevOpt) && ('\0' != pcLocalDevOpt[0])) ? pcLocalDevOpt : "local");
  bf_str_copy(pstJ->acMime, sizeof(pstJ->acMime),
              ((NULL != pcMimeOpt) && ('\0' != pcMimeOpt[0])) ? pcMimeOpt
                                                              : "application/octet-stream");
  if (DM_OK != dm_db_submit(bf__chat_att_meta_db_job, bf__chat_att_meta_done, pstJ))
    dm_free_tag(pstJ);
}

static int bf__chat_msg_att_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf__chat_msg_att_job_st *pstJ = (const bf__chat_msg_att_job_st *)pvUser;
  int64 i64ProjID = 0;
  int iErr = DM_OK;
  dm_json_doc_t *pstD = NULL;
  const dm_json_val_t *pstR = NULL;

  if ((NULL == pstDb) || (NULL == pstJ) || (pstJ->i64ConvID <= 0) || (NULL == pstJ->pcJson))
    return DM_OK;
  i64ProjID = bf_chat_conv_get_proj_id_db(pstDb, pstJ->i64ConvID);
  if (i64ProjID <= 0)
    return DM_OK;
  pstD = dm_json_read(pstJ->pcJson, strlen(pstJ->pcJson), 65536u, &iErr);
  if (NULL == pstD)
    return DM_OK;
  pstR = dm_json_doc_root(pstD);
  for (uint32 u32I = 0u; u32I < 32u; u32I++)
  {
    const dm_json_val_t *pstItem = dm_json_arr_get(pstR, u32I);
    const char *pcPath = NULL, *pcName = NULL, *pcSha = NULL, *pcMime = NULL;
    int64 i64Size = 0;
    if (NULL == pstItem)
      break;
    pcPath = dm_json_str(pstItem, "/path", dm_json_str(pstItem, "/file_path", NULL));
    pcName = dm_json_str(pstItem, "/name", NULL);
    pcSha = dm_json_str(pstItem, "/sha256", NULL);
    if ((NULL == pcPath) && (NULL == pcName) && (NULL == pcSha))
      break;
    pcMime = dm_json_str(pstItem, "/mime_type", dm_json_str(pstItem, "/mime", NULL));
    i64Size = dm_json_int(pstItem, "/size_bytes", dm_json_int(pstItem, "/size", 0));
    if ((NULL == pcPath) || ('\0' == pcPath[0]))
      pcPath = ((NULL != pcName) && ('\0' != pcName[0])) ? pcName : pcSha;
    bf__chat_att_ensure_and_upsert_db(pstDb, i64ProjID, pstJ->i64BotID, pstJ->i64ConvID, pcPath,
                                      pcSha, pcMime, i64Size, pstJ->acOrigin);
  }
  dm_json_doc_free(pstD);
  return DM_OK;
}

static void bf__chat_msg_att_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__chat_msg_att_job_st *pstJ = (bf__chat_msg_att_job_st *)pvUser;
  if (DM_OK != iRc)
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "ATTACH_IDX_DB_FAIL",
                                  .i64ConvID = (NULL != pstJ) ? pstJ->i64ConvID : 0,
                                  .i64BotID = (NULL != pstJ) ? pstJ->i64BotID : 0,
                                  .i32Rc = iRc}),
                "err=%s", dm_errno_str(iRc));
  if (NULL != pstJ)
  {
    dm_free_tag(pstJ->pcJson);
    dm_free_tag(pstJ);
  }
}

void bf_biz_chat_attach_index_msg_async(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                        dm_in const char *pcAttachmentsJson,
                                        dm_in const char *pcLocalDevOpt)
{
  bf__chat_msg_att_job_st *pstJ = NULL;
  size_t uLen = 0u;
  if ((i64ConvID <= 0) || (NULL == pcAttachmentsJson) || ('\0' == pcAttachmentsJson[0]) ||
      (0 == strcmp(pcAttachmentsJson, "[]")))
    return;
  uLen = strlen(pcAttachmentsJson);
  if (uLen > 65536u)
    return;
  pstJ = (bf__chat_msg_att_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return;
  pstJ->pcJson = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pcJson)
  {
    dm_free_tag(pstJ);
    return;
  }
  memcpy(pstJ->pcJson, pcAttachmentsJson, uLen + 1u);
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64BotID = i64BotID;
  bf_str_copy(pstJ->acOrigin, sizeof(pstJ->acOrigin),
              ((NULL != pcLocalDevOpt) && ('\0' != pcLocalDevOpt[0])) ? pcLocalDevOpt : "local");
  if (DM_OK != dm_db_submit(bf__chat_msg_att_db_job, bf__chat_msg_att_done, pstJ))
  {
    dm_free_tag(pstJ->pcJson);
    dm_free_tag(pstJ);
  }
}

void bf_biz_chat_attach_rollback_pins_async(dm_in const char (*pacSha)[65],
                                            dm_in const char (*pacCasPath)[512],
                                            dm_in uint32 u32Count)
{
  (void)bf_svc_blob_cas_pin_rollback_async(pacSha, pacCasPath, u32Count);
}

static int bf__chat_att_preflight_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__chat_att_preflight_job_st *pstJ = (bf__chat_att_preflight_job_st *)pvUser;
  int64 i64ConvProj = 0;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJ))
    return DM_INVALID;
  pstJ->stOut.i64ProjID = pstJ->i64ProjID;
  if (DM_TRUE == pstJ->bCheckConvMember)
  {
    iRc = bf_chat_conv_check_member_db(pstDb, pstJ->i64ConvID, pstJ->i64BotID, &i64ConvProj,
                                       &pstJ->stOut.bIsMember);
    if (DM_OK != iRc)
      return iRc;
    if ((pstJ->stOut.i64ProjID > 0) && (i64ConvProj > 0) && (i64ConvProj != pstJ->stOut.i64ProjID))
      pstJ->stOut.bIsMember = DM_FALSE;
    if (DM_FALSE == pstJ->stOut.bIsMember)
      return DM_PERM;
    if (pstJ->stOut.i64ProjID <= 0)
      pstJ->stOut.i64ProjID = i64ConvProj;
  }
  (void)bf_chat_bot_get_uid_db(pstDb, pstJ->i64BotID, pstJ->stOut.acBotUid,
                               sizeof(pstJ->stOut.acBotUid));
  (void)bf_chat_list_active_local_sessions_db(
      pstDb, pstJ->i64BotID, pstJ->acLocalDev, pstJ->stOut.astActiveSess,
      BF_CHAT_ATTACH_PREFLIGHT_SESS_MAX, &pstJ->stOut.u32ActiveSessCount);
  return DM_OK;
}

static void bf__chat_att_preflight_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__chat_att_preflight_job_st *pstJ = (bf__chat_att_preflight_job_st *)pvUser;
  if (NULL == pstJ)
    return;
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  dm_free_tag(pstJ);
}

int bf_biz_chat_attach_preflight_async(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                       dm_in int64 i64ConvID, dm_in bool_t bCheckConvMember,
                                       dm_in const char *pcLocalDev,
                                       dm_in bf_chat_attach_preflight_cb pfDone, dm_io void *pvUser)
{
  bf__chat_att_preflight_job_st *pstJ = NULL;
  int iRc = DM_OK;
  if (NULL == pfDone)
    return DM_INVALID;
  pstJ = (bf__chat_att_preflight_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->bCheckConvMember = bCheckConvMember;
  bf_str_copy(pstJ->acLocalDev, sizeof(pstJ->acLocalDev),
              ((NULL != pcLocalDev) && ('\0' != pcLocalDev[0])) ? pcLocalDev : "local");
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf__chat_att_preflight_db_job, bf__chat_att_preflight_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}
