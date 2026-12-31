/**
 ******************************************************************************
 * @file    bf_biz_chat_bootstrap.c
 * @brief   Train-3 BF-870: 5939 workspace.bootstrap_snapshot, 5940 bot.dynamic.list,
 *          5941 bot.library.list, and 5911 authoritative attachments[] enrichment.
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.bootstrap"

#include "bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_jbuf.h"
#include "svc/push/bf_svc_push.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/json.h>
#include <dm/mem.h>

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* ======================== Authoritative Media Enrichment ======================== */

static void bf_boot__extract_ext(dm_in const char *pcName, dm_in const char *pcPath,
                                 dm_out char *pcExtOut, dm_in size_t uCap)
{
  const char *pcSrc = ((NULL != pcName) && ('\0' != pcName[0])) ? pcName : pcPath;
  const char *pcDot = NULL;
  const char *pcSlash = NULL;
  size_t uI = 0u;

  pcExtOut[0] = '\0';
  if ((NULL == pcSrc) || ('\0' == pcSrc[0]) || (uCap < 2u))
    return;
  pcDot = strrchr(pcSrc, '.');
  pcSlash = strrchr(pcSrc, '/');
  if ((NULL == pcSlash) || ((NULL != strrchr(pcSrc, '\\')) && (strrchr(pcSrc, '\\') > pcSlash)))
    pcSlash = strrchr(pcSrc, '\\');
  if ((NULL == pcDot) || ((NULL != pcSlash) && (pcDot < pcSlash)) || ('\0' == pcDot[1]))
    return;
  pcDot++;
  while (('\0' != pcDot[uI]) && (uI + 1u < uCap) && (uI < 12u))
  {
    unsigned char uc = (unsigned char)pcDot[uI];
    if (!isalnum(uc))
      break;
    pcExtOut[uI++] = (char)tolower(uc);
  }
  pcExtOut[uI] = '\0';
}

static bool_t bf_boot__is_image_media(dm_in const char *pcMime, dm_in const char *pcExt)
{
  if ((NULL != pcMime) && (0 == strncmp(pcMime, "image/", 6u)))
    return DM_TRUE;
  if ((NULL == pcExt) || ('\0' == pcExt[0]))
    return DM_FALSE;
  return ((0 == strcmp(pcExt, "png")) || (0 == strcmp(pcExt, "jpg")) ||
          (0 == strcmp(pcExt, "jpeg")) || (0 == strcmp(pcExt, "webp")) ||
          (0 == strcmp(pcExt, "gif")) || (0 == strcmp(pcExt, "svg")) ||
          (0 == strcmp(pcExt, "bmp")) || (0 == strcmp(pcExt, "heic")))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_boot__can_inline_preview(dm_in const char *pcMime, dm_in const char *pcExt)
{
  if (DM_TRUE == bf_boot__is_image_media(pcMime, pcExt))
    return DM_TRUE;
  if ((NULL != pcMime) &&
      ((0 == strncmp(pcMime, "video/", 6u)) || (0 == strncmp(pcMime, "audio/", 6u)) ||
       (0 == strncmp(pcMime, "text/", 5u)) || (0 == strcmp(pcMime, "application/pdf")) ||
       (0 == strcmp(pcMime, "application/json"))))
    return DM_TRUE;
  if ((NULL == pcExt) || ('\0' == pcExt[0]))
    return DM_FALSE;
  return ((0 == strcmp(pcExt, "pdf")) || (0 == strcmp(pcExt, "mp4")) ||
          (0 == strcmp(pcExt, "webm")) || (0 == strcmp(pcExt, "mp3")) ||
          (0 == strcmp(pcExt, "wav")) || (0 == strcmp(pcExt, "m4a")) ||
          (0 == strcmp(pcExt, "md")) || (0 == strcmp(pcExt, "txt")) ||
          (0 == strcmp(pcExt, "json")) || (0 == strcmp(pcExt, "log")) ||
          (0 == strcmp(pcExt, "csv")) || (0 == strcmp(pcExt, "html")) ||
          (0 == strcmp(pcExt, "c")) || (0 == strcmp(pcExt, "h")) || (0 == strcmp(pcExt, "ts")) ||
          (0 == strcmp(pcExt, "js")) || (0 == strcmp(pcExt, "py")))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_boot__is_unroutable_media_url(dm_in const char *pcUrl)
{
  if ((NULL == pcUrl) || ('\0' == pcUrl[0]))
    return DM_TRUE;
  if ((NULL != strstr(pcUrl, "/file/blob/")) || (NULL != strstr(pcUrl, "/file/attach/")))
    return DM_TRUE;
  return DM_FALSE;
}

static void bf_boot__build_media_urls(dm_in const dm_json_val_t *pstItem, dm_in const char *pcMime,
                                      dm_in const char *pcExt, dm_out char *pcPrevOut,
                                      dm_in size_t uPrevCap, dm_out char *pcThumbOut,
                                      dm_in size_t uThumbCap)
{
  const char *pcRawPrev = dm_json_str(pstItem, "/preview_url", "");
  const char *pcRawThumb = dm_json_str(pstItem, "/thumb_url", "");
  const char *pcTok = dm_json_str(pstItem, "/token", dm_json_str(pstItem, "/preview_token", ""));

  pcPrevOut[0] = '\0';
  pcThumbOut[0] = '\0';
  if (DM_FALSE == bf_boot__is_unroutable_media_url(pcRawPrev))
    bf_chat__copy_str(pcPrevOut, uPrevCap, pcRawPrev);
  else if ('\0' != pcTok[0])
    (void)snprintf(pcPrevOut, uPrevCap, "/file/%s", pcTok);

  if (DM_FALSE == bf_boot__is_unroutable_media_url(pcRawThumb))
    bf_chat__copy_str(pcThumbOut, uThumbCap, pcRawThumb);
  else if ((DM_TRUE == bf_boot__is_image_media(pcMime, pcExt)) && ('\0' != pcPrevOut[0]))
    (void)snprintf(pcThumbOut, uThumbCap, "%s?thumb=1", pcPrevOut);
}

static void bf_boot__append_one_attach(dm_io bf_jbuf_st *pstOut, dm_in const dm_json_val_t *pstIt,
                                       dm_in const char *pcLocalDev,
                                       dm_in const char *pcFallbackSrcDev,
                                       dm_in int64 i64FallbackID, dm_in int64 i64FallbackMs,
                                       dm_in bool_t bComma)
{
  int64 i64Aid = dm_json_int(pstIt, "/attach_id", dm_json_int(pstIt, "/id", i64FallbackID));
  int64 i64Size = dm_json_int(pstIt, "/size_bytes", dm_json_int(pstIt, "/size", 0));
  int64 i64Cms = dm_json_int(pstIt, "/created_ms", i64FallbackMs);
  const char *pcSha = dm_json_str(pstIt, "/sha256", "");
  const char *pcName = dm_json_str(pstIt, "/name", dm_json_str(pstIt, "/filename", ""));
  const char *pcPath = dm_json_str(pstIt, "/path", dm_json_str(pstIt, "/file_path", ""));
  const char *pcMime = dm_json_str(pstIt, "/mime_type", dm_json_str(pstIt, "/mime", ""));
  const char *pcSrcDev =
      dm_json_str(pstIt, "/source_device_id", dm_json_str(pstIt, "/origin_device_id", ""));
  char acExt[16];
  char acPrev[256];
  char acThumb[288];
  bool_t bIsLocal = DM_TRUE;
  bool_t bCanInline = DM_FALSE;

  if (('\0' == pcSrcDev[0]) && (NULL != pcFallbackSrcDev) && ('\0' != pcFallbackSrcDev[0]))
    pcSrcDev = pcFallbackSrcDev;
  if ('\0' == pcSrcDev[0])
    pcSrcDev = pcLocalDev;
  if (('\0' != pcSrcDev[0]) && ('\0' != pcLocalDev[0]) && (0 != strcmp(pcSrcDev, "local")) &&
      (0 != strcmp(pcSrcDev, pcLocalDev)))
    bIsLocal = DM_FALSE;
  bf_boot__extract_ext(pcName, pcPath, acExt, sizeof(acExt));
  bCanInline = bf_boot__can_inline_preview(pcMime, acExt);
  bf_boot__build_media_urls(pstIt, pcMime, acExt, acPrev, sizeof(acPrev), acThumb, sizeof(acThumb));

  if (DM_TRUE == bComma)
    (void)bf_jbuf_append_c(pstOut, ',');
  (void)bf_jbuf_append_s(pstOut, "{\"attach_id\":");
  (void)bf_jbuf_append_i64(pstOut, i64Aid);
  (void)bf_jbuf_append_s(pstOut, ",\"sha256\":");
  (void)bf_jbuf_append_json_str(pstOut, pcSha);
  (void)bf_jbuf_append_s(pstOut, ",\"name\":");
  (void)bf_jbuf_append_json_str(pstOut, pcName);
  if ('\0' != pcPath[0])
  {
    (void)bf_jbuf_append_s(pstOut, ",\"path\":");
    (void)bf_jbuf_append_json_str(pstOut, pcPath);
  }
  (void)bf_jbuf_append_s(pstOut, ",\"mime_type\":");
  (void)bf_jbuf_append_json_str(pstOut, pcMime);
  (void)bf_jbuf_append_s(pstOut, ",\"file_ext\":");
  (void)bf_jbuf_append_json_str(pstOut, acExt);
  (void)bf_jbuf_append_s(pstOut, ",\"size_bytes\":");
  (void)bf_jbuf_append_i64(pstOut, (i64Size > 0) ? i64Size : 0);
  (void)bf_jbuf_append_s(pstOut, ",\"preview_url\":");
  (void)bf_jbuf_append_json_str(pstOut, acPrev);
  (void)bf_jbuf_append_s(pstOut, ",\"thumb_url\":");
  (void)bf_jbuf_append_json_str(pstOut, acThumb);
  (void)bf_jbuf_append_s(pstOut, bIsLocal ? ",\"is_local\":true" : ",\"is_local\":false");
  (void)bf_jbuf_append_s(pstOut, bCanInline ? ",\"can_inline_preview\":true"
                                            : ",\"can_inline_preview\":false");
  (void)bf_jbuf_append_s(pstOut, ",\"source_device_id\":");
  (void)bf_jbuf_append_json_str(pstOut, pcSrcDev);
  (void)bf_jbuf_append_s(pstOut, ",\"created_ms\":");
  (void)bf_jbuf_append_i64(pstOut, i64Cms);
  (void)bf_jbuf_append_c(pstOut, '}');
}

int bf_chat_append_enriched_attachments_json(dm_io bf_jbuf_st *pstOut,
                                             dm_in const char *pcAttachmentsJson,
                                             dm_in const char *pcLocalDeviceIDOpt)
{
  const char *pcLocal = ((NULL != pcLocalDeviceIDOpt) && ('\0' != pcLocalDeviceIDOpt[0]))
                            ? pcLocalDeviceIDOpt
                            : g_stBfChatMgr.acLocalDeviceID;
  dm_json_doc_t *pstDoc = NULL;
  uint32 u32I = 0u;
  uint32 u32Emitted = 0u;

  if (NULL == pstOut)
    return DM_INVALID;
  if ((NULL == pcAttachmentsJson) || ('[' != pcAttachmentsJson[0]))
    return bf_jbuf_append_s(pstOut, "[]");
  pstDoc = dm_json_read(pcAttachmentsJson, strlen(pcAttachmentsJson), 0u, NULL);
  if (NULL == pstDoc)
    return bf_jbuf_append_s(pstOut, "[]");
  (void)bf_jbuf_append_c(pstOut, '[');
  {
    const dm_json_val_t *pstArr = dm_json_doc_root(pstDoc);
    uint32 u32Len = (uint32)dm_json_arr_size(pstArr);
    for (u32I = 0u; u32I < u32Len; u32I++)
    {
      const dm_json_val_t *pstIt = dm_json_arr_get(pstArr, u32I);
      if ((NULL == pstIt) || (DM_JSON_OBJ != dm_json_val_type(pstIt)))
        continue;
      bf_boot__append_one_attach(pstOut, pstIt, pcLocal, pcLocal, 0, 0, (u32Emitted > 0u));
      u32Emitted++;
    }
  }
  dm_json_doc_free(pstDoc);
  return bf_jbuf_append_c(pstOut, ']');
}

/* ======================== 5939 workspace.bootstrap_snapshot ======================== */

typedef struct bf_boot_raw_job
{
  bf_chat_bootstrap_in_st stBootIn;
  bf_chat_dynamic_in_st stDynIn;
  bf_chat_library_in_st stLibIn;
  bf_jbuf_st stOut;
  bf_chat_raw_json_cb pfDone;
  void *pvUser;
} bf_boot_raw_job_st;

static void bf_boot__raw_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_boot_raw_job_st *pstJ = (bf_boot_raw_job_st *)pvUser;
  if (NULL == pstJ)
    return;
  if (NULL != pstJ->pfDone)
  {
    if ((DM_OK == iRc) && (DM_FALSE == pstJ->stOut.bOom) && (NULL != pstJ->stOut.pcBuf))
      pstJ->pfDone(DM_OK, pstJ->stOut.pcBuf, pstJ->stOut.uLen, pstJ->pvUser);
    else
      pstJ->pfDone((DM_OK != iRc) ? iRc : DM_ALLOC, NULL, 0u, pstJ->pvUser);
  }
  bf_jbuf_fini(&pstJ->stOut);
  dm_free_tag(pstJ);
}

static const char *bf_boot__pres_status_name(dm_in int64 i64BotID)
{
  bf_push_presence_st stP;
  memset(&stP, 0, sizeof(stP));
  if (DM_OK != push_presence_get(i64BotID, &stP))
    return "idle";
  switch (stP.eState)
  {
  case BF_BOT_ST_QUEUED:
    return "queued";
  case BF_BOT_ST_STARTING:
    return "starting";
  case BF_BOT_ST_STREAMING:
    return "streaming";
  case BF_BOT_ST_THINKING:
    return "thinking";
  case BF_BOT_ST_CANCELLING:
    return "cancelling";
  case BF_BOT_ST_TOOL_CALLING:
    return "tool_calling";
  case BF_BOT_ST_WAITING_USER:
    return "waiting_user";
  case BF_BOT_ST_PAUSED:
    return "paused";
  case BF_BOT_ST_ERROR:
    return "error";
  case BF_BOT_ST_OFFLINE:
    return "offline";
  case BF_BOT_ST_IDLE:
  default:
    return "idle";
  }
}

static void bf_boot__append_bots_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                    dm_io bf_jbuf_st *pstOut)
{
  dm_stmt_st *pstS = NULL;
  uint32 u32Cnt = 0u;

  (void)bf_jbuf_append_s(pstOut, ",\"bots\":[");
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT b.id,b.bot_uid,b.proj_id,b.name,COALESCE(b.role_name,''),"
                          "COALESCE(b.org_role,'worker'),COALESCE(b.parent_bot_uid,''),"
                          "COALESCE(b.ephemeral,0),COALESCE(b.exec_device_id,''),b.hidden,"
                          "COALESCE(d.vendor,'agy'),COALESCE(d.model,''),b.created_ms,b.updated_ms,"
                          "COALESCE((SELECT p.id FROM chat_bot p WHERE p.bot_uid=b.parent_bot_uid "
                          "LIMIT 1),0),COALESCE(b.avatar_json,'') FROM chat_bot b "
                          "LEFT JOIN chat_bot_device_binding d ON d.bot_id=b.id "
                          "AND d.device_id=b.exec_device_id "
                          "WHERE COALESCE(b.retired_ms,0)=0 AND (?1<=0 OR b.proj_id=?1) "
                          "ORDER BY b.proj_id ASC,b.sort_order ASC,b.id ASC;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ProjID);
    while (DM_DB_ROW == dm_db_step(pstS))
    {
      int64 i64BotID = dm_db_col_int64(pstS, 0);
      char acHead[192];
      if (u32Cnt++ > 0u)
        (void)bf_jbuf_append_c(pstOut, ',');
      (void)snprintf(
          acHead, sizeof(acHead),
          "{\"id\":%lld,\"proj_id\":%lld,\"parent_bot_id\":%lld,\"ephemeral\":%s,\"hidden\":%s,"
          "\"created_ms\":%lld,\"updated_ms\":%lld,\"bot_uid\":",
          (long long)i64BotID, (long long)dm_db_col_int64(pstS, 2),
          (long long)dm_db_col_int64(pstS, 14), (0 != dm_db_col_int(pstS, 7)) ? "true" : "false",
          (0 != dm_db_col_int(pstS, 9)) ? "true" : "false", (long long)dm_db_col_int64(pstS, 12),
          (long long)dm_db_col_int64(pstS, 13));
      (void)bf_jbuf_append_s(pstOut, acHead);
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 1));
      (void)bf_jbuf_append_s(pstOut, ",\"name\":");
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 3));
      (void)bf_jbuf_append_s(pstOut, ",\"role_name\":");
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 4));
      (void)bf_jbuf_append_s(pstOut, ",\"org_role\":");
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 5));
      (void)bf_jbuf_append_s(pstOut, ",\"parent_bot_uid\":");
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 6));
      (void)bf_jbuf_append_s(pstOut, ",\"exec_device_id\":");
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 8));
      (void)bf_jbuf_append_s(pstOut, ",\"vendor\":");
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 10));
      (void)bf_jbuf_append_s(pstOut, ",\"model\":");
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 11));
      (void)bf_jbuf_append_s(pstOut, ",\"avatar_json\":");
      (void)bf_jbuf_append_json_str(pstOut,
                                    bf_chat__normalize_avatar_json(dm_db_col_text(pstS, 15)));
      (void)bf_jbuf_append_s(pstOut, ",\"effective_status\":");
      (void)bf_jbuf_append_json_str(pstOut, bf_boot__pres_status_name(i64BotID));
      (void)bf_jbuf_append_c(pstOut, '}');
    }
    dm_db_finalize(pstS);
  }
  (void)bf_jbuf_append_c(pstOut, ']');
}

static dm_stmt_st *bf_boot__prep_conv_members_db(dm_in dm_db_st *pstDb, dm_out uint32 *pu32Tier)
{
  dm_stmt_st *pstMem = NULL;

  *pu32Tier = 0u;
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
    *pu32Tier = 1u;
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
    *pu32Tier = 2u;
  }
  else if (DM_OK == dm_db_prep(pstDb,
                               "SELECT bot_id FROM chat_conv_member WHERE conv_id=?1 "
                               "ORDER BY bot_id ASC;",
                               &pstMem))
  {
    *pu32Tier = 3u;
  }
  return pstMem;
}

static void bf_boot__store_member_info(dm_io bf_chat_conv_member_info_st *pastMembers,
                                       dm_io uint32 *pu32Count,
                                       dm_in const bf_chat_conv_member_info_st *pstInfo)
{
  if (*pu32Count < BF_CHAT_CONV_MEMBER_META_MAX)
  {
    pastMembers[(*pu32Count)++] = *pstInfo;
    return;
  }
  if (DM_TRUE == pstInfo->bCrossProject)
  {
    uint32 u32I = BF_CHAT_CONV_MEMBER_META_MAX;
    while (u32I > 0u)
    {
      u32I--;
      if (DM_FALSE == pastMembers[u32I].bCrossProject)
      {
        pastMembers[u32I] = *pstInfo;
        return;
      }
    }
  }
}

static void bf_boot__append_conv_members_db(dm_io dm_stmt_st *pstMem, dm_in uint32 u32Tier,
                                            dm_in int64 i64ConvID, dm_in int64 i64ConvProj,
                                            dm_io bf_jbuf_st *pstOut)
{
  int64 ai64MemberBotIDs[BF_CHAT_CONV_MEMBER_MAX];
  bf_chat_conv_member_info_st astMembers[BF_CHAT_CONV_MEMBER_META_MAX];
  uint32 u32MemberCount = 0u;
  uint32 u32MemberInfoCount = 0u;
  bool_t bConvCrossProj = DM_FALSE;
  uint32 u32M = 0u;

  if (NULL != pstMem)
  {
    dm_db_reset(pstMem);
    (void)dm_db_bind_int64(pstMem, 1, i64ConvID);
    while (DM_DB_ROW == dm_db_step(pstMem))
    {
      int64 i64BotID = dm_db_col_int64(pstMem, 0);
      if (u32MemberCount < BF_CHAT_CONV_MEMBER_MAX)
        ai64MemberBotIDs[u32MemberCount++] = i64BotID;
      if (u32Tier <= 2u)
      {
        bf_chat_conv_member_info_st stInfo;
        memset(&stInfo, 0, sizeof(stInfo));
        stInfo.i64BotID = i64BotID;
        stInfo.i64ProjID = dm_db_col_int64(pstMem, 1);
        stInfo.bCrossProject =
            ((stInfo.i64ProjID > 0) && (stInfo.i64ProjID != i64ConvProj)) ? DM_TRUE : DM_FALSE;
        bConvCrossProj = (DM_TRUE == stInfo.bCrossProject) ? DM_TRUE : bConvCrossProj;
        bf_chat__copy_str(stInfo.acName, sizeof(stInfo.acName), dm_db_col_text(pstMem, 2));
        bf_chat__copy_str(stInfo.acRoleName, sizeof(stInfo.acRoleName), dm_db_col_text(pstMem, 3));
        bf_chat__copy_str(stInfo.acProjName, sizeof(stInfo.acProjName), dm_db_col_text(pstMem, 4));
        bf_boot__store_member_info(astMembers, &u32MemberInfoCount, &stInfo);
      }
    }
  }
  (void)bf_jbuf_append_s(pstOut, (DM_TRUE == bConvCrossProj) ? ",\"cross_project\":true"
                                                             : ",\"cross_project\":false");
  (void)bf_jbuf_append_s(pstOut, ",\"member_bot_ids\":[");
  for (u32M = 0u; u32M < u32MemberCount; u32M++)
  {
    if (u32M > 0u)
      (void)bf_jbuf_append_c(pstOut, ',');
    (void)bf_jbuf_append_i64(pstOut, ai64MemberBotIDs[u32M]);
  }
  (void)bf_jbuf_append_s(pstOut, "],\"members\":[");
  for (u32M = 0u; u32M < u32MemberInfoCount; u32M++)
  {
    const bf_chat_conv_member_info_st *pstMi = &astMembers[u32M];
    if (u32M > 0u)
      (void)bf_jbuf_append_c(pstOut, ',');
    (void)bf_jbuf_append_s(pstOut, "{\"bot_id\":");
    (void)bf_jbuf_append_i64(pstOut, pstMi->i64BotID);
    (void)bf_jbuf_append_s(pstOut, ",\"name\":");
    (void)bf_jbuf_append_json_str(pstOut, pstMi->acName);
    (void)bf_jbuf_append_s(pstOut, ",\"role_name\":");
    (void)bf_jbuf_append_json_str(pstOut, pstMi->acRoleName);
    (void)bf_jbuf_append_s(pstOut, ",\"proj_id\":");
    (void)bf_jbuf_append_i64(pstOut, pstMi->i64ProjID);
    (void)bf_jbuf_append_s(pstOut, ",\"proj_name\":");
    (void)bf_jbuf_append_json_str(pstOut, pstMi->acProjName);
    (void)bf_jbuf_append_s(pstOut, (DM_TRUE == pstMi->bCrossProject) ? ",\"cross_project\":true}"
                                                                     : ",\"cross_project\":false}");
  }
  (void)bf_jbuf_append_c(pstOut, ']');
}

static void bf_boot__append_convs_and_unread_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                                dm_io bf_jbuf_st *pstOut,
                                                dm_io bf_jbuf_st *pstUnreadOut)
{
  dm_stmt_st *pstS = NULL;
  dm_stmt_st *pstMem = NULL;
  uint32 u32MemTier = 0u;
  uint32 u32Cnt = 0u;
  uint32 u32UnrCnt = 0u;

  (void)bf_jbuf_append_s(pstOut, ",\"convs\":[");
  (void)bf_jbuf_append_c(pstUnreadOut, '{');
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT c.id,c.conv_uid,c.proj_id,c.kind,c.title,c.dissolved,"
                          "c.last_seq,c.last_read_seq,c.last_msg_ms,c.created_ms,c.updated_ms,"
                          "(SELECT COUNT(*) FROM chat_unread_pending u WHERE u.conv_id=c.id "
                          "AND u.consumed_turn_id=0),c.pinned FROM chat_conv c "
                          "WHERE c.dissolved=0 AND (?1<=0 OR c.proj_id=?1) "
                          "ORDER BY c.last_msg_ms DESC,c.id DESC LIMIT 256;",
                          &pstS))
  {
    pstMem = bf_boot__prep_conv_members_db(pstDb, &u32MemTier);
    (void)dm_db_bind_int64(pstS, 1, i64ProjID);
    while (DM_DB_ROW == dm_db_step(pstS))
    {
      int64 i64CID = dm_db_col_int64(pstS, 0);
      int64 i64ConvProj = dm_db_col_int64(pstS, 2);
      int64 i64Unr = dm_db_col_int64(pstS, 11);
      char acHead[320];
      if (u32Cnt++ > 0u)
        (void)bf_jbuf_append_c(pstOut, ',');
      (void)snprintf(
          acHead, sizeof(acHead),
          "{\"id\":%lld,\"proj_id\":%lld,\"pinned\":%s,\"dissolved\":%s,\"last_seq\":%lld,"
          "\"last_read_seq\":%lld,\"last_msg_ms\":%lld,\"unread_count\":%lld,"
          "\"created_ms\":%lld,\"updated_ms\":%lld,\"conv_uid\":",
          (long long)i64CID, (long long)i64ConvProj,
          (0 != dm_db_col_int(pstS, 12)) ? "true" : "false",
          (0 != dm_db_col_int(pstS, 5)) ? "true" : "false", (long long)dm_db_col_int64(pstS, 6),
          (long long)dm_db_col_int64(pstS, 7), (long long)dm_db_col_int64(pstS, 8),
          (long long)i64Unr, (long long)dm_db_col_int64(pstS, 9),
          (long long)dm_db_col_int64(pstS, 10));
      (void)bf_jbuf_append_s(pstOut, acHead);
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 1));
      (void)bf_jbuf_append_s(pstOut, ",\"kind\":");
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 3));
      (void)bf_jbuf_append_s(pstOut, ",\"title\":");
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 4));
      bf_boot__append_conv_members_db(pstMem, u32MemTier, i64CID, i64ConvProj, pstOut);
      (void)bf_jbuf_append_c(pstOut, '}');
      if (i64Unr > 0)
      {
        char acKV[48];
        (void)snprintf(acKV, sizeof(acKV), "%s\"%lld\":%lld", (u32UnrCnt++ > 0u) ? "," : "",
                       (long long)i64CID, (long long)i64Unr);
        (void)bf_jbuf_append_s(pstUnreadOut, acKV);
      }
    }
    if (NULL != pstMem)
      dm_db_finalize(pstMem);
    dm_db_finalize(pstS);
  }
  (void)bf_jbuf_append_c(pstOut, ']');
  (void)bf_jbuf_append_c(pstUnreadOut, '}');
}

static void bf_boot__append_active_turns_and_quota_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                                      dm_io bf_jbuf_st *pstOut)
{
  static const char *const kVendors[3] = {"agy", "codex", "claude"};
  dm_stmt_st *pstS = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  (void)bf_jbuf_append_s(pstOut, ",\"active_turns\":[");
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT id,turn_uid,conv_id,bot_id,exec_device_id,status,started_ms "
                          "FROM chat_turn WHERE status IN ('starting','running','streaming') "
                          "AND (?1<=0 OR proj_id=?1) ORDER BY started_ms DESC LIMIT 64;",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64ProjID);
    while (DM_DB_ROW == dm_db_step(pstS))
    {
      char acHead[160];
      if (u32Cnt++ > 0u)
        (void)bf_jbuf_append_c(pstOut, ',');
      (void)snprintf(acHead, sizeof(acHead),
                     "{\"turn_id\":%lld,\"conv_id\":%lld,\"bot_id\":%lld,\"started_ms\":%lld,"
                     "\"turn_uid\":",
                     (long long)dm_db_col_int64(pstS, 0), (long long)dm_db_col_int64(pstS, 2),
                     (long long)dm_db_col_int64(pstS, 3), (long long)dm_db_col_int64(pstS, 6));
      (void)bf_jbuf_append_s(pstOut, acHead);
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 1));
      (void)bf_jbuf_append_s(pstOut, ",\"exec_device_id\":");
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 4));
      (void)bf_jbuf_append_s(pstOut, ",\"status\":");
      (void)bf_jbuf_append_json_str(pstOut, dm_db_col_text(pstS, 5));
      (void)bf_jbuf_append_c(pstOut, '}');
    }
    dm_db_finalize(pstS);
  }
  (void)bf_jbuf_append_s(pstOut, "],\"quota_cache\":[");
  for (u32I = 0u; u32I < 3u; u32I++)
  {
    bf_quota_info_st stQ;
    char acNum[160];
    memset(&stQ, 0, sizeof(stQ));
    (void)usage_quota_peek_cache(kVendors[u32I], &stQ);
    if (u32I > 0u)
      (void)bf_jbuf_append_c(pstOut, ',');
    (void)bf_jbuf_append_s(pstOut, "{\"vendor\":");
    (void)bf_jbuf_append_json_str(pstOut, kVendors[u32I]);
    (void)snprintf(
        acNum, sizeof(acNum),
        ",\"valid\":%s,\"stale\":%s,\"remaining_ratio\":%.4f,\"used_usd\":%.4f,"
        "\"limit_usd\":%.4f,\"reset_ms\":%lld,\"updated_ms\":%lld,\"plan\":",
        stQ.bValid ? "true" : "false", stQ.bStale ? "true" : "false",
        (isfinite(stQ.dRemainingRatio) && (stQ.dRemainingRatio >= 0.0)) ? stQ.dRemainingRatio : 0.0,
        isfinite(stQ.dUsedUsd) ? stQ.dUsedUsd : 0.0, isfinite(stQ.dLimitUsd) ? stQ.dLimitUsd : 0.0,
        (long long)stQ.i64ResetMs, (long long)stQ.i64UpdatedMs);
    (void)bf_jbuf_append_s(pstOut, acNum);
    (void)bf_jbuf_append_json_str(pstOut, stQ.acPlan);
    (void)bf_jbuf_append_c(pstOut, '}');
  }
  (void)bf_jbuf_append_c(pstOut, ']');
}

static void bf_boot__append_utilization_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                           dm_in bool_t bIncludeArchived, dm_io bf_jbuf_st *pstOut)
{
  int64 ai64Pids[64];
  uint32 u32Pcnt = 0u;
  uint32 u32I = 0u;
  uint32 u32Emitted = 0u;
  bf_proj_utilization_st stTopUtil;
  bool_t bHasTop = DM_FALSE;

  (void)bf_jbuf_append_s(pstOut, ",\"utilization_by_proj\":{");
  if (i64ProjID > 0)
  {
    ai64Pids[0] = i64ProjID;
    u32Pcnt = 1u;
  }
  else
  {
    (void)bf_ws_list_proj_ids_db(pstDb, bIncludeArchived, ai64Pids, 64u, &u32Pcnt);
  }
  for (u32I = 0u; u32I < u32Pcnt; u32I++)
  {
    bf_proj_utilization_st stU;
    char acKey[40];
    if (DM_OK != bf_chat_proj_utilization_compute_db(pstDb, ai64Pids[u32I], &stU))
      continue;
    (void)snprintf(acKey, sizeof(acKey), "%s\"%lld\":", (u32Emitted++ > 0u) ? "," : "",
                   (long long)ai64Pids[u32I]);
    (void)bf_jbuf_append_s(pstOut, acKey);
    (void)bf_chat_append_utilization_json(&stU, pstOut);
    if ((i64ProjID > 0) && (ai64Pids[u32I] == i64ProjID))
    {
      stTopUtil = stU;
      bHasTop = DM_TRUE;
    }
  }
  (void)bf_jbuf_append_c(pstOut, '}');
  if (DM_TRUE == bHasTop)
  {
    (void)bf_jbuf_append_s(pstOut, ",\"utilization\":");
    (void)bf_chat_append_utilization_json(&stTopUtil, pstOut);
  }
}

static int bf_boot__snapshot_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_boot_raw_job_st *pstJ = (bf_boot_raw_job_st *)pvUser;
  bf_cluster_status_st stCl;
  bf_jbuf_st stUnread;
  const char *pcLocal = g_stBfChatMgr.acLocalDeviceID;
  int iRc = DM_OK;

  memset(&stCl, 0, sizeof(stCl));
  (void)bf_cluster_status_get(&stCl);
  if ('\0' != stCl.acLocalDeviceID[0])
    pcLocal = stCl.acLocalDeviceID;
  iRc = bf_jbuf_init(&pstJ->stOut, 2048u, DM_MEM_TAG_SCENARIO);
  if (DM_OK != iRc)
    return iRc;
  iRc = bf_jbuf_init(&stUnread, 128u, DM_MEM_TAG_SCENARIO);
  if (DM_OK != iRc)
    return iRc;
  (void)bf_jbuf_append_s(&pstJ->stOut, "{\"server_now_ms\":");
  (void)bf_jbuf_append_i64(&pstJ->stOut, bf_now_utc_ms());
  (void)bf_jbuf_append_s(&pstJ->stOut, ",\"local_device_id\":");
  (void)bf_jbuf_append_json_str(&pstJ->stOut, pcLocal);
  (void)bf_jbuf_append_s(&pstJ->stOut, ",\"primary_device_id\":");
  (void)bf_jbuf_append_json_str(&pstJ->stOut, stCl.acPrimaryDeviceID);
  (void)bf_jbuf_append_s(&pstJ->stOut, ",\"cluster_epoch\":");
  (void)bf_jbuf_append_u64(&pstJ->stOut, stCl.u64ClusterEpoch);
  (void)bf_jbuf_append_s(&pstJ->stOut, ",\"projects\":");
  (void)bf_ws_append_projects_json_db(pstDb, pstJ->stBootIn.i64ProjID,
                                      pstJ->stBootIn.bIncludeArchived, &pstJ->stOut);
  bf_boot__append_bots_db(pstDb, pstJ->stBootIn.i64ProjID, &pstJ->stOut);
  bf_boot__append_convs_and_unread_db(pstDb, pstJ->stBootIn.i64ProjID, &pstJ->stOut, &stUnread);
  (void)bf_jbuf_append_s(&pstJ->stOut, ",\"nodes\":");
  if (DM_OK != bf_cluster_node_list_json_append(0, DM_FALSE, &pstJ->stOut))
    (void)bf_jbuf_append_s(&pstJ->stOut, "[]");
  bf_boot__append_active_turns_and_quota_db(pstDb, pstJ->stBootIn.i64ProjID, &pstJ->stOut);
  (void)bf_jbuf_append_s(&pstJ->stOut, ",\"unread_counts\":");
  (void)bf_jbuf_append_s(&pstJ->stOut, (NULL != stUnread.pcBuf) ? stUnread.pcBuf : "{}");
  bf_boot__append_utilization_db(pstDb, pstJ->stBootIn.i64ProjID, pstJ->stBootIn.bIncludeArchived,
                                 &pstJ->stOut);
  (void)bf_jbuf_append_c(&pstJ->stOut, '}');
  bf_jbuf_fini(&stUnread);
  return (DM_TRUE == pstJ->stOut.bOom) ? DM_ALLOC : DM_OK;
}

int bf_chat_bootstrap_snapshot_json(dm_in const bf_chat_bootstrap_in_st *pstIn,
                                    dm_in bf_chat_raw_json_cb pfDone, dm_io void *pvUser)
{
  bf_boot_raw_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (NULL == pfDone)
    return DM_INVALID;
  pstJ = (bf_boot_raw_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  if (NULL != pstIn)
    pstJ->stBootIn = *pstIn;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_boot__snapshot_db_job, bf_boot__raw_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

/* ======================== 5940 bot.dynamic.list ======================== */

static int bf_boot__dynamic_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_boot_raw_job_st *pstJ = (bf_boot_raw_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  uint32 u32Lim = pstJ->stDynIn.u32Limit;
  uint32 u32Cnt = 0u;
  bool_t bHasMore = DM_FALSE;
  int64 i64LastTs = 0;
  int64 i64LastID = 0;
  int iRc = DM_OK;

  if (0u == u32Lim)
    u32Lim = 30u;
  if (u32Lim > 100u)
    u32Lim = 100u;
  iRc = bf_jbuf_init(&pstJ->stOut, 1024u, DM_MEM_TAG_SCENARIO);
  if (DM_OK != iRc)
    return iRc;
  (void)bf_jbuf_append_s(&pstJ->stOut, "{\"items\":[");
  iRc =
      dm_db_prep(pstDb,
                 "SELECT t.id,t.bot_id,t.conv_id,t.status,t.started_ms,t.finished_ms,"
                 "COALESCE(c.title,''),COALESCE(m.body_text,'') "
                 "FROM chat_turn t LEFT JOIN chat_conv c ON c.id=t.conv_id "
                 "LEFT JOIN chat_msg m ON m.id=t.reply_msg_id "
                 "WHERE (?1<=0 OR t.proj_id=?1) AND (?2<=0 OR t.bot_id=?2) "
                 "AND (?3<=0 OR COALESCE(NULLIF(t.finished_ms,0),t.started_ms)<?3 "
                 "     OR (COALESCE(NULLIF(t.finished_ms,0),t.started_ms)=?3 AND t.id<?4)) "
                 "ORDER BY COALESCE(NULLIF(t.finished_ms,0),t.started_ms) DESC,t.id DESC LIMIT ?5;",
                 &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->stDynIn.i64ProjID);
    (void)dm_db_bind_int64(pstS, 2, pstJ->stDynIn.i64BotID);
    (void)dm_db_bind_int64(pstS, 3, pstJ->stDynIn.i64BeforeTsMs);
    (void)dm_db_bind_int64(pstS, 4, pstJ->stDynIn.i64BeforeID);
    (void)dm_db_bind_int(pstS, 5, (int)(u32Lim + 1u));
    while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
    {
      int64 i64ID = dm_db_col_int64(pstS, 0);
      int64 i64StMs = dm_db_col_int64(pstS, 4);
      int64 i64FinMs = dm_db_col_int64(pstS, 5);
      int64 i64Ts = (i64FinMs > 0) ? i64FinMs : i64StMs;
      int64 i64Elap = ((i64FinMs > 0) && (i64FinMs >= i64StMs)) ? (i64FinMs - i64StMs) : 0;
      char acHead[160];
      if (u32Cnt >= u32Lim)
      {
        bHasMore = DM_TRUE;
        break;
      }
      if (u32Cnt++ > 0u)
        (void)bf_jbuf_append_c(&pstJ->stOut, ',');
      (void)snprintf(
          acHead, sizeof(acHead),
          "{\"id\":%lld,\"kind\":\"turn\",\"bot_id\":%lld,\"conv_id\":%lld,\"task_id\":0,"
          "\"ts_ms\":%lld,\"elapsed_ms\":%lld,\"status\":",
          (long long)i64ID, (long long)dm_db_col_int64(pstS, 1),
          (long long)dm_db_col_int64(pstS, 2), (long long)i64Ts, (long long)i64Elap);
      (void)bf_jbuf_append_s(&pstJ->stOut, acHead);
      (void)bf_jbuf_append_json_str(&pstJ->stOut, dm_db_col_text(pstS, 3));
      (void)bf_jbuf_append_s(&pstJ->stOut, ",\"title\":");
      (void)bf_jbuf_append_json_str(&pstJ->stOut, dm_db_col_text(pstS, 6));
      (void)bf_jbuf_append_s(&pstJ->stOut, ",\"summary\":");
      (void)bf_jbuf_append_json_str(&pstJ->stOut, dm_db_col_text(pstS, 7));
      (void)bf_jbuf_append_c(&pstJ->stOut, '}');
      i64LastTs = i64Ts;
      i64LastID = i64ID;
    }
    dm_db_finalize(pstS);
    if ((DM_DB_DONE == iRc) || (DM_DB_ROW == iRc))
      iRc = DM_OK;
  }
  if (DM_TRUE == bHasMore)
  {
    char acCur[96];
    (void)snprintf(
        acCur, sizeof(acCur),
        "],\"next_cursor\":{\"before_ts_ms\":%lld,\"before_id\":%lld},\"has_more\":true}",
        (long long)i64LastTs, (long long)i64LastID);
    (void)bf_jbuf_append_s(&pstJ->stOut, acCur);
  }
  else
  {
    (void)bf_jbuf_append_s(&pstJ->stOut, "],\"next_cursor\":null,\"has_more\":false}");
  }
  return (DM_OK == iRc) ? ((DM_TRUE == pstJ->stOut.bOom) ? DM_ALLOC : DM_OK) : iRc;
}

int bf_chat_bot_dynamic_list_json(dm_in const bf_chat_dynamic_in_st *pstIn,
                                  dm_in bf_chat_raw_json_cb pfDone, dm_io void *pvUser)
{
  bf_boot_raw_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (NULL == pfDone)
    return DM_INVALID;
  pstJ = (bf_boot_raw_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  if (NULL != pstIn)
    pstJ->stDynIn = *pstIn;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_boot__dynamic_db_job, bf_boot__raw_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

/* ======================== 5941 bot.library.list ======================== */

static bool_t bf_boot__lib_matches_cat(dm_in const char *pcCat, dm_in const char *pcMime,
                                       dm_in const char *pcExt)
{
  bool_t bImg = bf_boot__is_image_media(pcMime, pcExt);
  if ((NULL == pcCat) || ('\0' == pcCat[0]) || (0 == strcmp(pcCat, "all")))
    return DM_TRUE;
  if (0 == strcmp(pcCat, "image"))
    return bImg;
  if (0 == strcmp(pcCat, "file"))
    return (DM_FALSE == bImg) ? DM_TRUE : DM_FALSE;
  return DM_TRUE;
}

static int bf_boot__library_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_boot_raw_job_st *pstJ = (bf_boot_raw_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  uint32 u32Lim = pstJ->stLibIn.u32Limit;
  uint32 u32Emitted = 0u;
  bool_t bHasMore = DM_FALSE;
  int64 i64LastMsgID = 0;
  int iRc = DM_OK;

  if (0u == u32Lim)
    u32Lim = 40u;
  if (u32Lim > 100u)
    u32Lim = 100u;
  iRc = bf_jbuf_init(&pstJ->stOut, 1024u, DM_MEM_TAG_SCENARIO);
  if (DM_OK != iRc)
    return iRc;
  (void)bf_jbuf_append_s(&pstJ->stOut, "{\"items\":[");
  iRc = dm_db_prep(
      pstDb,
      "SELECT m.id,m.attachments_json,m.origin_device_id,m.created_ms "
      "FROM chat_msg m JOIN chat_conv c ON c.id=m.conv_id "
      "LEFT JOIN chat_conv_member cm ON cm.conv_id=m.conv_id AND cm.bot_id=?2 "
      "WHERE m.attachments_json!='' AND m.attachments_json!='[]' AND m.queue_state!='WITHDRAWN' "
      "AND (?1<=0 OR c.proj_id=?1) "
      "AND (?2<=0 OR m.sender_bot_id=?2 OR cm.bot_id IS NOT NULL) "
      "AND (?3<=0 OR m.id<?3) ORDER BY m.id DESC LIMIT 200;",
      &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->stLibIn.i64ProjID);
    (void)dm_db_bind_int64(pstS, 2, pstJ->stLibIn.i64BotID);
    (void)dm_db_bind_int64(pstS, 3, pstJ->stLibIn.i64BeforeID);
    while ((DM_DB_ROW == (iRc = dm_db_step(pstS))) && (DM_FALSE == bHasMore))
    {
      int64 i64MsgID = dm_db_col_int64(pstS, 0);
      const char *pcAtt = dm_db_col_text(pstS, 1);
      const char *pcOrig = dm_db_col_text(pstS, 2);
      int64 i64Cms = dm_db_col_int64(pstS, 3);
      dm_json_doc_t *pstDoc = dm_json_read(pcAtt, strlen(pcAtt), 0u, NULL);
      uint32 u32I = 0u;
      if (NULL == pstDoc)
        continue;
      for (u32I = 0u; u32I < (uint32)dm_json_arr_size(dm_json_doc_root(pstDoc)); u32I++)
      {
        const dm_json_val_t *pstIt = dm_json_arr_get(dm_json_doc_root(pstDoc), u32I);
        char acExt[16];
        const char *pcMime = NULL;
        if ((NULL == pstIt) || (DM_JSON_OBJ != dm_json_val_type(pstIt)))
          continue;
        pcMime = dm_json_str(pstIt, "/mime_type", dm_json_str(pstIt, "/mime", ""));
        bf_boot__extract_ext(dm_json_str(pstIt, "/name", ""), dm_json_str(pstIt, "/path", ""),
                             acExt, sizeof(acExt));
        if (DM_FALSE == bf_boot__lib_matches_cat(pstJ->stLibIn.acCategory, pcMime, acExt))
          continue;
        if (u32Emitted >= u32Lim)
        {
          bHasMore = DM_TRUE;
          break;
        }
        bf_boot__append_one_attach(&pstJ->stOut, pstIt, g_stBfChatMgr.acLocalDeviceID, pcOrig,
                                   i64MsgID, i64Cms, (u32Emitted > 0u));
        u32Emitted++;
        i64LastMsgID = i64MsgID;
      }
      dm_json_doc_free(pstDoc);
    }
    dm_db_finalize(pstS);
    if ((DM_DB_DONE == iRc) || (DM_DB_ROW == iRc))
      iRc = DM_OK;
  }
  if (DM_TRUE == bHasMore)
  {
    char acTail[64];
    (void)snprintf(acTail, sizeof(acTail), "],\"next_cursor\":%lld,\"has_more\":true}",
                   (long long)i64LastMsgID);
    (void)bf_jbuf_append_s(&pstJ->stOut, acTail);
  }
  else
  {
    (void)bf_jbuf_append_s(&pstJ->stOut, "],\"next_cursor\":null,\"has_more\":false}");
  }
  return (DM_OK == iRc) ? ((DM_TRUE == pstJ->stOut.bOom) ? DM_ALLOC : DM_OK) : iRc;
}

int bf_chat_bot_library_list_json(dm_in const bf_chat_library_in_st *pstIn,
                                  dm_in bf_chat_raw_json_cb pfDone, dm_io void *pvUser)
{
  bf_boot_raw_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (NULL == pfDone)
    return DM_INVALID;
  pstJ = (bf_boot_raw_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  if (NULL != pstIn)
    pstJ->stLibIn = *pstIn;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_boot__library_db_job, bf_boot__raw_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}
