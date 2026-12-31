/**
 ******************************************************************************
 * @file    bf_biz_chat_org.c
 * @brief   B2 角色与侧栏分组 CRUD（保护「默认」分组与删组回落 group_id=0）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.org"

#include "bf_biz_chat_priv.h"
#include "common/bf_dfx_log.h"

#include <dm.h>
#include <dm/json.h>

#include <stdio.h>
#include <string.h>

/* ======================== T4-ISS-07: Role->MCP 绑定校验 ======================== */

#define BF_ROLE_MCP_MAX_ITEMS 16u
#define BF_ROLE_MCP_MAX_SECRETS 16u

static void bf_chat__mcp_set_err(dm_out char *pcErr, dm_in size_t uCap, dm_in const char *pcMsg)
{
  if ((NULL != pcErr) && (uCap > 0u))
    bf_chat__copy_str(pcErr, uCap, (NULL != pcMsg) ? pcMsg : "invalid mcp_bindings");
}

static bool_t bf_chat__mcp_asset_name_valid(dm_in const char *pcName)
{
  size_t uLen = 0u, uI = 0u;
  if ((NULL == pcName) || ('\0' == pcName[0]))
    return DM_FALSE;
  uLen = strlen(pcName);
  if ((uLen > 64u) || (0 == strcmp(pcName, "botflow")))
    return DM_FALSE;
  if (!(((pcName[0] >= 'a') && (pcName[0] <= 'z')) || ((pcName[0] >= '0') && (pcName[0] <= '9'))))
    return DM_FALSE;
  for (uI = 1u; uI < uLen; uI++)
  {
    char c = pcName[uI];
    if (!(((c >= 'a') && (c <= 'z')) || ((c >= '0') && (c <= '9')) || ('_' == c) || ('-' == c)))
      return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf_chat__mcp_token_safe(dm_in const char *pcStr, dm_in size_t uMaxLen)
{
  size_t uLen = 0u, uI = 0u;
  if ((NULL == pcStr) || ('\0' == pcStr[0]))
    return DM_FALSE;
  uLen = strlen(pcStr);
  if (uLen > uMaxLen)
    return DM_FALSE;
  for (uI = 0u; uI < uLen; uI++)
  {
    unsigned char uc = (unsigned char)pcStr[uI];
    if ((uc <= 0x20u) || (uc >= 0x7Fu))
      return DM_FALSE;
  }
  return DM_TRUE;
}

static int bf_chat__mcp_validate_secret_ref(dm_in const dm_json_val_t *pstRef,
                                            dm_io dm_json_mut_doc_t *pstMut,
                                            dm_io dm_json_mut_val_t *pstArrOut,
                                            dm_out char *pcErrOut, dm_in size_t uErrCap)
{
  dm_json_obj_iter_st stIt;
  const char *pcKey = NULL, *pcEnvKey = NULL, *pcVaultRef = NULL, *pcTarget = NULL;
  size_t uKeyLen = 0u;
  const dm_json_val_t *pstVal = NULL;
  dm_json_mut_val_t *pstObj = NULL;

  if ((NULL == pstRef) || (DM_JSON_OBJ != dm_json_val_type(pstRef)))
  {
    bf_chat__mcp_set_err(pcErrOut, uErrCap, "secret_refs entry must be object");
    return DM_INVALID;
  }
  dm_json_obj_iter_init(pstRef, &stIt);
  while (DM_TRUE == dm_json_obj_iter_next(&stIt, &pcKey, &uKeyLen, &pstVal))
  {
    (void)uKeyLen;
    if ((0 != strcmp(pcKey, "key")) && (0 != strcmp(pcKey, "vault_ref_id")) &&
        (0 != strcmp(pcKey, "target")))
    {
      bf_chat__mcp_set_err(pcErrOut, uErrCap, "forbidden key in secret_refs");
      return DM_INVALID;
    }
  }
  pcEnvKey = dm_json_val_str(dm_json_obj_get(pstRef, "key"), NULL);
  pcVaultRef = dm_json_val_str(dm_json_obj_get(pstRef, "vault_ref_id"), NULL);
  pcTarget = dm_json_val_str(dm_json_obj_get(pstRef, "target"), NULL);
  if ((DM_FALSE == bf_chat__mcp_token_safe(pcEnvKey, 128u)) ||
      (DM_FALSE == bf_chat__mcp_token_safe(pcVaultRef, 128u)) || (NULL == pcTarget) ||
      ((0 != strcmp(pcTarget, "env")) && (0 != strcmp(pcTarget, "header"))))
  {
    bf_chat__mcp_set_err(pcErrOut, uErrCap, "secret_refs requires key, vault_ref_id, target");
    return DM_INVALID;
  }
  pstObj = dm_json_mut_obj(pstMut);
  if ((NULL == pstObj) || (DM_FALSE == dm_json_mut_obj_add_str(pstMut, pstObj, "key", pcEnvKey)) ||
      (DM_FALSE == dm_json_mut_obj_add_str(pstMut, pstObj, "vault_ref_id", pcVaultRef)) ||
      (DM_FALSE == dm_json_mut_obj_add_str(pstMut, pstObj, "target", pcTarget)) ||
      (DM_FALSE == dm_json_mut_arr_add(pstArrOut, pstObj)))
    return DM_ALLOC;
  return DM_OK;
}

static int bf_chat__mcp_validate_item(dm_in const dm_json_val_t *pstItem,
                                      dm_io char aacSeen[BF_ROLE_MCP_MAX_ITEMS][68],
                                      dm_io uint32 *pu32SeenCnt, dm_io dm_json_mut_doc_t *pstMut,
                                      dm_io dm_json_mut_val_t *pstRootOut, dm_out char *pcErrOut,
                                      dm_in size_t uErrCap)
{
  dm_json_obj_iter_st stIt;
  const char *pcKey = NULL, *pcAsset = NULL;
  size_t uKeyLen = 0u, uRefCnt = 0u, uR = 0u;
  const dm_json_val_t *pstVal = NULL, *pstReqV = NULL, *pstRefs = NULL;
  bool_t bRequired = DM_FALSE;
  uint32 u32I = 0u;
  dm_json_mut_val_t *pstObj = NULL, *pstRefsOut = NULL;

  if ((NULL == pstItem) || (DM_JSON_OBJ != dm_json_val_type(pstItem)))
  {
    bf_chat__mcp_set_err(pcErrOut, uErrCap, "binding entry must be object");
    return DM_INVALID;
  }
  dm_json_obj_iter_init(pstItem, &stIt);
  while (DM_TRUE == dm_json_obj_iter_next(&stIt, &pcKey, &uKeyLen, &pstVal))
  {
    (void)uKeyLen;
    if ((0 != strcmp(pcKey, "asset_name")) && (0 != strcmp(pcKey, "required")) &&
        (0 != strcmp(pcKey, "secret_refs")))
    {
      bf_chat__mcp_set_err(pcErrOut, uErrCap, "forbidden or plaintext key in mcp_bindings");
      return DM_INVALID;
    }
  }
  pcAsset = dm_json_val_str(dm_json_obj_get(pstItem, "asset_name"), NULL);
  if (DM_FALSE == bf_chat__mcp_asset_name_valid(pcAsset))
  {
    bf_chat__mcp_set_err(pcErrOut, uErrCap, "invalid asset_name");
    return DM_INVALID;
  }
  for (u32I = 0u; u32I < *pu32SeenCnt; u32I++)
  {
    if (0 == strcmp(aacSeen[u32I], pcAsset))
    {
      bf_chat__mcp_set_err(pcErrOut, uErrCap, "duplicate asset_name");
      return DM_INVALID;
    }
  }
  bf_chat__copy_str(aacSeen[(*pu32SeenCnt)++], sizeof(aacSeen[0]), pcAsset);
  pstReqV = dm_json_obj_get(pstItem, "required");
  if ((NULL != pstReqV) && (DM_FALSE == dm_json_val_bool(pstReqV, &bRequired)))
  {
    bf_chat__mcp_set_err(pcErrOut, uErrCap, "required must be boolean");
    return DM_INVALID;
  }
  pstObj = dm_json_mut_obj(pstMut);
  pstRefsOut = dm_json_mut_arr(pstMut);
  if ((NULL == pstObj) || (NULL == pstRefsOut) ||
      (DM_FALSE == dm_json_mut_obj_add_str(pstMut, pstObj, "asset_name", pcAsset)) ||
      (DM_FALSE == dm_json_mut_obj_add_bool(pstMut, pstObj, "required", bRequired)))
    return DM_ALLOC;
  pstRefs = dm_json_obj_get(pstItem, "secret_refs");
  if (NULL != pstRefs)
  {
    if ((DM_JSON_ARR != dm_json_val_type(pstRefs)) ||
        ((uRefCnt = dm_json_arr_size(pstRefs)) > BF_ROLE_MCP_MAX_SECRETS))
    {
      bf_chat__mcp_set_err(pcErrOut, uErrCap, "secret_refs must be array <=16");
      return DM_INVALID;
    }
    for (uR = 0u; uR < uRefCnt; uR++)
    {
      int iRc = bf_chat__mcp_validate_secret_ref(dm_json_arr_get(pstRefs, uR), pstMut, pstRefsOut,
                                                 pcErrOut, uErrCap);
      if (DM_OK != iRc)
        return iRc;
    }
  }
  if ((DM_FALSE == dm_json_mut_obj_put(pstMut, pstObj, "secret_refs", pstRefsOut)) ||
      (DM_FALSE == dm_json_mut_arr_add(pstRootOut, pstObj)))
    return DM_ALLOC;
  return DM_OK;
}

int bf_chat_role_mcp_bindings_validate(dm_in const char *pcJson, dm_out char *pcNormOut,
                                       dm_in size_t uNormCap, dm_out char *pcErrOut,
                                       dm_in size_t uErrCap)
{
  dm_json_doc_t *pstDoc = NULL;
  dm_json_mut_doc_t *pstMut = NULL;
  dm_json_mut_val_t *pstArrOut = NULL;
  const dm_json_val_t *pstRoot = NULL;
  char aacSeen[BF_ROLE_MCP_MAX_ITEMS][68];
  uint32 u32SeenCnt = 0u;
  size_t uCnt = 0u, uI = 0u, uSerLen = 0u;
  char *pcSer = NULL;
  int iErr = DM_OK, iRc = DM_OK;

  if ((NULL != pcErrOut) && (uErrCap > 0u))
    pcErrOut[0] = '\0';
  if ((NULL == pcJson) || ('\0' == pcJson[0]))
  {
    if ((NULL != pcNormOut) && (uNormCap > 0u))
      bf_chat__copy_str(pcNormOut, uNormCap, "[]");
    return DM_OK;
  }
  if ((strlen(pcJson) >= BF_CHAT_MCP_BINDINGS_CAP) ||
      (NULL == (pstDoc = dm_json_read(pcJson, strlen(pcJson), BF_CHAT_MCP_BINDINGS_CAP, &iErr))))
  {
    bf_chat__mcp_set_err(pcErrOut, uErrCap, "invalid or oversized mcp_bindings json");
    return DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  if ((DM_JSON_ARR != dm_json_val_type(pstRoot)) ||
      ((uCnt = dm_json_arr_size(pstRoot)) > BF_ROLE_MCP_MAX_ITEMS))
  {
    dm_json_doc_free(pstDoc);
    bf_chat__mcp_set_err(pcErrOut, uErrCap, "mcp_bindings must be array <=16");
    return DM_INVALID;
  }
  pstMut = dm_json_mut_new(DM_FALSE);
  pstArrOut = (NULL != pstMut) ? dm_json_mut_arr(pstMut) : NULL;
  if ((NULL == pstMut) || (NULL == pstArrOut))
  {
    if (NULL != pstMut)
      dm_json_mut_free(pstMut);
    dm_json_doc_free(pstDoc);
    return DM_ALLOC;
  }
  dm_json_mut_set_root(pstMut, pstArrOut);
  memset(aacSeen, 0, sizeof(aacSeen));
  for (uI = 0u; (DM_OK == iRc) && (uI < uCnt); uI++)
  {
    iRc = bf_chat__mcp_validate_item(dm_json_arr_get(pstRoot, uI), aacSeen, &u32SeenCnt, pstMut,
                                     pstArrOut, pcErrOut, uErrCap);
  }
  if (DM_OK == iRc)
    pcSer = dm_json_write(pstMut, &uSerLen);
  dm_json_mut_free(pstMut);
  dm_json_doc_free(pstDoc);
  if (DM_OK != iRc)
    return iRc;
  if (NULL == pcSer)
    return DM_ALLOC;
  if (uSerLen >= BF_CHAT_MCP_BINDINGS_CAP)
  {
    dm_json_free(pcSer);
    bf_chat__mcp_set_err(pcErrOut, uErrCap, "normalized mcp_bindings exceeds 4096 bytes");
    return DM_INVALID;
  }
  if ((NULL != pcNormOut) && (uNormCap > 0u))
    bf_chat__copy_str(pcNormOut, uNormCap, pcSer);
  dm_json_free(pcSer);
  return DM_OK;
}

/* ======================== Role CRUD ======================== */

typedef struct role_upsert_job
{
  bf_chat_role_st stIn;
  int64 i64OutID;
  char acOutUid[BF_CHAT_UID_CAP];
  bool_t bMcpChanged;
  bf_chat_id_cb pfDone;
  void *pvUser;
} role_upsert_job_st;

static int bf_chat__role_update_existing_db(dm_in dm_db_st *pstDb, dm_io role_upsert_job_st *pstJ,
                                            dm_in int64 i64Now)
{
  dm_stmt_st *pstStmt = NULL;
  char acOldMcp[BF_CHAT_MCP_BINDINGS_CAP];
  int iRc = DM_OK;

  bf_chat__copy_str(acOldMcp, sizeof(acOldMcp), "[]");
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT role_uid, role_prompt, COALESCE(mcp_bindings_json, '[]') "
                          "FROM chat_role WHERE id=?1;",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->stIn.i64ID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      bf_chat__copy_str(pstJ->acOutUid, sizeof(pstJ->acOutUid), dm_db_col_text(pstStmt, 0));
      if (DM_TRUE == pstJ->stIn.bKeepExistingPrompt)
      {
        bf_chat__copy_str(pstJ->stIn.acRolePrompt, sizeof(pstJ->stIn.acRolePrompt),
                          dm_db_col_text(pstStmt, 1));
      }
      bf_chat__copy_str(acOldMcp, sizeof(acOldMcp), dm_db_col_text(pstStmt, 2));
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }

  if (DM_TRUE == pstJ->stIn.bHasMcpBindings)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_role SET name=?1, role_prompt=?2, mcp_bindings_json=?3, "
                     "updated_ms=?4 WHERE id=?5;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->stIn.acName, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->stIn.acRolePrompt, -1);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->stIn.acMcpBindingsJson, -1);
      (void)dm_db_bind_int64(pstStmt, 4, i64Now);
      (void)dm_db_bind_int64(pstStmt, 5, pstJ->stIn.i64ID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
    if ((DM_OK == iRc) && (0 != strcmp(acOldMcp, pstJ->stIn.acMcpBindingsJson)))
    {
      pstJ->bMcpChanged = DM_TRUE;
    }
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_role SET name=?1, role_prompt=?2, updated_ms=?3 WHERE id=?4;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->stIn.acName, -1);
      (void)dm_db_bind_text(pstStmt, 2, pstJ->stIn.acRolePrompt, -1);
      (void)dm_db_bind_int64(pstStmt, 3, i64Now);
      (void)dm_db_bind_int64(pstStmt, 4, pstJ->stIn.i64ID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (0 == dm_db_changes(pstDb))
  {
    return DM_NOT_FOUND;
  }
  pstJ->i64OutID = pstJ->stIn.i64ID;
  return DM_OK;
}

static int bf_chat__role_upsert_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  role_upsert_job_st *pstJ = (role_upsert_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if (pstJ->stIn.i64ID > 0)
  {
    iRc = bf_chat__role_update_existing_db(pstDb, pstJ, i64Now);
  }
  else
  {
    const char *pcMcp =
        (DM_TRUE == pstJ->stIn.bHasMcpBindings) ? pstJ->stIn.acMcpBindingsJson : "[]";
    bf_chat__gen_uuid(pstJ->acOutUid, sizeof(pstJ->acOutUid));
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_role (role_uid, proj_id, name, role_prompt, "
                     "mcp_bindings_json, created_ms, updated_ms) "
                     "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?6);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acOutUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->stIn.i64ProjID);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->stIn.acName, -1);
      (void)dm_db_bind_text(pstStmt, 4, pstJ->stIn.acRolePrompt, -1);
      (void)dm_db_bind_text(pstStmt, 5, pcMcp, -1);
      (void)dm_db_bind_int64(pstStmt, 6, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if (DM_OK == iRc)
      {
        pstJ->i64OutID = dm_db_last_rowid(pstDb);
        if (0 != strcmp(pcMcp, "[]"))
        {
          pstJ->bMcpChanged = DM_TRUE;
        }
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

static void bf_chat__role_upsert_done(dm_in int iRc, dm_io void *pvUser)
{
  role_upsert_job_st *pstJ = (role_upsert_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    bf_chat_strbuf_st stSb;
    char acHead[160];
    bf_chat__notify_sync_change("role", pstJ->acOutUid, NULL);
    if ((DM_TRUE == pstJ->bMcpChanged) && (NULL != g_stBfChatMgr.stHooks.pfOnRoleMcpChanged))
    {
      g_stBfChatMgr.stHooks.pfOnRoleMcpChanged(pstJ->stIn.i64ProjID, 0, pstJ->i64OutID,
                                               "role_mcp_upsert");
    }
    bf_chat__sb_init(&stSb);
    (void)snprintf(acHead, sizeof(acHead),
                   "{\"event\":\"role_updated\",\"kind\":\"role_updated\",\"id\":%lld,"
                   "\"proj_id\":%lld,\"name\":\"",
                   (long long)pstJ->i64OutID, (long long)pstJ->stIn.i64ProjID);
    if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->stIn.acName)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"role_prompt\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->stIn.acRolePrompt)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\"}")))
    {
      bf_chat__emit_push(BF_CHAT_TOPIC_BOT, "role.upsert", stSb.pcBuf);
    }
    bf_chat__sb_free(&stSb);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->i64OutID, pstJ->acOutUid, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_role_upsert(dm_in const bf_chat_role_st *pstIn, dm_in bf_chat_id_cb pfDone,
                        dm_io void *pvUser)
{
  role_upsert_job_st *pstJ = NULL;
  char acNormMcp[BF_CHAT_MCP_BINDINGS_CAP];
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64ProjID <= 0) || bf_chat__str_blank(pstIn->acName))
  {
    return DM_INVALID;
  }
  bf_chat__copy_str(acNormMcp, sizeof(acNormMcp), "[]");
  if (DM_TRUE == pstIn->bHasMcpBindings)
  {
    iRc = bf_chat_role_mcp_bindings_validate(pstIn->acMcpBindingsJson, acNormMcp, sizeof(acNormMcp),
                                             NULL, 0u);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  pstJ = (role_upsert_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->stIn = *pstIn;
  if (DM_TRUE == pstIn->bHasMcpBindings)
  {
    bf_chat__copy_str(pstJ->stIn.acMcpBindingsJson, sizeof(pstJ->stIn.acMcpBindingsJson),
                      acNormMcp);
  }
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__role_upsert_db_job, bf_chat__role_upsert_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct role_mcp_set_job
{
  int64 i64ProjID;
  int64 i64RoleID;
  char acRoleUID[BF_CHAT_UID_CAP];
  char acBindingsJson[BF_CHAT_MCP_BINDINGS_CAP];
  bool_t bMcpChanged;
  bf_chat_rc_cb pfDone;
  void *pvUser;
} role_mcp_set_job_st;

static int bf_chat__role_mcp_set_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  role_mcp_set_job_st *pstJ = (role_mcp_set_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  char acOldMcp[BF_CHAT_MCP_BINDINGS_CAP];
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  bf_chat__copy_str(acOldMcp, sizeof(acOldMcp), "[]");
  iRc = dm_db_prep(pstDb,
                   "SELECT role_uid, COALESCE(mcp_bindings_json, '[]') "
                   "FROM chat_role WHERE id=?1 AND proj_id=?2;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64RoleID);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
    iRc = dm_db_step(pstStmt);
    if (DM_DB_ROW == iRc)
    {
      bf_chat__copy_str(pstJ->acRoleUID, sizeof(pstJ->acRoleUID), dm_db_col_text(pstStmt, 0));
      bf_chat__copy_str(acOldMcp, sizeof(acOldMcp), dm_db_col_text(pstStmt, 1));
      iRc = DM_OK;
    }
    else
    {
      iRc = (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_role SET mcp_bindings_json=?1, updated_ms=?2 "
                     "WHERE id=?3 AND proj_id=?4;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acBindingsJson, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64Now);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64RoleID);
      (void)dm_db_bind_int64(pstStmt, 4, pstJ->i64ProjID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  if (DM_OK == iRc)
  {
    pstJ->bMcpChanged = (0 != strcmp(acOldMcp, pstJ->acBindingsJson)) ? DM_TRUE : DM_FALSE;
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void bf_chat__role_mcp_set_done(dm_in int iRc, dm_io void *pvUser)
{
  role_mcp_set_job_st *pstJ = (role_mcp_set_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    bf_chat__notify_sync_change("role", pstJ->acRoleUID, NULL);
    if ((DM_TRUE == pstJ->bMcpChanged) && (NULL != g_stBfChatMgr.stHooks.pfOnRoleMcpChanged))
    {
      g_stBfChatMgr.stHooks.pfOnRoleMcpChanged(pstJ->i64ProjID, 0, pstJ->i64RoleID, "role_mcp_set");
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_role_mcp_bindings_set(dm_in int64 i64ProjID, dm_in int64 i64RoleID,
                                  dm_in const char *pcBindingsJson, dm_in bf_chat_rc_cb pfDone,
                                  dm_io void *pvUser)
{
  role_mcp_set_job_st *pstJ = NULL;
  char acNorm[BF_CHAT_MCP_BINDINGS_CAP];
  int iRc = DM_OK;

  if ((i64ProjID <= 0) || (i64RoleID <= 0))
  {
    return DM_INVALID;
  }
  iRc = bf_chat_role_mcp_bindings_validate(pcBindingsJson, acNorm, sizeof(acNorm), NULL, 0u);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstJ = (role_mcp_set_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64RoleID = i64RoleID;
  bf_chat__copy_str(pstJ->acBindingsJson, sizeof(pstJ->acBindingsJson), acNorm);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__role_mcp_set_db_job, bf_chat__role_mcp_set_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct role_list_job
{
  int64 i64ProjID;
  bf_chat_role_st *pastRoles;
  uint32 u32Count;
  bf_chat_role_list_cb pfDone;
  void *pvUser;
} role_list_job_st;

static int bf_chat__role_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  role_list_job_st *pstJ = (role_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cap = 64u;
  int iRc = DM_OK;

  pstJ->pastRoles =
      (bf_chat_role_st *)dm_calloc_tag(u32Cap, sizeof(bf_chat_role_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pastRoles)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id, role_uid, proj_id, name, role_prompt, "
                   "COALESCE(mcp_bindings_json, '[]'), created_ms, updated_ms "
                   "FROM chat_role WHERE proj_id=?1 ORDER BY id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (pstJ->u32Count < u32Cap))
  {
    bf_chat_role_st *pstR = &pstJ->pastRoles[pstJ->u32Count++];
    pstR->i64ID = dm_db_col_int64(pstStmt, 0);
    bf_chat__copy_str(pstR->acRoleUID, sizeof(pstR->acRoleUID), dm_db_col_text(pstStmt, 1));
    pstR->i64ProjID = dm_db_col_int64(pstStmt, 2);
    bf_chat__copy_str(pstR->acName, sizeof(pstR->acName), dm_db_col_text(pstStmt, 3));
    bf_chat__copy_str(pstR->acRolePrompt, sizeof(pstR->acRolePrompt), dm_db_col_text(pstStmt, 4));
    bf_chat__copy_str(pstR->acMcpBindingsJson, sizeof(pstR->acMcpBindingsJson),
                      dm_db_col_text(pstStmt, 5));
    if ('\0' == pstR->acMcpBindingsJson[0])
    {
      bf_chat__copy_str(pstR->acMcpBindingsJson, sizeof(pstR->acMcpBindingsJson), "[]");
    }
    pstR->i64CreatedMs = dm_db_col_int64(pstStmt, 6);
    pstR->i64UpdatedMs = dm_db_col_int64(pstStmt, 7);
  }
  dm_db_finalize(pstStmt);
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static void bf_chat__role_list_done(dm_in int iRc, dm_io void *pvUser)
{
  role_list_job_st *pstJ = (role_list_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pastRoles, pstJ->u32Count, pstJ->pvUser);
  }
  if (NULL != pstJ->pastRoles)
  {
    dm_free_tag(pstJ->pastRoles);
  }
  dm_free_tag(pstJ);
}

int bf_chat_role_list(dm_in int64 i64ProjID, dm_in bf_chat_role_list_cb pfDone, dm_io void *pvUser)
{
  role_list_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64ProjID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (role_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__role_list_db_job, bf_chat__role_list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== Group CRUD（保护「默认」分组） ======================== */

typedef struct group_upsert_job
{
  bf_chat_group_st stIn;
  int64 i64OutID;
  char acOutUid[BF_CHAT_UID_CAP];
  bf_chat_id_cb pfDone;
  void *pvUser;
} group_upsert_job_st;

static int bf_chat__group_upsert_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  group_upsert_job_st *pstJ = (group_upsert_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if (pstJ->stIn.i64ID > 0)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_group SET name=?1, collapsed=?2, sort_order=?3, updated_ms=?4 "
                     "WHERE id=?5;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->stIn.acName, -1);
      (void)dm_db_bind_int(pstStmt, 2, pstJ->stIn.bCollapsed ? 1 : 0);
      (void)dm_db_bind_int(pstStmt, 3, (int)pstJ->stIn.i32SortOrder);
      (void)dm_db_bind_int64(pstStmt, 4, i64Now);
      (void)dm_db_bind_int64(pstStmt, 5, pstJ->stIn.i64ID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
    if (DM_DB_CONSTRAINT == iRc)
    {
      iRc = DM_EXISTS;
    }
    else if ((DM_OK == iRc) && (0 == dm_db_changes(pstDb)))
    {
      iRc = DM_NOT_FOUND;
    }
    if (DM_OK == iRc)
    {
      pstJ->i64OutID = pstJ->stIn.i64ID;
      if (DM_OK == dm_db_prep(pstDb, "SELECT group_uid FROM chat_group WHERE id=?1;", &pstStmt))
      {
        (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64OutID);
        if (DM_DB_ROW == dm_db_step(pstStmt))
        {
          bf_chat__copy_str(pstJ->acOutUid, sizeof(pstJ->acOutUid), dm_db_col_text(pstStmt, 0));
        }
        dm_db_finalize(pstStmt);
      }
    }
  }
  else
  {
    bf_chat__gen_uuid(pstJ->acOutUid, sizeof(pstJ->acOutUid));
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_group (group_uid, proj_id, name, collapsed, sort_order, "
                     "created_ms, updated_ms) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?6);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acOutUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->stIn.i64ProjID);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->stIn.acName, -1);
      (void)dm_db_bind_int(pstStmt, 4, pstJ->stIn.bCollapsed ? 1 : 0);
      (void)dm_db_bind_int(pstStmt, 5, (int)pstJ->stIn.i32SortOrder);
      (void)dm_db_bind_int64(pstStmt, 6, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      if (DM_DB_CONSTRAINT == iRc)
      {
        iRc = DM_EXISTS;
      }
      else if (DM_OK == iRc)
      {
        pstJ->i64OutID = dm_db_last_rowid(pstDb);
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

static void bf_chat__group_upsert_done(dm_in int iRc, dm_io void *pvUser)
{
  group_upsert_job_st *pstJ = (group_upsert_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    bf_chat__notify_sync_change("group", pstJ->acOutUid, NULL);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->i64OutID, pstJ->acOutUid, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_group_upsert(dm_in const bf_chat_group_st *pstIn, dm_in bf_chat_id_cb pfDone,
                         dm_io void *pvUser)
{
  group_upsert_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstIn) || (pstIn->i64ProjID <= 0) || bf_chat__str_blank(pstIn->acName))
  {
    return DM_INVALID;
  }
  pstJ = (group_upsert_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->stIn = *pstIn;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__group_upsert_db_job, bf_chat__group_upsert_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct group_list_job
{
  int64 i64ProjID;
  bf_chat_group_st *pastGroups;
  uint32 u32Count;
  bf_chat_group_list_cb pfDone;
  void *pvUser;
} group_list_job_st;

static int bf_chat__group_list_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  group_list_job_st *pstJ = (group_list_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  uint32 u32Cap = 64u;
  int iRc = DM_OK;

  pstJ->pastGroups =
      (bf_chat_group_st *)dm_calloc_tag(u32Cap, sizeof(bf_chat_group_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pastGroups)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id, group_uid, proj_id, name, collapsed, sort_order, created_ms, "
                   "updated_ms FROM chat_group WHERE proj_id=?1 ORDER BY sort_order ASC, id ASC;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (pstJ->u32Count < u32Cap))
  {
    bf_chat_group_st *pstG = &pstJ->pastGroups[pstJ->u32Count++];
    pstG->i64ID = dm_db_col_int64(pstStmt, 0);
    bf_chat__copy_str(pstG->acGroupUID, sizeof(pstG->acGroupUID), dm_db_col_text(pstStmt, 1));
    pstG->i64ProjID = dm_db_col_int64(pstStmt, 2);
    bf_chat__copy_str(pstG->acName, sizeof(pstG->acName), dm_db_col_text(pstStmt, 3));
    pstG->bCollapsed = (0 != dm_db_col_int(pstStmt, 4)) ? DM_TRUE : DM_FALSE;
    pstG->i32SortOrder = (int32)dm_db_col_int(pstStmt, 5);
    pstG->i64CreatedMs = dm_db_col_int64(pstStmt, 6);
    pstG->i64UpdatedMs = dm_db_col_int64(pstStmt, 7);
  }
  dm_db_finalize(pstStmt);
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static void bf_chat__group_list_done(dm_in int iRc, dm_io void *pvUser)
{
  group_list_job_st *pstJ = (group_list_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pastGroups, pstJ->u32Count, pstJ->pvUser);
  }
  if (NULL != pstJ->pastGroups)
  {
    dm_free_tag(pstJ->pastGroups);
  }
  dm_free_tag(pstJ);
}

int bf_chat_group_list(dm_in int64 i64ProjID, dm_in bf_chat_group_list_cb pfDone,
                       dm_io void *pvUser)
{
  group_list_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64ProjID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (group_list_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__group_list_db_job, bf_chat__group_list_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

typedef struct group_del_job
{
  int64 i64GroupID;
  char acUid[BF_CHAT_UID_CAP];
  bf_chat_rc_cb pfDone;
  void *pvUser;
} group_del_job_st;

static int bf_chat__group_del_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  group_del_job_st *pstJ = (group_del_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  char acName[BF_CHAT_NAME_CAP] = "";
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = dm_db_prep(pstDb, "SELECT group_uid, name FROM chat_group WHERE id=?1;", &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64GroupID);
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    dm_db_rollback(pstDb);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  bf_chat__copy_str(pstJ->acUid, sizeof(pstJ->acUid), dm_db_col_text(pstStmt, 0));
  bf_chat__copy_str(acName, sizeof(acName), dm_db_col_text(pstStmt, 1));
  dm_db_finalize(pstStmt);
  pstStmt = NULL;

  /* 保护「默认」分组（04 册 §2.8） */
  if (0 == strcmp(acName, "\xE9\xBB\x98\xE8\xAE\xA4"))
  {
    dm_db_rollback(pstDb);
    return BF_CHAT_E_DEFAULT_GROUP;
  }

  /* 组内 Bot 与群聊自动归 group_id=0 */
  iRc = dm_db_prep(pstDb, "UPDATE chat_bot SET group_id=0, updated_ms=?1 WHERE group_id=?2;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, i64Now);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64GroupID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb, "UPDATE chat_conv SET group_id=0, updated_ms=?1 WHERE group_id=?2;",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, i64Now);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64GroupID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb, "DELETE FROM chat_group WHERE id=?1;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64GroupID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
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

static void bf_chat__group_del_done(dm_in int iRc, dm_io void *pvUser)
{
  group_del_job_st *pstJ = (group_del_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    bf_chat__notify_sync_delete("group", pstJ->acUid);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_group_delete(dm_in int64 i64GroupID, dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  group_del_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (i64GroupID <= 0)
  {
    return DM_INVALID;
  }
  pstJ = (group_del_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64GroupID = i64GroupID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__group_del_db_job, bf_chat__group_del_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== BF-537: 缺 dm_human 幂等自愈 ======================== */

typedef struct ensure_dm_job
{
  int64 i64ProjID;
  int64 i64BotID;
  char acTitle[BF_CHAT_NAME_CAP];
  int64 i64OutID;
  char acOutUid[BF_CHAT_UID_CAP];
  bool_t bReusedExisting;
  bf_chat_id_cb pfDone;
  void *pvUser;
} ensure_dm_job_st;

static int bf_chat__conv_ensure_dm_human_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ensure_dm_job_st *pstJ = (ensure_dm_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT c.id, c.conv_uid FROM chat_conv c "
                   "JOIN chat_conv_member m ON m.conv_id = c.id "
                   "WHERE c.proj_id=?1 AND c.kind='dm_human' AND c.dissolved=0 "
                   "  AND m.bot_id=?2 ORDER BY c.id ASC LIMIT 1;",
                   &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64ProjID);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);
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

  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb, "SELECT name FROM chat_bot WHERE id=?1 AND proj_id=?2;", &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64BotID);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
      if (DM_DB_ROW == dm_db_step(pstStmt))
      {
        bf_chat__copy_str(pstJ->acTitle, sizeof(pstJ->acTitle), dm_db_col_text(pstStmt, 0));
      }
      else
      {
        iRc = DM_NOT_FOUND;
      }
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
    }
  }

  if (DM_OK == iRc)
  {
    bf_chat__gen_uuid(pstJ->acOutUid, sizeof(pstJ->acOutUid));
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_conv (conv_uid, proj_id, kind, title, group_id, pinned, "
                     "dissolved, last_seq, last_read_seq, last_msg_ms, created_ms, updated_ms) "
                     "VALUES (?1, ?2, 'dm_human', ?3, 0, 0, 0, 0, 0, 0, ?4, ?4);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->acOutUid, -1);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64ProjID);
      (void)dm_db_bind_text(pstStmt, 3, pstJ->acTitle, -1);
      (void)dm_db_bind_int64(pstStmt, 4, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
      pstStmt = NULL;
      if (DM_OK == iRc)
      {
        pstJ->i64OutID = dm_db_last_rowid(pstDb);
        bf_chat__conv_cache_upsert(pstJ->i64OutID, pstJ->acOutUid);
      }
    }
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT OR IGNORE INTO chat_conv_member (conv_id, bot_id, joined_ms) "
                     "VALUES (?1, ?2, ?3);",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64OutID);
      (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64BotID);
      (void)dm_db_bind_int64(pstStmt, 3, i64Now);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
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

static void bf_chat__conv_ensure_dm_human_done(dm_in int iRc, dm_io void *pvUser)
{
  ensure_dm_job_st *pstJ = (ensure_dm_job_st *)pvUser;
  if ((DM_OK == iRc) && (DM_FALSE == pstJ->bReusedExisting))
  {
    bf_chat_strbuf_st stSb;
    char acNum[160];

    bf_chat__notify_sync_change("conv", pstJ->acOutUid, NULL);
    bf_chat__sb_init(&stSb);
    (void)snprintf(acNum, sizeof(acNum),
                   "{\"event\":\"conv_created\",\"conv_id\":%lld,\"proj_id\":%lld,"
                   "\"kind\":\"dm_human\",\"title\":\"",
                   (long long)pstJ->i64OutID, (long long)pstJ->i64ProjID);
    if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acNum)) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->acTitle)))
    {
      (void)snprintf(acNum, sizeof(acNum), "\",\"member_bot_ids\":[%lld]}",
                     (long long)pstJ->i64BotID);
      if (DM_OK == bf_chat__sb_append_cstr(&stSb, acNum))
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

int bf_chat_conv_ensure_dm_human(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                 dm_in bf_chat_id_cb pfDone, dm_io void *pvUser)
{
  ensure_dm_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64ProjID <= 0) || (i64BotID <= 0))
  {
    return DM_INVALID;
  }
  pstJ = (ensure_dm_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64BotID = i64BotID;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc =
      dm_db_submit(bf_chat__conv_ensure_dm_human_db_job, bf_chat__conv_ensure_dm_human_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 默认 Bot 头像规范化与启动幂等回填 ======================== */

#define BF_CHAT_EMPTY_AVATAR_WHERE                                                                 \
  "avatar_json IS NULL OR "                                                                        \
  "REPLACE(REPLACE(REPLACE(REPLACE(avatar_json, ' ', ''), CHAR(9), ''), CHAR(10), ''), "           \
  "CHAR(13), '') IN ('', '{}')"

const char *bf_chat__normalize_avatar_json(dm_in const char *pcRaw)
{
  const unsigned char *puStart = (const unsigned char *)pcRaw;
  const unsigned char *puEnd = NULL;
  const unsigned char *puCur = NULL;

  if (NULL == puStart)
  {
    return BF_CHAT_DEFAULT_AVATAR_JSON;
  }
  while (('\0' != *puStart) &&
         ((' ' == *puStart) || ('\t' == *puStart) || ('\r' == *puStart) || ('\n' == *puStart)))
  {
    puStart++;
  }
  if ('\0' == *puStart)
  {
    return BF_CHAT_DEFAULT_AVATAR_JSON;
  }
  puEnd = puStart + strlen((const char *)puStart);
  while ((puEnd > puStart) &&
         ((' ' == puEnd[-1]) || ('\t' == puEnd[-1]) || ('\r' == puEnd[-1]) || ('\n' == puEnd[-1])))
  {
    puEnd--;
  }
  if (('{' == *puStart) && (puEnd > puStart) && ('}' == puEnd[-1]))
  {
    puCur = puStart + 1;
    while ((puCur < (puEnd - 1)) &&
           ((' ' == *puCur) || ('\t' == *puCur) || ('\r' == *puCur) || ('\n' == *puCur)))
    {
      puCur++;
    }
    if (puCur == (puEnd - 1))
    {
      return BF_CHAT_DEFAULT_AVATAR_JSON;
    }
  }
  return pcRaw;
}

int bf_chat__backfill_default_avatar_init(dm_in dm_db_st *pstDb,
                                          dm_out bf_chat_avatar_backfill_uid_st **ppastOut,
                                          dm_out uint32 *pu32CountOut)
{
  dm_stmt_st *pstStmt = NULL;
  bf_chat_avatar_backfill_uid_st *pastUids = NULL;
  uint32 u32Count = 0u;
  uint32 u32Filled = 0u;
  int64 i64Now = 0;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == ppastOut) || (NULL == pu32CountOut))
  {
    return DM_INVALID;
  }
  *ppastOut = NULL;
  *pu32CountOut = 0u;

  iRc = dm_db_prep(pstDb, "SELECT COUNT(*) FROM chat_bot WHERE " BF_CHAT_EMPTY_AVATAR_WHERE ";",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    int64 i64N = dm_db_col_int64(pstStmt, 0);
    u32Count = (i64N > 0) ? (uint32)i64N : 0u;
  }
  dm_db_finalize(pstStmt);
  pstStmt = NULL;
  if (0u == u32Count)
  {
    return DM_OK;
  }

  pastUids = (bf_chat_avatar_backfill_uid_st *)dm_calloc_tag(u32Count, sizeof(*pastUids),
                                                             DM_MEM_TAG_SCENARIO);
  if (NULL == pastUids)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    dm_free_tag(pastUids);
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb, "SELECT bot_uid FROM chat_bot WHERE " BF_CHAT_EMPTY_AVATAR_WHERE " ORDER BY id ASC;",
      &pstStmt);
  if (DM_OK == iRc)
  {
    while ((DM_DB_ROW == (iRc = dm_db_step(pstStmt))) && (u32Filled < u32Count))
    {
      bf_chat__copy_str(pastUids[u32Filled].acBotUID, sizeof(pastUids[u32Filled].acBotUID),
                        dm_db_col_text(pstStmt, 0));
      u32Filled++;
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
    if (DM_DB_ROW == iRc)
    {
      iRc = DM_OK;
    }
  }
  if (DM_OK == iRc)
  {
    i64Now = bf_now_utc_ms();
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_bot "
                     "SET avatar_json = ?1, "
                     "    updated_ms = CASE WHEN updated_ms >= ?2 THEN updated_ms + 1 ELSE ?2 END "
                     "WHERE " BF_CHAT_EMPTY_AVATAR_WHERE ";",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, BF_CHAT_DEFAULT_AVATAR_JSON, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64Now);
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
  if (DM_OK != iRc)
  {
    dm_free_tag(pastUids);
    return iRc;
  }
  BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "CHAT_AVATAR_BACKFILL"}), "rows=%u", (unsigned)u32Filled);
  *ppastOut = pastUids;
  *pu32CountOut = u32Filled;
  return DM_OK;
}
