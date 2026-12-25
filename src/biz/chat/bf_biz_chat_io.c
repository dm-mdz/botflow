/**
 ******************************************************************************
 * @file    bf_biz_chat_io.c
 * @brief   B2 对话数据旧版/快照幂等导入实现（P0-6 & P1-3）：
 *          严格遵循 BF-ARCH-02 表写隔离（仅写 biz/chat 独占表），在 DB 线程事务内
 *          原子完成 chat_role/chat_group/chat_bot/chat_conv/chat_msg/chat_mem 导入，
 *          依托 chat_legacy_map 实现多批幂等去重，严禁导入任何敏感凭据。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.io"

#include "bf_biz_chat_io_priv.h"
#include "svc/catalog/bf_catalog_gen.h"

#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool_t bf_cio__is_valid_uid(dm_in const char *pcUid)
{
  size_t uLen = 0u;
  size_t uI = 0u;

  if (NULL == pcUid)
    return DM_FALSE;
  uLen = strlen(pcUid);
  if ((0u == uLen) || (uLen >= BF_CHAT_UID_CAP))
    return DM_FALSE;
  for (uI = 0u; uI < uLen; uI++)
  {
    unsigned char u8C = (unsigned char)pcUid[uI];
    if ((u8C < 0x21u) || (u8C > 0x7Eu))
      return DM_FALSE;
  }
  return DM_TRUE;
}

static int bf_cio__get_flag_ptr(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr,
                                dm_in int iDef)
{
  int64 i64V = dm_json_int(pstRoot, pcPtr, INT64_MIN);
  if (INT64_MIN != i64V)
    return (0 != i64V) ? 1 : 0;
  if (0 != iDef)
    return (DM_FALSE == dm_json_bool(pstRoot, pcPtr, DM_TRUE)) ? 0 : 1;
  return (DM_TRUE == dm_json_bool(pstRoot, pcPtr, DM_FALSE)) ? 1 : 0;
}

static const char *bf_cio__validate_avatar_json(dm_in const char *pcRaw)
{
  dm_json_doc_t *pstDoc = NULL;
  const char *pcNorm = bf_chat__normalize_avatar_json(pcRaw);
  size_t uLen = 0u;
  int iErr = DM_OK;

  if ((NULL == pcNorm) || ('{' != pcNorm[0]))
    return BF_CHAT_DEFAULT_AVATAR_JSON;
  uLen = strlen(pcNorm);
  if (uLen >= 512u)
    return BF_CHAT_DEFAULT_AVATAR_JSON;
  pstDoc = dm_json_read(pcNorm, uLen, 512u, &iErr);
  if (NULL == pstDoc)
    return BF_CHAT_DEFAULT_AVATAR_JSON;
  dm_json_doc_free(pstDoc);
  return pcNorm;
}

static void bf_cio__gen_uid(dm_in const char *pcPrefix, dm_out char *pcOut, dm_in size_t uCap)
{
  char acUuid[64];
  memset(acUuid, 0, sizeof(acUuid));
  bf_chat__gen_uuid(acUuid, sizeof(acUuid));
  (void)snprintf(pcOut, uCap, "%s_%s", (NULL != pcPrefix) ? pcPrefix : "id", acUuid);
}

static bool_t bf_cio__vendor_valid(dm_in const char *pcVendor)
{
  uint32 u32I = 0u;
  if ((NULL == pcVendor) || ('\0' == pcVendor[0]))
    return DM_FALSE;
  for (u32I = 0u; u32I < BF_VENDOR_COUNT; u32I++)
  {
    if (0 == strcmp(g_astBfVendors[u32I].pcID, pcVendor))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_cio__get_str_or_int(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr,
                                     dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcS = NULL;
  int64 i64V = 0;

  if ((NULL == pstRoot) || (NULL == pcPtr) || (NULL == pcOut) || (0u == uCap))
    return DM_FALSE;
  pcOut[0] = '\0';
  pcS = dm_json_str(pstRoot, pcPtr, NULL);
  if ((NULL != pcS) && ('\0' != pcS[0]))
  {
    bf_chat__copy_str(pcOut, uCap, pcS);
    return DM_TRUE;
  }
  i64V = dm_json_int(pstRoot, pcPtr, INT64_MIN);
  if (INT64_MIN != i64V)
  {
    (void)snprintf(pcOut, uCap, "%lld", (long long)i64V);
    return DM_TRUE;
  }
  return DM_FALSE;
}

static int64 bf_cio__arr_int(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                             dm_in const char *pcArr, dm_in uint32 u32I, dm_in const char *pcKey,
                             dm_in int64 i64Def)
{
  char acPtr[112];
  (void)snprintf(acPtr, sizeof(acPtr), "%s/%s/%u/%s", pcBase, pcArr, (unsigned)u32I, pcKey);
  return dm_json_int(pstRoot, acPtr, i64Def);
}

static int bf_cio__arr_flag(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                            dm_in const char *pcArr, dm_in uint32 u32I, dm_in const char *pcKey,
                            dm_in int iDef)
{
  char acPtr[112];
  (void)snprintf(acPtr, sizeof(acPtr), "%s/%s/%u/%s", pcBase, pcArr, (unsigned)u32I, pcKey);
  return bf_cio__get_flag_ptr(pstRoot, acPtr, iDef);
}

static const char *bf_cio__arr_str(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                                   dm_in const char *pcArr, dm_in uint32 u32I,
                                   dm_in const char *pcKey, dm_in const char *pcDef)
{
  char acPtr[112];
  (void)snprintf(acPtr, sizeof(acPtr), "%s/%s/%u/%s", pcBase, pcArr, (unsigned)u32I, pcKey);
  return dm_json_str(pstRoot, acPtr, pcDef);
}

bool_t bf_cio__pick_key3(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                         dm_in const char *pcArr, dm_in uint32 u32I, dm_in const char *pcK1,
                         dm_in const char *pcK2, dm_in const char *pcK3, dm_out char *pcOut,
                         dm_in size_t uCap)
{
  const char *apcKeys[3];
  char acPtr[112];
  uint32 u32K = 0u;

  apcKeys[0] = pcK1;
  apcKeys[1] = pcK2;
  apcKeys[2] = pcK3;
  pcOut[0] = '\0';
  for (u32K = 0u; u32K < 3u; u32K++)
  {
    if (NULL == apcKeys[u32K])
      continue;
    (void)snprintf(acPtr, sizeof(acPtr), "%s/%s/%u/%s", pcBase, pcArr, (unsigned)u32I,
                   apcKeys[u32K]);
    if (DM_TRUE == bf_cio__get_str_or_int(pstRoot, acPtr, pcOut, uCap))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static const char *bf_cio__pick_str4(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                                     dm_in const char *pcArr, dm_in uint32 u32I,
                                     dm_in const char *pcK1, dm_in const char *pcK2,
                                     dm_in const char *pcK3, dm_in const char *pcK4)
{
  const char *apcKeys[4] = {pcK1, pcK2, pcK3, pcK4};
  uint32 u32K = 0u;

  for (u32K = 0u; u32K < 4u; u32K++)
  {
    const char *pcV = NULL;
    if (NULL == apcKeys[u32K])
      continue;
    pcV = bf_cio__arr_str(pstRoot, pcBase, pcArr, u32I, apcKeys[u32K], NULL);
    if (NULL != pcV)
      return pcV;
  }
  return NULL;
}

bool_t bf_cio__pick_obj_key3(dm_in const dm_json_val_t *pstObj, dm_in const char *pcP1,
                             dm_in const char *pcP2, dm_in const char *pcP3, dm_out char *pcOut,
                             dm_in size_t uCap)
{
  const char *apcPtrs[3] = {pcP1, pcP2, pcP3};
  uint32 u32K = 0u;

  pcOut[0] = '\0';
  for (u32K = 0u; u32K < 3u; u32K++)
  {
    if ((NULL != apcPtrs[u32K]) &&
        (DM_TRUE == bf_cio__get_str_or_int(pstObj, apcPtrs[u32K], pcOut, uCap)))
      return DM_TRUE;
  }
  return DM_FALSE;
}

const char *bf_cio__pick_obj_str4(dm_in const dm_json_val_t *pstObj, dm_in const char *pcP1,
                                  dm_in const char *pcP2, dm_in const char *pcP3,
                                  dm_in const char *pcP4)
{
  const char *apcPtrs[4] = {pcP1, pcP2, pcP3, pcP4};
  uint32 u32K = 0u;

  for (u32K = 0u; u32K < 4u; u32K++)
  {
    const char *pcV = (NULL != apcPtrs[u32K]) ? dm_json_str(pstObj, apcPtrs[u32K], NULL) : NULL;
    if (NULL != pcV)
      return pcV;
  }
  return NULL;
}

const char *bf_cio__normalize_msg_sender(dm_in const dm_json_val_t *pstMsg,
                                         dm_in int64 i64SenderBotID)
{
  const char *apcPtrs[3] = {"/sender_type", "/sender", "/role"};
  const char *pcSender = NULL;
  uint32 u32K = 0u;

  for (u32K = 0u; u32K < 3u; u32K++)
  {
    pcSender = dm_json_str(pstMsg, apcPtrs[u32K], NULL);
    if ((NULL != pcSender) && ('\0' != pcSender[0]))
      break;
  }
  if ((NULL == pcSender) || ('\0' == pcSender[0]))
    return (i64SenderBotID > 0) ? "bot" : "human";
  if (0 == strcmp(pcSender, "assistant"))
    return "bot";
  if (0 == strcmp(pcSender, "user"))
    return "human";
  if ((0 != strcmp(pcSender, "human")) && (0 != strcmp(pcSender, "bot")) &&
      (0 != strcmp(pcSender, "system")))
    return (i64SenderBotID > 0) ? "bot" : "human";
  return pcSender;
}

static int64 bf_cio__db_map_get(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                dm_in const char *pcType, dm_in const char *pcKey)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64ID = 0;

  if ((NULL == pstDb) || (NULL == pcTag) || (NULL == pcType) || (NULL == pcKey) ||
      ('\0' == pcKey[0]))
  {
    return 0;
  }
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT new_id FROM chat_legacy_map "
                          "WHERE source_tag=?1 AND entity_type=?2 AND legacy_key=?3;",
                          &pstStmt))
  {
    return 0;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcTag, -1);
  (void)dm_db_bind_text(pstStmt, 2, pcType, -1);
  (void)dm_db_bind_text(pstStmt, 3, pcKey, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i64ID = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  return i64ID;
}

int64 bf_chat_legacy_map_get_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                dm_in const char *pcType, dm_in const char *pcKey)
{
  return bf_cio__db_map_get(pstDb, pcTag, pcType, pcKey);
}

static int bf_cio__db_map_put(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                              dm_in const char *pcType, dm_in const char *pcKey,
                              dm_in int64 i64NewID, dm_in int64 i64NowMs)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if ((NULL == pcKey) || ('\0' == pcKey[0]) || (i64NewID <= 0))
    return DM_OK;
  iRc = dm_db_prep(pstDb,
                   "INSERT OR REPLACE INTO chat_legacy_map("
                   "source_tag, entity_type, legacy_key, new_id, imported_ms) "
                   "VALUES(?1, ?2, ?3, ?4, ?5);",
                   &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_text(pstStmt, 1, pcTag, -1);
  (void)dm_db_bind_text(pstStmt, 2, pcType, -1);
  (void)dm_db_bind_text(pstStmt, 3, pcKey, -1);
  (void)dm_db_bind_int64(pstStmt, 4, i64NewID);
  (void)dm_db_bind_int64(pstStmt, 5, i64NowMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

static int64 bf_cio__db_find_id_by_uid(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                       dm_in const char *pcUid)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64ID = 0;

  if ((NULL == pstDb) || (NULL == pcSql) || (DM_FALSE == bf_cio__is_valid_uid(pcUid)))
    return 0;
  if (DM_OK != dm_db_prep(pstDb, pcSql, &pstStmt))
    return 0;
  (void)dm_db_bind_text(pstStmt, 1, pcUid, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
    i64ID = dm_db_col_int64(pstStmt, 0);
  dm_db_finalize(pstStmt);
  return i64ID;
}

int bf_cio__db_map_put_alias(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                             dm_in const char *pcType, dm_in const char *pcKey,
                             dm_in const char *pcUidOpt, dm_in int64 i64ID, dm_in int64 i64NowMs)
{
  int iRc = bf_cio__db_map_put(pstDb, pcTag, pcType, pcKey, i64ID, i64NowMs);
  if ((DM_OK == iRc) && (DM_TRUE == bf_cio__is_valid_uid(pcUidOpt)) &&
      ((NULL == pcKey) || (0 != strcmp(pcUidOpt, pcKey))))
  {
    iRc = bf_cio__db_map_put(pstDb, pcTag, pcType, pcUidOpt, i64ID, i64NowMs);
  }
  return iRc;
}

int64 bf_cio__db_resolve_entity(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                dm_in const char *pcType, dm_in const char *pcRef,
                                dm_in const char *pcUidSql)
{
  int64 i64ID = bf_cio__db_map_get(pstDb, pcTag, pcType, pcRef);
  if (i64ID > 0)
    return i64ID;
  if (DM_TRUE == bf_cio__is_valid_uid(pcRef))
    return bf_cio__db_find_id_by_uid(pstDb, pcUidSql, pcRef);
  return 0;
}

int bf_cio__db_dedup_or_alloc_uid(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                  dm_in const char *pcType, dm_in const char *pcPrefix,
                                  dm_in const char *pcKey, dm_in const char *pcSrcUid,
                                  dm_in const char *pcUidSql, dm_in int64 i64NowMs,
                                  dm_io bf_chat_import_counts_st *pstCnt, dm_out char *pcUidOut,
                                  dm_in size_t uUidCap)
{
  if (bf_cio__db_map_get(pstDb, pcTag, pcType, pcKey) > 0)
  {
    pstCnt->u32SkippedDups++;
    return 1;
  }
  if (DM_TRUE == bf_cio__is_valid_uid(pcSrcUid))
  {
    int64 i64Exist = bf_cio__db_find_id_by_uid(pstDb, pcUidSql, pcSrcUid);
    if (i64Exist > 0)
    {
      int iRc = bf_cio__db_map_put_alias(pstDb, pcTag, pcType, pcKey, pcSrcUid, i64Exist, i64NowMs);
      pstCnt->u32SkippedDups++;
      return (DM_OK == iRc) ? 1 : iRc;
    }
    bf_chat__copy_str(pcUidOut, uUidCap, pcSrcUid);
    return 0;
  }
  bf_cio__gen_uid(pcPrefix, pcUidOut, uUidCap);
  return 0;
}

static int64 bf_cio__db_find_proj_by_uid(dm_in dm_db_st *pstDb, dm_in const char *pcProjUid)
{
  dm_stmt_st *pstStmt = NULL;
  int64 i64ID = 0;

  if ((NULL == pstDb) || (NULL == pcProjUid) || ('\0' == pcProjUid[0]))
    return 0;
  if (DM_OK != dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstStmt))
  {
    return 0;
  }
  (void)dm_db_bind_text(pstStmt, 1, pcProjUid, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    i64ID = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  return i64ID;
}

static int64 bf_cio__db_resolve_proj_id(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                        dm_in const char *pcProjRef)
{
  int64 i64ID = 0;
  char acSynth[256];

  if ((NULL == pcProjRef) || ('\0' == pcProjRef[0]))
    return 0;
  i64ID = bf_cio__db_map_get(pstDb, pcTag, "proj", pcProjRef);
  if (i64ID > 0)
    return i64ID;
  i64ID = bf_cio__db_find_proj_by_uid(pstDb, pcProjRef);
  if (i64ID > 0)
    return i64ID;
  (void)snprintf(acSynth, sizeof(acSynth), "leg_%s_%s", pcTag, pcProjRef);
  i64ID = bf_cio__db_find_proj_by_uid(pstDb, acSynth);
  if (i64ID > 0)
    return i64ID;
  return 0;
}

static int bf_cio__db_seed_proj_map(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                    dm_in const dm_json_val_t *pstRoot, dm_in int64 i64NowMs)
{
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_CHAT_IO_MAX_ITEMS); u32I++)
  {
    char acUid[128];
    char acLeg[128];
    char acSynth[256];
    int64 i64ProjID = 0;
    bool_t bHasUid = DM_FALSE;
    bool_t bHasLeg = DM_FALSE;

    bHasUid = bf_cio__pick_key3(pstRoot, "", "projects", u32I, "proj_uid", NULL, NULL, acUid,
                                sizeof(acUid));
    bHasLeg = bf_cio__pick_key3(pstRoot, "", "projects", u32I, "legacy_id", "id", NULL, acLeg,
                                sizeof(acLeg));
    if ((DM_FALSE == bHasUid) && (DM_FALSE == bHasLeg))
      break;

    if (DM_TRUE == bHasUid)
      i64ProjID = bf_cio__db_find_proj_by_uid(pstDb, acUid);
    if ((i64ProjID <= 0) && (DM_TRUE == bHasLeg))
    {
      (void)snprintf(acSynth, sizeof(acSynth), "leg_%s_%s", pcTag, acLeg);
      i64ProjID = bf_cio__db_find_proj_by_uid(pstDb, acSynth);
    }
    if (i64ProjID > 0)
    {
      if (DM_TRUE == bHasUid)
        iRc = bf_cio__db_map_put(pstDb, pcTag, "proj", acUid, i64ProjID, i64NowMs);
      if ((DM_OK == iRc) && (DM_TRUE == bHasLeg))
        iRc = bf_cio__db_map_put(pstDb, pcTag, "proj", acLeg, i64ProjID, i64NowMs);
    }
  }
  return iRc;
}

static int bf_cio__db_import_roles(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                   dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                                   dm_in int64 i64NowMs, dm_io bf_chat_import_counts_st *pstCnt)
{
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_CHAT_IO_MAX_ITEMS); u32I++)
  {
    char acKey[128];
    char acProj[128];
    char acUid[128];
    const char *pcName = bf_cio__arr_str(pstRoot, pcBase, "roles", u32I, "name", NULL);
    const char *pcSrcUid = bf_cio__arr_str(pstRoot, pcBase, "roles", u32I, "role_uid", NULL);
    const char *pcPrompt = NULL;
    int64 i64ProjID = 0;
    int64 i64NewID = 0;
    dm_stmt_st *pstStmt = NULL;

    (void)bf_cio__pick_key3(pstRoot, pcBase, "roles", u32I, "legacy_id", "role_uid", "id", acKey,
                            sizeof(acKey));
    if ((NULL == pcName) && ('\0' == acKey[0]))
      break;
    if ((NULL == pcName) || ('\0' == pcName[0]))
      continue;
    if ('\0' == acKey[0])
      (void)snprintf(acKey, sizeof(acKey), "role_%u", (unsigned)u32I);
    {
      int iDedup = bf_cio__db_dedup_or_alloc_uid(pstDb, pcTag, "role", "role", acKey, pcSrcUid,
                                                 "SELECT id FROM chat_role WHERE role_uid=?1;",
                                                 i64NowMs, pstCnt, acUid, sizeof(acUid));
      if (iDedup < 0)
        return iDedup;
      if (iDedup > 0)
        continue;
    }

    (void)bf_cio__pick_key3(pstRoot, pcBase, "roles", u32I, "proj_legacy_id", "proj_uid", "proj_id",
                            acProj, sizeof(acProj));
    i64ProjID = bf_cio__db_resolve_proj_id(pstDb, pcTag, acProj);

    pcPrompt =
        bf_cio__pick_str4(pstRoot, pcBase, "roles", u32I, "role_prompt", "prompt", NULL, NULL);
    if (NULL == pcPrompt)
      pcPrompt = "";

    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_role(role_uid, proj_id, name, role_prompt, created_ms, "
                     "updated_ms) VALUES(?1, ?2, ?3, ?4, ?5, ?5);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
      (void)dm_db_bind_text(pstStmt, 3, pcName, -1);
      (void)dm_db_bind_text(pstStmt, 4, (NULL != pcPrompt) ? pcPrompt : "", -1);
      (void)dm_db_bind_int64(pstStmt, 5, i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
    if (DM_OK == iRc)
    {
      i64NewID = dm_db_last_rowid(pstDb);
      iRc = bf_cio__db_map_put_alias(pstDb, pcTag, "role", acKey, pcSrcUid, i64NewID, i64NowMs);
      pstCnt->u32Roles++;
    }
  }
  return iRc;
}

static int64 bf_cio__db_find_group_by_name(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                           dm_in const char *pcName)
{
  dm_stmt_st *pstSel = NULL;
  int64 i64ID = 0;

  if (DM_OK !=
      dm_db_prep(pstDb, "SELECT id FROM chat_group WHERE proj_id=?1 AND name=?2;", &pstSel))
    return 0;
  (void)dm_db_bind_int64(pstSel, 1, i64ProjID);
  (void)dm_db_bind_text(pstSel, 2, pcName, -1);
  if (DM_DB_ROW == dm_db_step(pstSel))
    i64ID = dm_db_col_int64(pstSel, 0);
  dm_db_finalize(pstSel);
  return i64ID;
}

static int bf_cio__db_import_groups(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                    dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                                    dm_in int64 i64NowMs, dm_io bf_chat_import_counts_st *pstCnt)
{
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_CHAT_IO_MAX_ITEMS); u32I++)
  {
    char acKey[128];
    char acProj[128];
    char acUid[128];
    const char *pcName = bf_cio__arr_str(pstRoot, pcBase, "groups", u32I, "name", NULL);
    const char *pcSrcUid = bf_cio__arr_str(pstRoot, pcBase, "groups", u32I, "group_uid", NULL);
    int64 i64ProjID = 0;
    int64 i64Exist = 0;
    int64 i64NewID = 0;
    int iDedup = 0;
    dm_stmt_st *pstStmt = NULL;

    (void)bf_cio__pick_key3(pstRoot, pcBase, "groups", u32I, "legacy_id", "group_uid", "id", acKey,
                            sizeof(acKey));
    if ((NULL == pcName) && ('\0' == acKey[0]))
      break;
    if ((NULL == pcName) || ('\0' == pcName[0]))
      continue;
    if ('\0' == acKey[0])
      (void)snprintf(acKey, sizeof(acKey), "grp_%u", (unsigned)u32I);
    iDedup = bf_cio__db_dedup_or_alloc_uid(pstDb, pcTag, "group", "grp", acKey, pcSrcUid,
                                           "SELECT id FROM chat_group WHERE group_uid=?1;",
                                           i64NowMs, pstCnt, acUid, sizeof(acUid));
    if (iDedup < 0)
      return iDedup;
    if (iDedup > 0)
      continue;

    (void)bf_cio__pick_key3(pstRoot, pcBase, "groups", u32I, "proj_legacy_id", "proj_uid",
                            "proj_id", acProj, sizeof(acProj));
    i64ProjID = bf_cio__db_resolve_proj_id(pstDb, pcTag, acProj);
    if (i64ProjID <= 0)
      continue;
    i64Exist = bf_cio__db_find_group_by_name(pstDb, i64ProjID, pcName);
    if (i64Exist > 0)
    {
      iRc = bf_cio__db_map_put_alias(pstDb, pcTag, "group", acKey, pcSrcUid, i64Exist, i64NowMs);
      pstCnt->u32SkippedDups++;
      continue;
    }

    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_group("
                     "group_uid, proj_id, name, collapsed, sort_order, created_ms, updated_ms) "
                     "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?6);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
      (void)dm_db_bind_text(pstStmt, 3, pcName, -1);
      (void)dm_db_bind_int(pstStmt, 4,
                           bf_cio__arr_flag(pstRoot, pcBase, "groups", u32I, "collapsed", 0));
      (void)dm_db_bind_int(
          pstStmt, 5,
          (int)bf_cio__arr_int(pstRoot, pcBase, "groups", u32I, "sort_order", (int64)u32I));
      (void)dm_db_bind_int64(pstStmt, 6, i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
    if (DM_OK == iRc)
    {
      i64NewID = dm_db_last_rowid(pstDb);
      iRc = bf_cio__db_map_put_alias(pstDb, pcTag, "group", acKey, pcSrcUid, i64NewID, i64NowMs);
      pstCnt->u32Groups++;
    }
  }
  return iRc;
}

int bf_cio__db_upsert_bot_mem(dm_in dm_db_st *pstDb, dm_in int64 i64BotID, dm_in const char *pcMem,
                              dm_in int64 i64NowMs, dm_io bf_chat_import_counts_st *pstCnt)
{
  dm_stmt_st *pstStmt = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  if ((i64BotID <= 0) || (NULL == pcMem) || ('\0' == pcMem[0]))
    return DM_OK;
  uLen = strlen(pcMem);
  if (uLen > BF_CHAT_IO_MAX_MEM_BYTES)
    uLen = BF_CHAT_IO_MAX_MEM_BYTES;
  iRc = dm_db_prep(pstDb,
                   "INSERT OR REPLACE INTO chat_mem_bot(bot_id, content, updated_ms) "
                   "VALUES(?1, ?2, ?3);",
                   &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstStmt, 1, i64BotID);
  (void)dm_db_bind_text(pstStmt, 2, pcMem, (int)uLen);
  (void)dm_db_bind_int64(pstStmt, 3, i64NowMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_OK == iRc)
    pstCnt->u32Mems++;
  return iRc;
}

typedef struct bf_cio_bot_meta
{
  const char *pcUid;
  const char *pcName;
  const char *pcRoleName;
  const char *pcAvatarJson;
  const char *pcLocalDev;
  const char *pcVendor;
  const char *pcModel;
  const char *pcEffort;
  int iPinned;
  int iHidden;
  int iSortOrder;
  int iHandoffSummary;
  const char *pcParentBotUid;
  int iEphemeral;
  int64 i64RetiredMs;
  const char *pcOrgRole;
  uint32 u32VaultFillMask;
} bf_cio_bot_meta_st;

static int bf_cio__db_insert_bot_and_bind(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                          dm_in int64 i64RoleID, dm_in int64 i64GroupID,
                                          dm_in const bf_cio_bot_meta_st *pstMeta,
                                          dm_in int64 i64NowMs, dm_out int64 *pi64BotIDOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_bot("
                   "bot_uid, proj_id, role_id, group_id, name, role_name, avatar_json, pinned, "
                   "hidden, sort_order, handoff_summary, exec_device_id, bind_epoch, "
                   "created_ms, updated_ms, parent_bot_uid, ephemeral, retired_ms, org_role, "
                   "vault_fill_mask) "
                   "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,1,?13,?13,?14,?15,?16,?17,?18);",
                   &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_text(pstStmt, 1, pstMeta->pcUid, -1);
  (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
  (void)dm_db_bind_int64(pstStmt, 3, i64RoleID);
  (void)dm_db_bind_int64(pstStmt, 4, i64GroupID);
  (void)dm_db_bind_text(pstStmt, 5, pstMeta->pcName, -1);
  (void)dm_db_bind_text(pstStmt, 6, (NULL != pstMeta->pcRoleName) ? pstMeta->pcRoleName : "", -1);
  (void)dm_db_bind_text(pstStmt, 7, pstMeta->pcAvatarJson, -1);
  (void)dm_db_bind_int(pstStmt, 8, pstMeta->iPinned);
  (void)dm_db_bind_int(pstStmt, 9, pstMeta->iHidden);
  (void)dm_db_bind_int(pstStmt, 10, pstMeta->iSortOrder);
  (void)dm_db_bind_int(pstStmt, 11, pstMeta->iHandoffSummary);
  (void)dm_db_bind_text(pstStmt, 12, pstMeta->pcLocalDev, -1);
  (void)dm_db_bind_int64(pstStmt, 13, i64NowMs);
  (void)dm_db_bind_text(pstStmt, 14, pstMeta->pcParentBotUid, -1);
  (void)dm_db_bind_int(pstStmt, 15, pstMeta->iEphemeral);
  (void)dm_db_bind_int64(pstStmt, 16, pstMeta->i64RetiredMs);
  (void)dm_db_bind_text(pstStmt, 17,
                        (0 != pstMeta->iEphemeral)
                            ? BF_CHAT_ORG_ROLE_WORKER
                            : bf_chat__normalize_org_role(pstMeta->pcOrgRole),
                        -1);
  (void)dm_db_bind_int(pstStmt, 18, (int)(pstMeta->u32VaultFillMask & BF_VAULT_FILL_ALL));
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  if (DM_OK != iRc)
    return iRc;

  *pi64BotIDOut = dm_db_last_rowid(pstDb);
  /* SE-05：清洗旧宽松权限为 default，绑定当前本机设备号 */
  iRc = dm_db_prep(pstDb,
                   "INSERT OR REPLACE INTO chat_bot_device_binding("
                   "bot_id, device_id, vendor, model, effort, perm_mode, service_tier, "
                   "enabled, extra_json, updated_ms) "
                   "VALUES(?1, ?2, ?3, ?4, ?5, 'default', '', 1, '{}', ?6);",
                   &pstStmt);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstStmt, 1, *pi64BotIDOut);
  (void)dm_db_bind_text(pstStmt, 2, pstMeta->pcLocalDev, -1);
  (void)dm_db_bind_text(pstStmt, 3, pstMeta->pcVendor, -1);
  (void)dm_db_bind_text(pstStmt, 4, pstMeta->pcModel, -1);
  (void)dm_db_bind_text(pstStmt, 5, pstMeta->pcEffort, -1);
  (void)dm_db_bind_int64(pstStmt, 6, i64NowMs);
  iRc = dm_db_step(pstStmt);
  dm_db_finalize(pstStmt);
  return iRc;
}

static int bf_cio__db_import_bots(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                  dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                                  dm_in int64 i64NowMs, dm_io bf_chat_import_counts_st *pstCnt)
{
  const char *pcLocalDev =
      ('\0' != g_stBfChatMgr.acLocalDeviceID[0]) ? g_stBfChatMgr.acLocalDeviceID : "dev_local";
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_CHAT_IO_MAX_ITEMS); u32I++)
  {
    char acKey[128];
    char acUid[128];
    char acProj[128];
    char acRole[128];
    char acGrp[128];
    const char *pcName = bf_cio__arr_str(pstRoot, pcBase, "bots", u32I, "name", NULL);
    const char *pcSrcUid = bf_cio__arr_str(pstRoot, pcBase, "bots", u32I, "bot_uid", NULL);
    bf_cio_bot_meta_st stMeta;
    int64 i64ProjID = 0;
    int64 i64RoleID = 0;
    int64 i64GroupID = 0;
    int64 i64BotID = 0;
    int iDedup = 0;

    (void)bf_cio__pick_key3(pstRoot, pcBase, "bots", u32I, "legacy_id", "bot_uid", "id", acKey,
                            sizeof(acKey));
    if ((NULL == pcName) && ('\0' == acKey[0]))
      break;
    if ((NULL == pcName) || ('\0' == pcName[0]))
      continue;
    if ('\0' == acKey[0])
      (void)snprintf(acKey, sizeof(acKey), "bot_%u", (unsigned)u32I);
    iDedup = bf_cio__db_dedup_or_alloc_uid(pstDb, pcTag, "bot", "bot", acKey, pcSrcUid,
                                           "SELECT id FROM chat_bot WHERE bot_uid=?1;", i64NowMs,
                                           pstCnt, acUid, sizeof(acUid));
    if (iDedup < 0)
      return iDedup;
    if (iDedup > 0)
      continue;

    (void)bf_cio__pick_key3(pstRoot, pcBase, "bots", u32I, "proj_legacy_id", "proj_uid", "proj_id",
                            acProj, sizeof(acProj));
    i64ProjID = bf_cio__db_resolve_proj_id(pstDb, pcTag, acProj);
    if (i64ProjID <= 0)
      continue;

    (void)bf_cio__pick_key3(pstRoot, pcBase, "bots", u32I, "role_legacy_id", "role_uid", "role_id",
                            acRole, sizeof(acRole));
    i64RoleID = bf_cio__db_resolve_entity(pstDb, pcTag, "role", acRole,
                                          "SELECT id FROM chat_role WHERE role_uid=?1;");
    (void)bf_cio__pick_key3(pstRoot, pcBase, "bots", u32I, "group_legacy_id", "group_uid",
                            "group_id", acGrp, sizeof(acGrp));
    i64GroupID = bf_cio__db_resolve_entity(pstDb, pcTag, "group", acGrp,
                                           "SELECT id FROM chat_group WHERE group_uid=?1;");

    memset(&stMeta, 0, sizeof(stMeta));
    stMeta.pcUid = acUid;
    stMeta.pcName = pcName;
    stMeta.pcLocalDev = pcLocalDev;
    stMeta.pcVendor = bf_cio__arr_str(pstRoot, pcBase, "bots", u32I, "vendor", "agy");
    if (DM_FALSE == bf_cio__vendor_valid(stMeta.pcVendor))
      stMeta.pcVendor = "agy";
    stMeta.pcModel = bf_cio__arr_str(pstRoot, pcBase, "bots", u32I, "model", "");
    stMeta.pcEffort = bf_cio__arr_str(pstRoot, pcBase, "bots", u32I, "effort", "medium");
    if ('\0' == stMeta.pcEffort[0])
      stMeta.pcEffort = "medium";
    stMeta.pcRoleName =
        bf_cio__pick_str4(pstRoot, pcBase, "bots", u32I, "role_name", "role", NULL, NULL);
    stMeta.pcAvatarJson = bf_cio__validate_avatar_json(
        bf_cio__arr_str(pstRoot, pcBase, "bots", u32I, "avatar_json", "{}"));
    stMeta.iPinned = bf_cio__arr_flag(pstRoot, pcBase, "bots", u32I, "pinned", 0);
    stMeta.iHidden = bf_cio__arr_flag(pstRoot, pcBase, "bots", u32I, "hidden", 0);
    stMeta.iSortOrder =
        (int)bf_cio__arr_int(pstRoot, pcBase, "bots", u32I, "sort_order", (int64)u32I);
    stMeta.iHandoffSummary = bf_cio__arr_flag(pstRoot, pcBase, "bots", u32I, "handoff_summary", 1);
    stMeta.pcParentBotUid = bf_cio__arr_str(pstRoot, pcBase, "bots", u32I, "parent_bot_uid", "");
    stMeta.iEphemeral = bf_cio__arr_flag(pstRoot, pcBase, "bots", u32I, "ephemeral", 0);
    stMeta.i64RetiredMs = bf_cio__arr_int(pstRoot, pcBase, "bots", u32I, "retired_ms", 0);
    stMeta.pcOrgRole =
        bf_cio__arr_str(pstRoot, pcBase, "bots", u32I, "org_role", BF_CHAT_ORG_ROLE_WORKER);
    stMeta.u32VaultFillMask =
        (uint32)bf_cio__arr_int(pstRoot, pcBase, "bots", u32I, "vault_fill_mask", 0) &
        BF_VAULT_FILL_ALL;

    iRc = bf_cio__db_insert_bot_and_bind(pstDb, i64ProjID, i64RoleID, i64GroupID, &stMeta, i64NowMs,
                                         &i64BotID);
    if (DM_OK == iRc)
    {
      iRc = bf_cio__db_map_put_alias(pstDb, pcTag, "bot", acKey, pcSrcUid, i64BotID, i64NowMs);
      pstCnt->u32Bots++;
    }
    if (DM_OK == iRc)
    {
      iRc = bf_cio__db_upsert_bot_mem(pstDb, i64BotID,
                                      bf_cio__arr_str(pstRoot, pcBase, "bots", u32I, "memory", ""),
                                      i64NowMs, pstCnt);
    }
  }
  if (DM_OK == iRc)
    iRc = bf_chat__worker_import_remap_parents_db(pstDb, pcTag);
  return iRc;
}

static int bf_cio__db_import_conv_members(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                          dm_in const dm_json_val_t *pstRoot,
                                          dm_in const char *pcBase, dm_in uint32 u32ConvIdx,
                                          dm_in int64 i64ConvID, dm_in int64 i64NowMs)
{
  uint32 u32M = 0u;
  int iRc = DM_OK;

  for (u32M = 0u; (DM_OK == iRc) && (u32M < BF_CHAT_CONV_MEMBER_MAX); u32M++)
  {
    char acPtr[112];
    char acMb[128];
    int64 i64Bid = 0;
    dm_stmt_st *pstStmt = NULL;

    (void)snprintf(acPtr, sizeof(acPtr), "%s/convs/%u/member_bot_legacy_ids/%u", pcBase,
                   (unsigned)u32ConvIdx, (unsigned)u32M);
    if (DM_FALSE == bf_cio__get_str_or_int(pstRoot, acPtr, acMb, sizeof(acMb)))
    {
      (void)snprintf(acPtr, sizeof(acPtr), "%s/convs/%u/member_bot_ids/%u", pcBase,
                     (unsigned)u32ConvIdx, (unsigned)u32M);
      if (DM_FALSE == bf_cio__get_str_or_int(pstRoot, acPtr, acMb, sizeof(acMb)))
        break;
    }
    i64Bid = bf_cio__db_resolve_entity(pstDb, pcTag, "bot", acMb,
                                       "SELECT id FROM chat_bot WHERE bot_uid=?1;");
    if (i64Bid <= 0)
      continue;
    iRc = dm_db_prep(pstDb,
                     "INSERT OR IGNORE INTO chat_conv_member(conv_id, bot_id, joined_ms) "
                     "VALUES(?1, ?2, ?3);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64ConvID);
      (void)dm_db_bind_int64(pstStmt, 2, i64Bid);
      (void)dm_db_bind_int64(pstStmt, 3, i64NowMs);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  return iRc;
}

static int bf_cio__db_import_convs(dm_in dm_db_st *pstDb, dm_in const char *pcTag,
                                   dm_in const dm_json_val_t *pstRoot, dm_in const char *pcBase,
                                   dm_in int64 i64NowMs, dm_io bf_chat_import_counts_st *pstCnt)
{
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < BF_CHAT_IO_MAX_ITEMS); u32I++)
  {
    char acKey[128];
    char acProj[128];
    char acGrp[128];
    char acUid[128];
    const char *pcSrcUid = bf_cio__arr_str(pstRoot, pcBase, "convs", u32I, "conv_uid", NULL);
    const char *pcKind = bf_cio__arr_str(pstRoot, pcBase, "convs", u32I, "kind", NULL);
    int64 i64ProjID = 0;
    int64 i64GroupID = 0;
    int64 i64ConvID = 0;
    int64 i64LastMsg = 0;
    int64 i64Cre = 0;
    int64 i64Upd = 0;
    int iDedup = 0;
    dm_stmt_st *pstStmt = NULL;

    (void)bf_cio__pick_key3(pstRoot, pcBase, "convs", u32I, "legacy_id", "conv_uid", "id", acKey,
                            sizeof(acKey));
    if ((NULL == pcKind) && ('\0' == acKey[0]))
      break;
    if ('\0' == acKey[0])
      (void)snprintf(acKey, sizeof(acKey), "conv_%u", (unsigned)u32I);
    iDedup = bf_cio__db_dedup_or_alloc_uid(pstDb, pcTag, "conv", "conv", acKey, pcSrcUid,
                                           "SELECT id FROM chat_conv WHERE conv_uid=?1;", i64NowMs,
                                           pstCnt, acUid, sizeof(acUid));
    if (iDedup < 0)
      return iDedup;
    if (iDedup > 0)
      continue;

    (void)bf_cio__pick_key3(pstRoot, pcBase, "convs", u32I, "proj_legacy_id", "proj_uid", "proj_id",
                            acProj, sizeof(acProj));
    i64ProjID = bf_cio__db_resolve_proj_id(pstDb, pcTag, acProj);
    if (i64ProjID <= 0)
      continue;

    (void)bf_cio__pick_key3(pstRoot, pcBase, "convs", u32I, "group_legacy_id", "group_uid",
                            "group_id", acGrp, sizeof(acGrp));
    i64GroupID = bf_cio__db_resolve_entity(pstDb, pcTag, "group", acGrp,
                                           "SELECT id FROM chat_group WHERE group_uid=?1;");
    if ((NULL == pcKind) ||
        ((0 != strcmp(pcKind, "dm_human")) && (0 != strcmp(pcKind, "dm_bot")) &&
         (0 != strcmp(pcKind, "proj_group")) && (0 != strcmp(pcKind, "named_group"))))
      pcKind = "proj_group";
    i64LastMsg = bf_cio__arr_int(pstRoot, pcBase, "convs", u32I, "last_msg_ms", 0);
    if (i64LastMsg < 0)
      i64LastMsg = 0;
    i64Cre = bf_cio__arr_int(pstRoot, pcBase, "convs", u32I, "created_ms", 0);
    if (i64Cre <= 0)
      i64Cre = i64NowMs;
    i64Upd = bf_cio__arr_int(pstRoot, pcBase, "convs", u32I, "updated_ms", 0);
    if (i64Upd <= 0)
      i64Upd = i64Cre;

    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_conv("
                     "conv_uid, proj_id, kind, title, group_id, pinned, dissolved, last_seq, "
                     "last_read_seq, last_msg_ms, created_ms, updated_ms) "
                     "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, 0, 0, ?8, ?9, ?10);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, acUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64ProjID);
      (void)dm_db_bind_text(pstStmt, 3, pcKind, -1);
      (void)dm_db_bind_text(pstStmt, 4,
                            bf_cio__arr_str(pstRoot, pcBase, "convs", u32I, "title", ""), -1);
      (void)dm_db_bind_int64(pstStmt, 5, i64GroupID);
      (void)dm_db_bind_int(pstStmt, 6,
                           bf_cio__arr_flag(pstRoot, pcBase, "convs", u32I, "pinned", 0));
      (void)dm_db_bind_int(pstStmt, 7,
                           bf_cio__arr_flag(pstRoot, pcBase, "convs", u32I, "dissolved", 0));
      (void)dm_db_bind_int64(pstStmt, 8, i64LastMsg);
      (void)dm_db_bind_int64(pstStmt, 9, i64Cre);
      (void)dm_db_bind_int64(pstStmt, 10, i64Upd);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
    if (DM_OK == iRc)
    {
      i64ConvID = dm_db_last_rowid(pstDb);
      bf_chat__conv_cache_upsert(i64ConvID, acUid);
      iRc = bf_cio__db_map_put_alias(pstDb, pcTag, "conv", acKey, pcSrcUid, i64ConvID, i64NowMs);
      pstCnt->u32Convs++;
    }
    if (DM_OK == iRc)
      iRc =
          bf_cio__db_import_conv_members(pstDb, pcTag, pstRoot, pcBase, u32I, i64ConvID, i64NowMs);
  }
  return iRc;
}

int bf_chat_import_extra_db(dm_in dm_db_st *pstDb, dm_in const char *pcSourceTag,
                            dm_in const char *pcPayloadJson, dm_in size_t uPayloadLen,
                            dm_in const char *pcBackupPathOpt,
                            dm_out bf_chat_import_counts_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcBase = "";
  int64 i64NowMs = bf_now_utc_ms();
  int iJsonErr = DM_OK;
  int iRc = DM_OK;
  bf_chat_import_counts_st stCnt;

  memset(&stCnt, 0, sizeof(stCnt));
  if (NULL != pstOut)
    memset(pstOut, 0, sizeof(*pstOut));
  if ((NULL == pstDb) || (NULL == pcSourceTag) || ('\0' == pcSourceTag[0]) ||
      (NULL == pcPayloadJson) || (0u == uPayloadLen))
  {
    return DM_INVALID;
  }

  pstDoc = dm_json_read(pcPayloadJson, uPayloadLen, BF_IMPORT_FILE_MAX_BYTES, &iJsonErr);
  if (NULL == pstDoc)
    return (DM_OVERFLOW == iJsonErr) ? DM_OVERFLOW : DM_JSON_SYNTAX;
  pstRoot = dm_json_doc_root(pstDoc);

  iRc = bf_cio__db_seed_proj_map(pstDb, pcSourceTag, pstRoot, i64NowMs);
  if (DM_OK == iRc)
  {
    /* 兼容 v2.1 顶层结构（/roles,/bots,/convs,/msgs）与 v3 导出结构（/extra/...） */
    if ((NULL != dm_json_str(pstRoot, "/extra/roles/0/name", NULL)) ||
        (NULL != dm_json_str(pstRoot, "/extra/groups/0/name", NULL)) ||
        (NULL != dm_json_str(pstRoot, "/extra/bots/0/name", NULL)) ||
        (NULL != dm_json_str(pstRoot, "/extra/convs/0/kind", NULL)) ||
        (NULL != dm_json_str(pstRoot, "/extra/msgs/0/body_text", NULL)) ||
        (NULL != dm_json_str(pstRoot, "/extra/msgs/0/body", NULL)) ||
        (NULL != dm_json_str(pstRoot, "/extra/msgs/0/content", NULL)) ||
        (NULL != dm_json_str(pstRoot, "/extra/msgs/0/text", NULL)) ||
        (NULL != dm_json_str(pstRoot, "/extra/bot_memories/0/bot_uid", NULL)) ||
        (NULL != dm_json_str(pstRoot, "/extra/bot_memories/0/bot_legacy_id", NULL)) ||
        ('\0' != dm_json_str(pstRoot, "/extra/global_memory", "")[0]))
    {
      pcBase = "/extra";
    }
    iRc = bf_cio__db_import_roles(pstDb, pcSourceTag, pstRoot, pcBase, i64NowMs, &stCnt);
  }
  if (DM_OK == iRc)
    iRc = bf_cio__db_import_groups(pstDb, pcSourceTag, pstRoot, pcBase, i64NowMs, &stCnt);
  if (DM_OK == iRc)
    iRc = bf_cio__db_import_bots(pstDb, pcSourceTag, pstRoot, pcBase, i64NowMs, &stCnt);
  if (DM_OK == iRc)
    iRc = bf_cio__db_import_convs(pstDb, pcSourceTag, pstRoot, pcBase, i64NowMs, &stCnt);
  if (DM_OK == iRc)
    iRc = bf_cio__db_import_msgs_stream(pstDb, pcSourceTag, pcPayloadJson, uPayloadLen, pcBase,
                                        i64NowMs, &stCnt);
  if (DM_OK == iRc)
    iRc = bf_cio__db_import_mems(pstDb, pcSourceTag, pstRoot, pcBase, i64NowMs, &stCnt);
  dm_json_doc_free(pstDoc);

  if (DM_OK == iRc)
  {
    dm_stmt_st *pstLog = NULL;
    char acSum[256];
    (void)snprintf(acSum, sizeof(acSum),
                   "{\"roles\":%u,\"groups\":%u,\"bots\":%u,\"convs\":%u,\"msgs\":%u,"
                   "\"mems\":%u,\"skipped_duplicates\":%u}",
                   (unsigned)stCnt.u32Roles, (unsigned)stCnt.u32Groups, (unsigned)stCnt.u32Bots,
                   (unsigned)stCnt.u32Convs, (unsigned)stCnt.u32Msgs, (unsigned)stCnt.u32Mems,
                   (unsigned)stCnt.u32SkippedDups);
    if (DM_OK == dm_db_prep(pstDb,
                            "INSERT INTO chat_import_log(source_tag, backup_path, summary_json, "
                            "created_ms) VALUES(?1, ?2, ?3, ?4);",
                            &pstLog))
    {
      (void)dm_db_bind_text(pstLog, 1, pcSourceTag, -1);
      (void)dm_db_bind_text(pstLog, 2, (NULL != pcBackupPathOpt) ? pcBackupPathOpt : "", -1);
      (void)dm_db_bind_text(pstLog, 3, acSum, -1);
      (void)dm_db_bind_int64(pstLog, 4, i64NowMs);
      (void)dm_db_step(pstLog);
      dm_db_finalize(pstLog);
    }
    if (NULL != pstOut)
      *pstOut = stCnt;
  }
  return iRc;
}
