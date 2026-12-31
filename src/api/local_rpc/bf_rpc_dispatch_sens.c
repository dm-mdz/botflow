/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_sens.c
 * @brief   L4 Local RPC 全 10 项 SENSITIVE RPC 独立分发器（每项均显式校验
 *          DM_FRAME_F_SENSITIVE(0x04) 并使用 dm_json_read_sensitive 解析）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.sens"

#include "bf_rpc_priv.h"
#include "bf_mem_tags.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_wire_gen.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

typedef int (*bf__sens_handler_fn)(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                   dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                   dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);

typedef struct bf__sens_entry
{
  uint32 u32LinkID;
  bf__sens_handler_fn pfFn;
} bf__sens_entry_st;

static void bf__sens_on_op_done(dm_in int iRc, dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  if (NULL == pstW)
  {
    return;
  }
  if (DM_OK == iRc)
  {
    bf__rpc_emit_ok(pstW->pfDone, pstW->pvUser);
  }
  else
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, iRc, NULL);
  }
  dm_free_tag(pstW);
}

static void bf__sens_on_provider_op_done(dm_in int iRc, dm_io void *pvUser)
{
  if (DM_OK == iRc)
  {
    bf_cluster_sync_local_harnesses();
  }
  bf__sens_on_op_done(iRc, pvUser);
}

/* ========================================================================== */
/* 10 项 SENSITIVE RPC 独立处理器（每项均显式校验 0x04 + dm_json_read_sensitive） */
/* ========================================================================== */

/* 1. dm.hello (1) */
static int bf__rpc_h_dm_hello(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                              dm_in const char *pcReqJson, dm_in size_t uReqLen,
                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcRoleStr = NULL;
  const char *pcForm = NULL;
  const char *pcBootID = NULL;
  const char *pcToken = NULL;
  int64 i64RoleTier = 0;
  uint64 u64LastSeq = 0u;
  bool_t bNeedSnapshot = DM_FALSE;
  uint32 u32Replayed = 0u;
  bf_jbuf_st stB;

  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "sensitive flag required");
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  pstDoc =
      dm_json_read_sensitive((NULL != pcReqJson && uReqLen > 0u) ? pcReqJson : "{}",
                             (NULL != pcReqJson && uReqLen > 0u) ? uReqLen : 2u, 16384u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcRoleStr = dm_json_str(pstRoot, "/role", "");
  pcForm = dm_json_str(pstRoot, "/device_form_factor", "");
  i64RoleTier = dm_json_int(pstRoot, "/role_tier", 0);
  pcBootID = dm_json_str(pstRoot, "/boot_id", "");
  pcToken = dm_json_str(pstRoot, "/token", "");
  u64LastSeq = dm_json_u64(pstRoot, "/last_push_seq", 0u);

  /* TC-DM-026：移动端/平板伪造升权 role_tier >= 10 或 desktop 立即拒绝 */
  if (((0u != (u32Role & DM_ROLE_MOBILE)) || (0 == strcmp(pcRoleStr, "mobile")) ||
       (0 == strcmp(pcForm, "phone")) || (0 == strcmp(pcForm, "tablet"))) &&
      ((i64RoleTier >= 10) || (0 == strcmp(pcForm, "desktop"))))
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "mobile role_tier escalation rejected");
    return DM_INVALID;
  }

  /* 可选本地临时令牌或 BF-384 持久化便携设备令牌（均常量时间比对） */
  if ((DM_TRUE == g_stLocalRpc.bHasAuthToken) && (DM_FALSE == bf__rpc_verify_auth_token(pcToken)))
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_BAD_TOKEN, "invalid auth token");
    return BF_SEC_E_BAD_TOKEN;
  }

  {
    uint64 u64ServerSeq = push_get_global_seq();
    bool_t bHasBoot = ('\0' != pcBootID[0]) ? DM_TRUE : DM_FALSE;
    bool_t bSameBoot = ((DM_TRUE == bHasBoot) && (0 == strcmp(pcBootID, g_stLocalRpc.acBootID)))
                           ? DM_TRUE
                           : DM_FALSE;
    if ((DM_TRUE == bHasBoot) && (DM_FALSE == bSameBoot))
    {
      bNeedSnapshot = DM_TRUE;
      u32Replayed = 0u;
    }
    else if (DM_TRUE == bSameBoot)
    {
      if (DM_OK == push_check_replay_range(u64LastSeq, &bNeedSnapshot, &u32Replayed))
      {
        if (DM_TRUE == bNeedSnapshot)
        {
          u32Replayed = 0u;
        }
      }
    }
    dm_json_doc_free(pstDoc);

    bf__jbuf_init(&stB, 256u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "proto_ver", (uint64)BF_WIRE_CURRENT_PROTO_VER);
    bf__jbuf_kv_str(&stB, DM_TRUE, "boot_id", g_stLocalRpc.acBootID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "device_id", g_stLocalRpc.acLocalDeviceID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "bound_role", bf__rpc_role_name(u32Role));
    bf__jbuf_kv_u64(&stB, DM_TRUE, "server_push_seq", u64ServerSeq);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "need_snapshot", bNeedSnapshot);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "replayed", (uint64)u32Replayed);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
}

static void bf__rpc_vault_answer_todo(dm_in const char *pcTodoID, dm_in const char *pcRefID)
{
  bf_sec_todo_cas_ans_st stAns;
  char acAnsJson[192];
  if ((NULL == pcTodoID) || ('\0' == pcTodoID[0]) || (NULL == pcRefID) || ('\0' == pcRefID[0]))
  {
    return;
  }
  memset(&stAns, 0, sizeof(stAns));
  (void)snprintf(acAnsJson, sizeof(acAnsJson), "{\"ref_id\":\"%s\"}", pcRefID);
  stAns.pcTodoID = pcTodoID;
  stAns.pcAction = "allow_once";
  stAns.pcAnswerJson = acAnsJson;
  stAns.pcRefID = pcRefID;
  stAns.pcNote = "vault_submitted";
  stAns.bIsHuman = DM_TRUE;
  (void)gate_todo_answer_cas_async(&stAns, NULL, NULL);
}

/* 2. sec.vault.submit (4612) */
static int bf__rpc_h_sec_vault_submit(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                      dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcEphPub = NULL;
  const char *pcDirectSecret = NULL;
  uint8 *pu8Copy = NULL;
  char acRefID[128];
  int iRc = DM_OK;
  bf_jbuf_st stB;

  (void)u32Role;
  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "sensitive flag required");
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  if ((NULL == pcReqJson) || (0u == uReqLen))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "empty vault submit payload");
    return DM_INVALID;
  }
  pstDoc = dm_json_read_sensitive(pcReqJson, uReqLen, 16384u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcEphPub = dm_json_str(pstRoot, "/eph_pub_hex", "");
  pcDirectSecret = dm_json_str(pstRoot, "/secret_value", "");
  if ('\0' == pcDirectSecret[0])
  {
    pcDirectSecret = dm_json_str(pstRoot, "/secret", "");
  }

  /* 兼容桌面端直接传 {todo_id, vault_key, secret_value} 或 {ticket_id, secret} */
  if (('\0' == pcEphPub[0]) && ('\0' != pcDirectSecret[0]))
  {
    const char *pcTodoID = dm_json_str(pstRoot, "/todo_id", "");
    const char *pcVaultKey = dm_json_str(pstRoot, "/vault_key", "");
    const char *pcScope = dm_json_str(pstRoot, "/scope", "vault_submit");
    const char *pcUser = dm_json_str(pstRoot, "/username", "");
    const char *pcNote = dm_json_str(pstRoot, "/note", "");
    const char *pcSource = dm_json_str(pstRoot, "/source", "");
    dm_json_mut_doc_t *pstMut = dm_json_mut_new(DM_TRUE);
    dm_json_mut_val_t *pstObj = (NULL != pstMut) ? dm_json_mut_obj(pstMut) : NULL;
    char *pcUpsertJson = NULL;
    size_t uUpsertLen = 0u;
    char acTodoCopy[65];

    memset(acRefID, 0, sizeof(acRefID));
    bf_str_copy(acTodoCopy, sizeof(acTodoCopy), pcTodoID);
    if ('\0' == pcVaultKey[0])
    {
      pcVaultKey = dm_json_str(pstRoot, "/ref_id", "");
    }
    if ((NULL == pstMut) || (NULL == pstObj))
    {
      if (NULL != pstMut)
        dm_json_mut_free(pstMut);
      dm_json_doc_free(pstDoc);
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    dm_json_mut_set_root(pstMut, pstObj);
    if ('\0' != pcVaultKey[0])
    {
      (void)dm_json_mut_obj_add_str(pstMut, pstObj, "ref_id", pcVaultKey);
    }
    (void)dm_json_mut_obj_add_str(pstMut, pstObj, "scope", pcScope);
    (void)dm_json_mut_obj_add_str(pstMut, pstObj, "username", pcUser);
    (void)dm_json_mut_obj_add_str(pstMut, pstObj, "secret", pcDirectSecret);
    (void)dm_json_mut_obj_add_str(
        pstMut, pstObj, "note",
        ('\0' != pcNote[0]) ? pcNote : (('\0' != pcSource[0]) ? pcSource : acTodoCopy));
    pcUpsertJson = dm_json_write_sensitive(pstMut, &uUpsertLen);
    dm_json_mut_free(pstMut);
    dm_json_doc_free(pstDoc);
    if (NULL == pcUpsertJson)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    iRc = gate_vault_upsert_frame(u8Flags, (uint8 *)pcUpsertJson, uUpsertLen, acRefID,
                                  sizeof(acRefID));
    dm_json_free_sensitive(pcUpsertJson);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    if ('\0' != acTodoCopy[0])
    {
      bf__rpc_vault_answer_todo(acTodoCopy, acRefID);
    }
    bf__jbuf_init(&stB, 160u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_str(&stB, DM_TRUE, "ref_id", acRefID);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }

  {
    char acEnvTodoID[65];
    bf_str_copy(acEnvTodoID, sizeof(acEnvTodoID), dm_json_str(pstRoot, "/todo_id", ""));
    dm_json_doc_free(pstDoc);

    pu8Copy = (uint8 *)dm_malloc_tag(uReqLen + 1u, BF_MEM_TAG_JSON_SENS);
    if (NULL == pu8Copy)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    memcpy(pu8Copy, pcReqJson, uReqLen);
    pu8Copy[uReqLen] = '\0';
    memset(acRefID, 0, sizeof(acRefID));
    iRc = gate_vault_submit_frame(u8Flags, pu8Copy, uReqLen, bf_now_utc_ms(), acRefID,
                                  sizeof(acRefID));
    dm_crypto_zero(pu8Copy, uReqLen + 1u);
    dm_free_tag(pu8Copy);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__rpc_vault_answer_todo(acEnvTodoID, acRefID);
  }
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "ref_id", acRefID);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

/* 3. sec.vault.upsert (4613) */
static int bf__rpc_h_sec_vault_upsert(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                      dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  uint8 *pu8Copy = NULL;
  char acRefID[128];
  int iRc = DM_OK;
  bf_jbuf_st stB;

  (void)u32Role;
  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "sensitive flag required");
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  if ((NULL == pcReqJson) || (0u == uReqLen))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "empty vault upsert payload");
    return DM_INVALID;
  }
  pstDoc = dm_json_read_sensitive(pcReqJson, uReqLen, 65536u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  dm_json_doc_free(pstDoc);

  pu8Copy = (uint8 *)dm_malloc_tag(uReqLen + 1u, BF_MEM_TAG_JSON_SENS);
  if (NULL == pu8Copy)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  memcpy(pu8Copy, pcReqJson, uReqLen);
  pu8Copy[uReqLen] = '\0';
  memset(acRefID, 0, sizeof(acRefID));
  iRc = gate_vault_upsert_frame(u8Flags, pu8Copy, uReqLen, acRefID, sizeof(acRefID));
  dm_crypto_zero(pu8Copy, uReqLen + 1u);
  dm_free_tag(pu8Copy);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "ref_id", acRefID);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

static int bf__sens_provider_vault_bridge(dm_in uint8 u8Flags, dm_io uint8 *pu8Payload,
                                          dm_in size_t uLen, dm_out char *pcRefOut,
                                          dm_in size_t uRefCap, dm_io void *pvUser)
{
  (void)pvUser;
  return gate_vault_upsert_frame(u8Flags, pu8Payload, uLen, pcRefOut, uRefCap);
}

/* 4. acct.provider.upsert (4866) */
static int bf__rpc_h_acct_provider_upsert(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                          dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  uint8 *pu8Copy = NULL;
  bf__rpc_async_wrap_st *pstW = NULL;
  int iRc = DM_OK;

  (void)u32Role;
  acct_provider_set_vault_hook(bf__sens_provider_vault_bridge, NULL);
  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "sensitive flag required");
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  if ((NULL == pcReqJson) || (0u == uReqLen))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "empty provider payload");
    return DM_INVALID;
  }
  pstDoc = dm_json_read_sensitive(pcReqJson, uReqLen, 65536u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  dm_json_doc_free(pstDoc);

  pu8Copy = (uint8 *)dm_malloc_tag(uReqLen + 1u, BF_MEM_TAG_JSON_SENS);
  pstW = (bf__rpc_async_wrap_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_RPC_MEM_TAG);
  if ((NULL == pu8Copy) || (NULL == pstW))
  {
    if (NULL != pu8Copy)
    {
      dm_free_tag(pu8Copy);
    }
    if (NULL != pstW)
    {
      dm_free_tag(pstW);
    }
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  memcpy(pu8Copy, pcReqJson, uReqLen);
  pu8Copy[uReqLen] = '\0';
  pstW->pfDone = pfDone;
  pstW->pvUser = pvUser;
  iRc = acct_provider_upsert_frame(u8Flags, pu8Copy, uReqLen, bf__sens_on_provider_op_done, pstW);
  dm_crypto_zero(pu8Copy, uReqLen + 1u);
  dm_free_tag(pu8Copy);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstW);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  return DM_OK;
}

/* 规范化 RFC 3986 Origin（scheme://host[:port]，小写化并去除默认端口，拒绝含 @ 伪造） */
static bool_t bf__rpc_extract_origin(dm_in const char *pcUrl, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcSep = NULL;
  const char *pcAuth = NULL;
  const char *pcEnd = NULL;
  const char *pcColon = NULL;
  size_t uSchemeLen = 0u;
  size_t uHostLen = 0u;
  size_t uPortLen = 0u;
  size_t uI = 0u;
  size_t uPos = 0u;
  char acScheme[16];
  char acPort[8];

  if ((NULL == pcUrl) || ('\0' == pcUrl[0]) || (NULL == pcOut) || (uCap < 16u))
  {
    return DM_FALSE;
  }
  pcSep = strstr(pcUrl, "://");
  if ((NULL == pcSep) || (pcSep == pcUrl))
  {
    return DM_FALSE;
  }
  uSchemeLen = (size_t)(pcSep - pcUrl);
  if ((0u == uSchemeLen) || (uSchemeLen >= sizeof(acScheme)))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uSchemeLen; uI++)
  {
    unsigned char c = (unsigned char)pcUrl[uI];
    if ((0 == isalnum(c)) && ('+' != c) && ('-' != c) && ('.' != c))
    {
      return DM_FALSE;
    }
    acScheme[uI] = (char)tolower(c);
  }
  acScheme[uSchemeLen] = '\0';

  pcAuth = pcSep + 3u;
  pcEnd = pcAuth;
  while (('\0' != *pcEnd) && ('/' != *pcEnd) && ('?' != *pcEnd) && ('#' != *pcEnd))
  {
    unsigned char c = (unsigned char)*pcEnd;
    if (('@' == c) || (c <= 0x20u))
    {
      return DM_FALSE;
    }
    pcEnd++;
  }
  if (pcEnd == pcAuth)
  {
    return DM_FALSE;
  }

  /* 拆分 host 与可选 :port（兼容 IPv6 [::1]:port） */
  if ('[' == *pcAuth)
  {
    const char *pcRb = strchr(pcAuth, ']');
    if ((NULL == pcRb) || (pcRb >= pcEnd))
    {
      return DM_FALSE;
    }
    uHostLen = (size_t)((pcRb + 1) - pcAuth);
    if ((pcRb + 1) < pcEnd)
    {
      if (':' != pcRb[1])
      {
        return DM_FALSE;
      }
      pcColon = pcRb + 1;
    }
  }
  else
  {
    const char *pcP = pcAuth;
    while (pcP < pcEnd)
    {
      if (':' == *pcP)
      {
        pcColon = pcP;
        break;
      }
      pcP++;
    }
    uHostLen = (NULL != pcColon) ? (size_t)(pcColon - pcAuth) : (size_t)(pcEnd - pcAuth);
  }
  if (0u == uHostLen)
  {
    return DM_FALSE;
  }

  memset(acPort, 0, sizeof(acPort));
  if (NULL != pcColon)
  {
    uPortLen = (size_t)(pcEnd - (pcColon + 1));
    if ((0u == uPortLen) || (uPortLen >= sizeof(acPort)))
    {
      return DM_FALSE;
    }
    for (uI = 0u; uI < uPortLen; uI++)
    {
      if (0 == isdigit((unsigned char)pcColon[1u + uI]))
      {
        return DM_FALSE;
      }
      acPort[uI] = pcColon[1u + uI];
    }
    acPort[uPortLen] = '\0';
    if (((0 == strcmp(acScheme, "http")) && (0 == strcmp(acPort, "80"))) ||
        ((0 == strcmp(acScheme, "https")) && (0 == strcmp(acPort, "443"))))
    {
      acPort[0] = '\0';
      uPortLen = 0u;
    }
  }

  if ((uSchemeLen + 3u + uHostLen + ((uPortLen > 0u) ? (1u + uPortLen) : 0u) + 1u) > uCap)
  {
    return DM_FALSE;
  }
  memcpy(pcOut + uPos, acScheme, uSchemeLen);
  uPos += uSchemeLen;
  memcpy(pcOut + uPos, "://", 3u);
  uPos += 3u;
  for (uI = 0u; uI < uHostLen; uI++)
  {
    pcOut[uPos++] = (char)tolower((unsigned char)pcAuth[uI]);
  }
  if (uPortLen > 0u)
  {
    pcOut[uPos++] = ':';
    memcpy(pcOut + uPos, acPort, uPortLen);
    uPos += uPortLen;
  }
  pcOut[uPos] = '\0';
  return DM_TRUE;
}

/* 5. acct.proxy.set (4879) */
static int bf__rpc_h_acct_proxy_set(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                    dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcUrl = NULL;
  const char *pcUser = NULL;
  const char *pcPass = NULL;
  const char *pcNoProxy = NULL;
  char acRefID[128];
  int iVaultRc = DM_OK;
  bf_jbuf_st stB;

  (void)u32Role;
  memset(acRefID, 0, sizeof(acRefID));
  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "sensitive flag required");
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  pstDoc = dm_json_read_sensitive((NULL != pcReqJson && uReqLen > 0u) ? pcReqJson : "{}",
                                  (NULL != pcReqJson && uReqLen > 0u) ? uReqLen : 2u, 8192u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcUrl = dm_json_str(pstRoot, "/url", "");
  pcUser = dm_json_str(pstRoot, "/username", "");
  pcNoProxy = dm_json_str(pstRoot, "/no_proxy", "");
  pcPass = dm_json_str(pstRoot, "/password", "");
  if ('\0' == pcPass[0])
  {
    pcPass = dm_json_str(pstRoot, "/secret", "");
  }

  /* 代理密码真实入库 M4 Vault（若 M4 已初始化则加密持久化并立刻擦零临时敏感 JSON） */
  if ('\0' != pcPass[0])
  {
    dm_json_mut_doc_t *pstMut = dm_json_mut_new(DM_TRUE);
    dm_json_mut_val_t *pstObj = (NULL != pstMut) ? dm_json_mut_obj(pstMut) : NULL;
    char *pcVaultJson = NULL;
    size_t uVaultLen = 0u;
    if ((NULL == pstMut) || (NULL == pstObj))
    {
      if (NULL != pstMut)
      {
        dm_json_mut_free(pstMut);
      }
      dm_json_doc_free(pstDoc);
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    dm_json_mut_set_root(pstMut, pstObj);
    (void)dm_json_mut_obj_add_str(pstMut, pstObj, "ref_id", "vault_outbound_proxy");
    (void)dm_json_mut_obj_add_str(pstMut, pstObj, "scope", "outbound_proxy");
    (void)dm_json_mut_obj_add_str(pstMut, pstObj, "username", pcUser);
    (void)dm_json_mut_obj_add_str(pstMut, pstObj, "secret", pcPass);
    (void)dm_json_mut_obj_add_str(pstMut, pstObj, "note", pcUrl);
    pcVaultJson = dm_json_write_sensitive(pstMut, &uVaultLen);
    dm_json_mut_free(pstMut);
    if (NULL == pcVaultJson)
    {
      dm_json_doc_free(pstDoc);
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
    iVaultRc =
        gate_vault_upsert_frame(u8Flags, (uint8 *)pcVaultJson, uVaultLen, acRefID, sizeof(acRefID));
    dm_json_free_sensitive(pcVaultJson);
    if ((DM_OK != iVaultRc) && (DM_LINK_ERR_STATE != iVaultRc))
    {
      dm_json_doc_free(pstDoc);
      bf__rpc_emit_err(pfDone, pvUser, iVaultRc, "failed to persist proxy password in vault");
      return iVaultRc;
    }
  }

  bf_str_copy(g_stLocalRpc.stOutboundProxy.acUrl, sizeof(g_stLocalRpc.stOutboundProxy.acUrl),
              pcUrl);
  bf_str_copy(g_stLocalRpc.stOutboundProxy.acUser, sizeof(g_stLocalRpc.stOutboundProxy.acUser),
              pcUser);
  bf_str_copy(g_stLocalRpc.stOutboundProxy.acNoProxy,
              sizeof(g_stLocalRpc.stOutboundProxy.acNoProxy), pcNoProxy);
  if ('\0' != acRefID[0])
  {
    bf_str_copy(g_stLocalRpc.stOutboundProxy.acSecretRefID,
                sizeof(g_stLocalRpc.stOutboundProxy.acSecretRefID), acRefID);
  }
  else if ('\0' == pcPass[0])
  {
    g_stLocalRpc.stOutboundProxy.acSecretRefID[0] = '\0';
  }
  g_stLocalRpc.stOutboundProxy.bConfigured = ('\0' != pcUrl[0]) ? DM_TRUE : DM_FALSE;
  g_stLocalRpc.stOutboundProxy.bHasPassword = ('\0' != pcPass[0]) ? DM_TRUE : DM_FALSE;
  g_stLocalRpc.stOutboundProxy.i64UpdatedMs = bf_now_utc_ms();
  if (NULL != g_stLocalRpc.stOpt.pfOutboundProxySet)
  {
    (void)g_stLocalRpc.stOpt.pfOutboundProxySet(
        g_stLocalRpc.stOutboundProxy.acUrl, g_stLocalRpc.stOutboundProxy.acUser,
        g_stLocalRpc.stOutboundProxy.acSecretRefID, g_stLocalRpc.stOutboundProxy.bHasPassword,
        g_stLocalRpc.stOutboundProxy.acNoProxy, g_stLocalRpc.stOpt.pvOutboundProxyUser);
  }
  dm_json_doc_free(pstDoc);

  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "secret_ref_id", g_stLocalRpc.stOutboundProxy.acSecretRefID);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

/* 6. tool.browser.autofill (5652) */
static int bf__rpc_h_tool_browser_autofill(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                           dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int64 i64ProjID = 0;
  const char *pcRefID = NULL;
  const char *pcOrigin = NULL;
  const char *pcTargetUrl = NULL;
  char acExpOrigin[256];
  char acTargetOrigin[256];
  char acLockedOrigin[256];
  bf_browser_lock_state_st stLock;
  bf_browser_lock_state_st stCurLock;
  char acSecret[512];
  size_t uSecLen = 0u;
  int iRc = DM_OK;

  (void)u32Role;
  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "sensitive flag required");
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  pstDoc = dm_json_read_sensitive((NULL != pcReqJson && uReqLen > 0u) ? pcReqJson : "{}",
                                  (NULL != pcReqJson && uReqLen > 0u) ? uReqLen : 2u, 8192u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  /* 允许已认证 DM_ROLE_SHELL 通过 5652 回传 bridge_reply 完成挂起的 autofill 请求（P2-2） */
  if (DM_TRUE == dm_json_bool(pstRoot, "/bridge_reply", DM_FALSE))
  {
    iRc = bf__rpc_handle_tool_browser_cdp(u32Role, pcReqJson, uReqLen, pstRoot, pfDone, pvUser);
    dm_json_doc_free(pstDoc);
    return iRc;
  }
  i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  pcRefID = dm_json_str(pstRoot, "/ref_id", "");
  pcOrigin = dm_json_str(pstRoot, "/expected_origin", "");
  pcTargetUrl = dm_json_str(pstRoot, "/target_url", NULL);
  if (NULL == pcTargetUrl)
  {
    pcTargetUrl = dm_json_str(pstRoot, "/url", NULL);
  }
  if (NULL == pcTargetUrl)
  {
    pcTargetUrl = dm_json_str(pstRoot, "/current_url", NULL);
  }
  if (NULL == pcTargetUrl)
  {
    pcTargetUrl = dm_json_str(pstRoot, "/current_origin", NULL);
  }

  if ((i64ProjID <= 0) || ('\0' == pcRefID[0]) || ('\0' == pcOrigin[0]))
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "proj_id, ref_id and expected_origin required");
    return DM_INVALID;
  }

  /* 严格校验 expected_origin 合法性、与目标 URL / 当前锁 origin 一致性及 ACL */
  if (DM_FALSE == bf__rpc_extract_origin(pcOrigin, acExpOrigin, sizeof(acExpOrigin)))
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, BF_TOOL_E_ACL_DENIED, "invalid expected_origin");
    return BF_TOOL_E_ACL_DENIED;
  }
  if ((NULL != pcTargetUrl) && ('\0' != pcTargetUrl[0]))
  {
    if ((DM_FALSE == bf__rpc_extract_origin(pcTargetUrl, acTargetOrigin, sizeof(acTargetOrigin))) ||
        (0 != strcmp(acExpOrigin, acTargetOrigin)))
    {
      dm_json_doc_free(pstDoc);
      bf__rpc_emit_err(pfDone, pvUser, BF_TOOL_E_ACL_DENIED,
                       "expected_origin mismatches target url origin");
      return BF_TOOL_E_ACL_DENIED;
    }
    if (DM_OK != bf_biz_tool_browser_acl_check(i64ProjID, pcTargetUrl))
    {
      dm_json_doc_free(pstDoc);
      bf__rpc_emit_err(pfDone, pvUser, BF_TOOL_E_ACL_DENIED, "target url denied by browser acl");
      return BF_TOOL_E_ACL_DENIED;
    }
  }
  else if (DM_OK != bf_biz_tool_browser_acl_check(i64ProjID, acExpOrigin))
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, BF_TOOL_E_ACL_DENIED, "origin denied by browser acl");
    return BF_TOOL_E_ACL_DENIED;
  }

  memset(&stCurLock, 0, sizeof(stCurLock));
  if ((DM_OK == bf_biz_tool_browser_lock_get(i64ProjID, &stCurLock)) &&
      ('\0' != stCurLock.acLockedOrigin[0]))
  {
    if ((DM_FALSE == bf__rpc_extract_origin(stCurLock.acLockedOrigin, acLockedOrigin,
                                            sizeof(acLockedOrigin))) ||
        (0 != strcmp(acExpOrigin, acLockedOrigin)))
    {
      dm_json_doc_free(pstDoc);
      bf__rpc_emit_err(pfDone, pvUser, BF_TOOL_E_ACL_DENIED,
                       "expected_origin mismatches active browser origin");
      return BF_TOOL_E_ACL_DENIED;
    }
  }

  memset(&stLock, 0, sizeof(stLock));
  (void)bf_biz_tool_browser_lock(i64ProjID, BF_TOOL_LOCK_AUTOFILL, DM_TRUE, acExpOrigin, &stLock);
  memset(acSecret, 0, sizeof(acSecret));
  iRc = gate_vault_fetch_for_origin(pcRefID, acExpOrigin, acSecret, sizeof(acSecret), &uSecLen);
  if (DM_OK != iRc)
  {
    int iOutRc = (DM_PERM == iRc) ? BF_TOOL_E_ACL_DENIED : iRc;
    const char *pcMsg = (DM_PERM == iRc) ? "vault item scope does not match expected_origin" : NULL;
    dm_crypto_zero(acSecret, sizeof(acSecret));
    (void)bf_biz_tool_browser_lock(i64ProjID, BF_TOOL_LOCK_AUTOFILL, DM_FALSE, acExpOrigin,
                                   &stLock);
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, iOutRc, pcMsg);
    return iOutRc;
  }
  {
    const char *pcSel =
        dm_json_str(pstRoot, "/selector",
                    dm_json_str(pstRoot, "/fields/0/selector", "input[type=\"password\"]"));
    bool_t bAwait = dm_json_bool(pstRoot, "/await_bridge", DM_FALSE);
    uint32 u32TmoMs = (uint32)dm_json_u64(pstRoot, "/timeout_ms", 5000u);
    iRc = bf__rpc_browser_autofill_bridge_emit(i64ProjID, acExpOrigin, pcSel, acSecret, bAwait,
                                               u32TmoMs, pfDone, pvUser);
  }
  dm_crypto_zero(acSecret, sizeof(acSecret));
  dm_json_doc_free(pstDoc);
  return iRc;
}

int bf_api_local_rpc_browser_autofill(dm_in int64 i64ProjID, dm_in const char *pcExpOrigin,
                                      dm_in const char *pcTargetUrlOpt,
                                      dm_in const char *pcSelectorOpt, dm_in const char *pcRefID,
                                      dm_in uint32 u32TimeoutMs, dm_in bf_api_rpc_done_cb pfDone,
                                      dm_io void *pvDoneUser, dm_io void *pvUser)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_TRUE);
  dm_json_mut_val_t *pstObj = (NULL != pstDoc) ? dm_json_mut_obj(pstDoc) : NULL;
  char *pcJson = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  (void)pvUser;
  if ((NULL == pstDoc) || (NULL == pstObj))
  {
    if (NULL != pstDoc)
    {
      dm_json_mut_free(pstDoc);
    }
    bf__rpc_emit_err(pfDone, pvDoneUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  dm_json_mut_set_root(pstDoc, pstObj);
  (void)dm_json_mut_obj_add_int(pstDoc, pstObj, "proj_id", i64ProjID);
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "expected_origin",
                                (NULL != pcExpOrigin) ? pcExpOrigin : "");
  if ((NULL != pcTargetUrlOpt) && ('\0' != pcTargetUrlOpt[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "url", pcTargetUrlOpt);
  }
  if ((NULL != pcSelectorOpt) && ('\0' != pcSelectorOpt[0]))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "selector", pcSelectorOpt);
  }
  (void)dm_json_mut_obj_add_str(pstDoc, pstObj, "ref_id", (NULL != pcRefID) ? pcRefID : "");
  (void)dm_json_mut_obj_add_int(pstDoc, pstObj, "timeout_ms",
                                (u32TimeoutMs > 0u) ? (int64)u32TimeoutMs : 5000);
  pcJson = dm_json_write_sensitive(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcJson)
  {
    bf__rpc_emit_err(pfDone, pvDoneUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  iRc = bf__rpc_h_tool_browser_autofill(DM_ROLE_UI, (uint8)DM_FRAME_F_SENSITIVE, pcJson, uLen,
                                        pfDone, pvDoneUser);
  dm_json_free_sensitive(pcJson);
  return iRc;
}

/* 8. dev.sec.ticket_forward (6420) */
static int bf__rpc_h_dev_sec_ticket_forward(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                            dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                            dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  uint8 *pu8Copy = NULL;
  char acRefID[128];
  int iRc = DM_OK;
  bf_jbuf_st stB;

  (void)u32Role;
  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "sensitive flag required");
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  if ((NULL == pcReqJson) || (0u == uReqLen))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "empty ticket forward payload");
    return DM_INVALID;
  }
  pstDoc = dm_json_read_sensitive(pcReqJson, uReqLen, 65536u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  dm_json_doc_free(pstDoc);

  pu8Copy = (uint8 *)dm_malloc_tag(uReqLen + 1u, BF_MEM_TAG_JSON_SENS);
  if (NULL == pu8Copy)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  memcpy(pu8Copy, pcReqJson, uReqLen);
  pu8Copy[uReqLen] = '\0';
  memset(acRefID, 0, sizeof(acRefID));
  iRc =
      gate_vault_submit_frame(u8Flags, pu8Copy, uReqLen, bf_now_utc_ms(), acRefID, sizeof(acRefID));
  dm_crypto_zero(pu8Copy, uReqLen + 1u);
  dm_free_tag(pu8Copy);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "ref_id", acRefID);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

/* 9. dev.cluster.enroll (6421) */
static int bf__rpc_h_dev_cluster_enroll(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                        dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                        dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcAction = NULL;
  bf_cluster_qr_st stQr;
  int iRc = DM_OK;
  bf_jbuf_st stB;

  (void)u32Role;
  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "sensitive flag required");
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  pstDoc =
      dm_json_read_sensitive((NULL != pcReqJson && uReqLen > 0u) ? pcReqJson : "{}",
                             (NULL != pcReqJson && uReqLen > 0u) ? uReqLen : 2u, 16384u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcAction = dm_json_str(pstRoot, "/action", "");
  if (0 == strcmp(pcAction, "list"))
  {
    bf_cluster_allow_ent_st astAllow[BF_CLUSTER_ALLOW_MAX];
    uint32 u32Cnt = 0u;
    uint32 u32I = 0u;
    dm_json_doc_free(pstDoc);
    iRc = bf_cluster_allowlist_list(astAllow, BF_CLUSTER_ALLOW_MAX, &u32Cnt);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, 512u);
    bf__jbuf_append(&stB, "{\"ok\":true,\"allowlist\":[");
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if (u32I > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_str(&stB, DM_FALSE, "device_id", astAllow[u32I].acDeviceID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "device_name", astAllow[u32I].acDeviceName);
      bf__jbuf_kv_u64(&stB, DM_TRUE, "role_tier", (uint64)astAllow[u32I].u32RoleTier);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "revoked", (int64)astAllow[u32I].iRevoked);
      bf__jbuf_append(&stB, "}");
    }
    bf__jbuf_append(&stB, "]}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  {
    bool_t bFullLogout =
        ((0 == strcmp(pcAction, "logout")) && ('\0' == dm_json_str(pstRoot, "/device_id", "")[0]) &&
         ('\0' == dm_json_str(pstRoot, "/session_token", "")[0]))
            ? DM_TRUE
            : DM_FALSE;
    dm_json_doc_free(pstDoc);

    memset(&stQr, 0, sizeof(stQr));
    {
      char *pcMut = (char *)dm_malloc_tag(uReqLen + 1u, BF_MEM_TAG_JSON_SENS);
      if (NULL == pcMut)
      {
        bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, NULL);
        return DM_ALLOC;
      }
      if (uReqLen > 0u)
      {
        memcpy(pcMut, pcReqJson, uReqLen);
      }
      pcMut[uReqLen] = '\0';
      iRc = bf_cluster_enroll_rpc(u8Flags, pcMut, uReqLen, &stQr);
      dm_crypto_zero(pcMut, uReqLen + 1u);
      dm_free_tag(pcMut);
    }
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    if (DM_TRUE == bFullLogout)
    {
      bf__rpc_iso_on_logout();
    }
  }
  bf__jbuf_init(&stB, 384u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  if ('\0' != stQr.acQrUri[0])
  {
    bf__jbuf_kv_str(&stB, DM_TRUE, "qr_uri", stQr.acQrUri);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "expires_ms", stQr.i64ExpiresMs);
  }
  {
    char acPubHex[DM_CRYPTO_ED25519_PUB_LEN * 2u + 1u];
    memset(acPubHex, 0, sizeof(acPubHex));
    if (DM_OK == bf_cluster_get_local_ed25519_pub_hex(acPubHex, sizeof(acPubHex)))
    {
      bf__jbuf_kv_str(&stB, DM_TRUE, "ed25519_pub", acPubHex);
    }
  }
  bf__rpc_append_acct_fields(&stB, DM_FALSE);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

static const char *bf__rpc_enroll_special_err_msg(dm_in int iRc)
{
  if (DM_NOT_FOUND == iRc)
  {
    return "unauthorized: primary device is not logged in to any account";
  }
  if (DM_INVALID == iRc)
  {
    return "unauthorized: account_name and passphrase are required";
  }
  if (DM_PERM == iRc)
  {
    return "unauthorized: account_name does not match primary device";
  }
  if (BF_SEC_E_BAD_TOKEN == iRc)
  {
    return "unauthorized: passphrase mismatch";
  }
  if (DM_TIMEOUT == iRc)
  {
    return "unauthorized: pairing QR expired";
  }
  if (DM_CRYPTO_AUTH == iRc)
  {
    return "unauthorized: invalid pairing QR signature";
  }
  return "unauthorized: enrollment credentials rejected";
}

bool_t bf__rpc_http_handle_enroll_special(dm_in const dm_http_req_st *pstReq, dm_in bool_t bAuthed,
                                          dm_in int64 i64EnvID, dm_in const char *pcCorsOrigin,
                                          dm_in bf__rpc_http_reply_cb pfTestReply,
                                          dm_io void *pvTestUser)
{
  char acAcct[128];
  char acPubHex[DM_CRYPTO_ED25519_PUB_LEN * 2u + 1u];
  char acSessTok[65];
  char acDevIdOut[BF_CLUSTER_DEV_ID_CAP];
  char acDevIdIn[BF_CLUSTER_DEV_ID_CAP];
  char acDevNameIn[128];
  uint32 u32RoleTier = BF_ROLE_TIER_CONTROL_ONLY;
  dm_json_doc_t *pstDoc = NULL;
  const char *pcExParams = NULL;
  size_t uExParamsLen = 0u;
  int iErr = DM_OK;
  int iExRc = DM_PERM;
  bf_jbuf_st stResp;
  char acId[32];

  if (DM_TRUE == bAuthed)
  {
    if (DM_FALSE == bf__rpc_http_try_mobile_logout(pstReq, (const char *)pstReq->pu8Body,
                                                   (size_t)pstReq->u32BodyLen))
    {
      return DM_FALSE;
    }
    if ((NULL != pstReq->pu8Body) && (pstReq->u32BodyLen > 0u))
    {
      dm_crypto_zero((void *)(uintptr_t)pstReq->pu8Body, (size_t)pstReq->u32BodyLen);
    }
    bf__jbuf_init(&stResp, 128u);
    (void)snprintf(acId, sizeof(acId), "%lld", (long long)i64EnvID);
    bf__jbuf_append(&stResp, "{\"id\":");
    bf__jbuf_append(&stResp, acId);
    bf__jbuf_append(&stResp, ",\"ok\":true,\"result\":{\"ok\":true,\"revoked\":true}}");
    bf__rpc_http_send_cors_json(pstReq->u64ConnID, pcCorsOrigin, pfTestReply, pvTestUser, 200,
                                stResp.pcBuf, stResp.uLen);
    bf__jbuf_fini(&stResp);
    return DM_TRUE;
  }

  memset(acAcct, 0, sizeof(acAcct));
  memset(acPubHex, 0, sizeof(acPubHex));
  memset(acSessTok, 0, sizeof(acSessTok));
  memset(acDevIdOut, 0, sizeof(acDevIdOut));
  memset(acDevIdIn, 0, sizeof(acDevIdIn));
  memset(acDevNameIn, 0, sizeof(acDevNameIn));

  if (DM_OK == bf__json_extract_top_params((const char *)pstReq->pu8Body,
                                           (size_t)pstReq->u32BodyLen, &pcExParams, &uExParamsLen))
  {
    char *pcMut = (char *)dm_malloc_tag(uExParamsLen + 1u, BF_MEM_TAG_JSON_SENS);
    pstDoc = dm_json_read_sensitive(pcExParams, uExParamsLen, 16384u, &iErr);
    if (NULL != pstDoc)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
      bf_str_copy(acDevIdIn, sizeof(acDevIdIn), dm_json_str(pstR, "/device_id", ""));
      bf_str_copy(acDevNameIn, sizeof(acDevNameIn), dm_json_str(pstR, "/device_name", ""));
      u32RoleTier = (uint32)dm_json_u64(pstR, "/role_tier", BF_ROLE_TIER_CONTROL_ONLY);
      dm_json_doc_free(pstDoc);
    }
    if (NULL != pcMut)
    {
      if (uExParamsLen > 0u)
      {
        memcpy(pcMut, pcExParams, uExParamsLen);
      }
      pcMut[uExParamsLen] = '\0';
      iExRc = bf_cluster_enroll_verify_client(DM_FRAME_F_SENSITIVE, pcMut, uExParamsLen, acAcct,
                                              sizeof(acAcct), acPubHex, sizeof(acPubHex));
      dm_crypto_zero(pcMut, uExParamsLen + 1u);
      dm_free_tag(pcMut);
      if (DM_OK == iExRc)
      {
        iExRc = bf_cluster_session_token_issue(acDevIdIn, acDevNameIn, u32RoleTier, acSessTok,
                                               sizeof(acSessTok), acDevIdOut, sizeof(acDevIdOut));
      }
    }
    else
    {
      iExRc = DM_ALLOC;
    }
  }
  else
  {
    iExRc = DM_INVALID;
  }
  if ((NULL != pstReq->pu8Body) && (pstReq->u32BodyLen > 0u))
  {
    dm_crypto_zero((void *)(uintptr_t)pstReq->pu8Body, (size_t)pstReq->u32BodyLen);
  }
  if (DM_OK != iExRc)
  {
    dm_crypto_zero(acSessTok, sizeof(acSessTok));
    bf__rpc_http_reply_err_cors(pstReq->u64ConnID, pcCorsOrigin, pfTestReply, pvTestUser, 401,
                                iExRc, bf__rpc_enroll_special_err_msg(iExRc));
    return DM_TRUE;
  }

  bf__jbuf_init(&stResp, 512u);
  (void)snprintf(acId, sizeof(acId), "%lld", (long long)i64EnvID);
  bf__jbuf_append(&stResp, "{\"id\":");
  bf__jbuf_append(&stResp, acId);
  bf__jbuf_append(&stResp, ",\"ok\":true,\"result\":{");
  bf__jbuf_kv_bool(&stResp, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stResp, DM_TRUE, "account_name", acAcct);
  bf__jbuf_kv_str(&stResp, DM_TRUE, "session_token", acSessTok);
  if ('\0' != acDevIdOut[0])
  {
    bf__jbuf_kv_str(&stResp, DM_TRUE, "device_id", acDevIdOut);
  }
  if ('\0' != acPubHex[0])
  {
    bf__jbuf_kv_str(&stResp, DM_TRUE, "ed25519_pub", acPubHex);
  }
  bf__rpc_append_acct_fields(&stResp, DM_FALSE);
  bf__jbuf_append(&stResp, "}}");
  dm_crypto_zero(acSessTok, sizeof(acSessTok));
  bf__rpc_http_send_cors_json(pstReq->u64ConnID, pcCorsOrigin, pfTestReply, pvTestUser, 200,
                              stResp.pcBuf, stResp.uLen);
  if (NULL != stResp.pcBuf)
  {
    dm_crypto_zero(stResp.pcBuf, stResp.uLen);
  }
  bf__jbuf_fini(&stResp);
  return DM_TRUE;
}

/* 10. proxy.upstream.upsert (6916) */
static int bf__rpc_h_proxy_upstream_upsert(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                           dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;

  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_PROXY_E_SENSITIVE_REQUIRED, "sensitive flag required");
    return BF_PROXY_E_SENSITIVE_REQUIRED;
  }
  pstDoc =
      dm_json_read_sensitive((NULL != pcReqJson && uReqLen > 0u) ? pcReqJson : "{}",
                             (NULL != pcReqJson && uReqLen > 0u) ? uReqLen : 2u, 16384u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  dm_json_doc_free(pstDoc);

  if (NULL != g_stLocalRpc.stOpt.pfProxyDispatch)
  {
    return g_stLocalRpc.stOpt.pfProxyDispatch(u32Role, u8Flags, BF_RPC_PROXY_UPSTREAM_UPSERT,
                                              pcReqJson, uReqLen, pfDone, pvUser,
                                              g_stLocalRpc.stOpt.pvProxyUser);
  }
  bf__rpc_emit_err(pfDone, pvUser, DM_UNSUPPORTED, "proxy module not mounted");
  return DM_UNSUPPORTED;
}

extern int gate_acct_vault_unlock_kek(const uint8 au8Kek[32], uint16 u16Mode);
extern int gate_acct_vault_unlock_passphrase(const char *pcPass, uint32 u32Iters);

static bool_t sens__hex32(const char *pcHex, uint8 au8Out[32])
{
  size_t uI = 0u;
  if ((NULL == pcHex) || (64u != strlen(pcHex)))
    return DM_FALSE;
  for (uI = 0u; uI < 32u; uI++)
  {
    int a = pcHex[uI * 2u], b = pcHex[uI * 2u + 1u];
    int hi = (a >= '0' && a <= '9')                 ? (a - '0')
             : ((a | 32) >= 'a' && (a | 32) <= 'f') ? ((a | 32) - 'a' + 10)
                                                    : -1;
    int lo = (b >= '0' && b <= '9')                 ? (b - '0')
             : ((b | 32) >= 'a' && (b | 32) <= 'f') ? ((b | 32) - 'a' + 10)
                                                    : -1;
    if ((hi < 0) || (lo < 0))
      return DM_FALSE;
    au8Out[uI] = (uint8)((hi << 4) | lo);
  }
  return DM_TRUE;
}

/* 11. sec.vault.unlock (4624) */
static int bf__rpc_h_sec_vault_unlock(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                      dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK, iRc = DM_INVALID;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcHex = NULL, *pcPass = NULL;
  uint32 uIters = 0u, uMode = 0u;
  uint8 au8Kek[32];
  bf_jbuf_st stB;

  (void)u32Role;
  if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
  {
    bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "sensitive flag required");
    return BF_SEC_E_SENSITIVE_REQUIRED;
  }
  pstDoc = dm_json_read_sensitive((NULL != pcReqJson && uReqLen > 0u) ? pcReqJson : "{}",
                                  (NULL != pcReqJson && uReqLen > 0u) ? uReqLen : 2u, 4096u, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcHex = dm_json_str(pstR, "/kek_hex", "");
  pcPass = dm_json_str(pstR, "/passphrase", "");
  uIters = (uint32)dm_json_u64(pstR, "/kdf_iters", 0u);
  if ('\0' != pcHex[0])
  {
    if (DM_TRUE == sens__hex32(pcHex, au8Kek))
      iRc = gate_acct_vault_unlock_kek(au8Kek, 1u);
    dm_crypto_zero(au8Kek, sizeof(au8Kek));
    uMode = 1u;
  }
  else if ('\0' != pcPass[0])
  {
    iRc = gate_acct_vault_unlock_passphrase(pcPass, uIters);
    uMode = 2u;
  }
  dm_json_doc_free(pstDoc);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, "vault unlock failed");
    return iRc;
  }
  iRc = bf__rpc_iso_mount_active_after_unlock();
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, "active account vault mount failed");
    return iRc;
  }
  bf__jbuf_init(&stB, 128u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "unlocked", DM_TRUE);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "kdf_mode", uMode);
  bf__jbuf_append_n(&stB, "}", 1u);
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

static const bf__sens_entry_st g_astSensTable[] = {
    {BF_RPC_DM_HELLO, bf__rpc_h_dm_hello},
    {BF_RPC_SEC_VAULT_SUBMIT, bf__rpc_h_sec_vault_submit},
    {BF_RPC_SEC_VAULT_UPSERT, bf__rpc_h_sec_vault_upsert},
    {BF_RPC_SEC_VAULT_UNLOCK, bf__rpc_h_sec_vault_unlock},
    {BF_RPC_ACCT_PROVIDER_UPSERT, bf__rpc_h_acct_provider_upsert},
    {BF_RPC_ACCT_PROXY_SET, bf__rpc_h_acct_proxy_set},
    {BF_RPC_TOOL_BROWSER_AUTOFILL, bf__rpc_h_tool_browser_autofill},
    {BF_RPC_DEV_SEC_TICKET_FORWARD, bf__rpc_h_dev_sec_ticket_forward},
    {BF_RPC_DEV_CLUSTER_ENROLL, bf__rpc_h_dev_cluster_enroll},
    {BF_RPC_PROXY_UPSTREAM_UPSERT, bf__rpc_h_proxy_upstream_upsert}};

int bf__rpc_dispatch_sensitive(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(g_astSensTable); u32I++)
  {
    if (g_astSensTable[u32I].u32LinkID == u32LinkID)
    {
      return g_astSensTable[u32I].pfFn(u32Role, u8Flags, pcReqJson, uReqLen, pfDone, pvUser);
    }
  }
  bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, "sensitive rpc handler missing");
  return DM_LINK_ERR_NOT_FOUND;
}
