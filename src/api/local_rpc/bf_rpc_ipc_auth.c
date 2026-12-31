/**
 ******************************************************************************
 * @file    bf_rpc_ipc_auth.c
 * @brief   L4 Local RPC 连接角色绑定表与本机 IPC 0600 安全监听及凭据文件生命周期。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.ipc_auth"

#include "bf_rpc_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_dfx_log.h"

#include <dm/fs_util.h>
#include <dm/link_ipc.h>

#include <stdio.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stIpcConnErrRlBkt;
static bf_dfx_rl_bucket_st s_stHttpAuthDenyRl;
static bf_dfx_rl_bucket_st s_stHttpRoleEscRl;
static bf_dfx_rl_bucket_st s_stWsRoleEscRl;
static bf_dfx_rl_bucket_st s_stLinkRoleEscRl;
static bf_dfx_rl_bucket_st s_stMobileClampRl;
static bf_dfx_rl_bucket_st s_stMobilePolicyDenyRl;

static int bf__rpc_ipc_join_path(dm_in const char *pcDir, dm_in const char *pcName,
                                 dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uDirLen = 0u;
  int iN = 0;

  if ((NULL == pcDir) || ('\0' == pcDir[0]) || (NULL == pcName) || (NULL == pcOut) || (uCap < 4u))
  {
    return DM_INVALID;
  }
  uDirLen = strlen(pcDir);
  while ((uDirLen > 1u) && (('/' == pcDir[uDirLen - 1u]) || ('\\' == pcDir[uDirLen - 1u])))
  {
    uDirLen--;
  }
  iN = snprintf(pcOut, uCap, "%.*s/%s", (int)uDirLen, pcDir, pcName);
  if ((iN <= 0) || ((size_t)iN >= uCap))
  {
    pcOut[0] = '\0';
    return DM_OVERFLOW;
  }
  return DM_OK;
}

static void bf__rpc_ipc_wipe_file_zeros(dm_in const char *pcPath)
{
  FILE *pf = fopen(pcPath, "r+b");
  uint8 au8Zero[128];
  long lSize = 0L;
  long lRem = 0L;

  if (NULL == pf)
  {
    return;
  }
  memset(au8Zero, 0, sizeof(au8Zero));
  if (0 == fseek(pf, 0L, SEEK_END))
  {
    lSize = ftell(pf);
  }
  if (0 != fseek(pf, 0L, SEEK_SET))
  {
    (void)fclose(pf);
    return;
  }
  lRem = (lSize > 0L) ? lSize : (long)sizeof(au8Zero);
  while (lRem > 0L)
  {
    size_t uChunk = ((size_t)lRem > sizeof(au8Zero)) ? sizeof(au8Zero) : (size_t)lRem;
    if (0u == fwrite(au8Zero, 1u, uChunk, pf))
    {
      break;
    }
    lRem -= (long)uChunk;
  }
  (void)fflush(pf);
  (void)fclose(pf);
}

static void bf__rpc_ipc_wipe_and_unlink(dm_in const char *pcPath, dm_in bool_t bWipeContent)
{
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return;
  }
  if (DM_TRUE == bWipeContent)
  {
    bf__rpc_ipc_wipe_file_zeros(pcPath);
  }
  (void)remove(pcPath);
}

bf__rpc_conn_auth_st *bf__rpc_conn_find(dm_in dm_conn_id_t u64ConnID)
{
  uint32 u32I = 0u;
  uint64 u64CurEpoch = bf__rpc_session_auth_epoch();
  if (DM_CONN_ID_INVALID == u64ConnID)
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_RPC_CONN_AUTH_CAP; u32I++)
  {
    if ((DM_TRUE == g_stLocalRpc.astConnAuth[u32I].bUsed) &&
        (u64ConnID == g_stLocalRpc.astConnAuth[u32I].u64ConnID))
    {
      if (g_stLocalRpc.astConnAuth[u32I].u64AuthEpoch != u64CurEpoch)
      {
        memset(&g_stLocalRpc.astConnAuth[u32I], 0, sizeof(g_stLocalRpc.astConnAuth[u32I]));
        return NULL;
      }
      return &g_stLocalRpc.astConnAuth[u32I];
    }
  }
  return NULL;
}

void bf__rpc_conn_auth_clear_all(void)
{
  memset(g_stLocalRpc.astConnAuth, 0, sizeof(g_stLocalRpc.astConnAuth));
}

bool_t bf__rpc_conn_bind(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32Role)
{
  bf__rpc_conn_auth_st *pstE = NULL;
  uint32 u32I = 0u;
  if ((DM_CONN_ID_INVALID == u64ConnID) || (DM_FALSE == bf__rpc_role_is_valid_single(u32Role)))
  {
    return DM_FALSE;
  }
  pstE = bf__rpc_conn_find(u64ConnID);
  if (NULL == pstE)
  {
    for (u32I = 0u; u32I < BF_RPC_CONN_AUTH_CAP; u32I++)
    {
      if (DM_FALSE == g_stLocalRpc.astConnAuth[u32I].bUsed)
      {
        pstE = &g_stLocalRpc.astConnAuth[u32I];
        break;
      }
    }
  }
  if (NULL == pstE)
  {
    bf__rpc_sec_deny_log("HTTP_AUTH_DENY", DM_PERM, "conn_bind", u32Role, 0u, u64ConnID,
                         "conn_auth_table_full");
    return DM_FALSE;
  }
  pstE->bUsed = DM_TRUE;
  pstE->u64ConnID = u64ConnID;
  pstE->bAuthed = DM_TRUE;
  pstE->u32BoundRole = u32Role;
  pstE->u64AuthEpoch = bf__rpc_session_auth_epoch();
  return DM_TRUE;
}

uint32 bf__ws_parse_role(dm_in const char *pcRole)
{
  if ((NULL == pcRole) || ('\0' == pcRole[0]) || (0 == strcmp(pcRole, "ui")))
  {
    return DM_ROLE_UI;
  }
  if (0 == strcmp(pcRole, "mobile"))
  {
    return DM_ROLE_MOBILE;
  }
  if (0 == strcmp(pcRole, "shell"))
  {
    return DM_ROLE_SHELL;
  }
  if (0 == strcmp(pcRole, "cli"))
  {
    return DM_ROLE_CLI;
  }
  if (0 == strcmp(pcRole, "diag"))
  {
    return DM_ROLE_DIAG;
  }
  if (0 == strcmp(pcRole, "peer"))
  {
    return DM_ROLE_PEER;
  }
  return 0u;
}

const char *bf__rpc_role_name(dm_in uint32 u32Role)
{
  switch (u32Role)
  {
  case DM_ROLE_UI:
    return "ui";
  case DM_ROLE_MOBILE:
    return "mobile";
  case DM_ROLE_SHELL:
    return "shell";
  case DM_ROLE_CLI:
    return "cli";
  case DM_ROLE_DIAG:
    return "diag";
  case DM_ROLE_PEER:
    return "peer";
  default:
    return "unknown";
  }
}

void bf__rpc_sec_deny_log(dm_in const char *pcOp, dm_in int iRc, dm_in const char *pcTransport,
                          dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                          dm_in dm_conn_id_t u64ConnID, dm_in const char *pcReason)
{
  const char *pcSafeOp = (NULL != pcOp) ? pcOp : "SEC_DENY";
  const char *pcSafeTr = (NULL != pcTransport) ? pcTransport : "";
  const char *pcSafeReason = (NULL != pcReason) ? pcReason : "";
  bf_dfx_ctx_st stDfx = {.pcOp = pcSafeOp, .i32Rc = iRc};

  if (0 == strcmp(pcSafeOp, "MOBILE_ROLE_CLAMP"))
  {
    BF_DFX_INFO_RL(&s_stMobileClampRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "tr=%s conn=%llu claimed=ui bound=mobile", pcSafeTr,
                   (unsigned long long)u64ConnID);
    return;
  }
  if (0 == strcmp(pcSafeOp, "HTTP_AUTH_DENY"))
  {
    BF_DFX_WARN_RL(&s_stHttpAuthDenyRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "path=%s conn=%llu reason=%s", pcSafeTr, (unsigned long long)u64ConnID,
                   pcSafeReason);
    return;
  }
  if (0 == strcmp(pcSafeOp, "MOBILE_POLICY_DENY"))
  {
    BF_DFX_WARN_RL(&s_stMobilePolicyDenyRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "link_id=%u role=%s reason=%s", (unsigned)u32LinkID, bf__rpc_role_name(u32Role),
                   pcSafeReason);
    return;
  }
  if (0 == strcmp(pcSafeOp, "WS_ROLE_ESCALATION_DENY"))
  {
    BF_DFX_WARN_RL(&s_stWsRoleEscRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "tr=%s conn=%llu role=%u link_id=%u reason=%s", pcSafeTr,
                   (unsigned long long)u64ConnID, (unsigned)u32Role, (unsigned)u32LinkID,
                   pcSafeReason);
    return;
  }
  if (0 == strcmp(pcSafeOp, "LINK_ROLE_ESCALATION_DENY"))
  {
    BF_DFX_WARN_RL(&s_stLinkRoleEscRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "tr=%s conn=%llu role=%u link_id=%u reason=%s", pcSafeTr,
                   (unsigned long long)u64ConnID, (unsigned)u32Role, (unsigned)u32LinkID,
                   pcSafeReason);
    return;
  }
  BF_DFX_WARN_RL(&s_stHttpRoleEscRl, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                 "tr=%s conn=%llu role=%u link_id=%u reason=%s", pcSafeTr,
                 (unsigned long long)u64ConnID, (unsigned)u32Role, (unsigned)u32LinkID,
                 pcSafeReason);
}

bf__rpc_tok_kind_et bf__rpc_classify_auth_token_dev(dm_in const char *pcCandidate,
                                                    dm_out char *pcMobileDevOutOpt,
                                                    dm_in size_t uDevCap)
{
  size_t uExpLen = 0u;
  size_t uGotLen = 0u;

  if ((NULL != pcMobileDevOutOpt) && (uDevCap > 0u))
  {
    pcMobileDevOutOpt[0] = '\0';
  }
  if (DM_FALSE == g_stLocalRpc.bHasAuthToken)
  {
    return BF_RPC_TOK_NOAUTH;
  }
  if ((NULL == pcCandidate) || ('\0' == pcCandidate[0]))
  {
    return BF_RPC_TOK_NONE;
  }
  uExpLen = strlen(g_stLocalRpc.acAuthToken);
  uGotLen = strlen(pcCandidate);
  if ((uExpLen > 0u) && (uGotLen == uExpLen) &&
      (DM_TRUE == dm_crypto_const_eq(g_stLocalRpc.acAuthToken, pcCandidate, uExpLen)))
  {
    return BF_RPC_TOK_LOCAL;
  }
  if ((NULL != pcMobileDevOutOpt) && (uDevCap > 0u))
  {
    if (DM_TRUE == bf_cluster_session_token_verify_dev(pcCandidate, pcMobileDevOutOpt, uDevCap))
    {
      return BF_RPC_TOK_MOBILE;
    }
  }
  else if (DM_TRUE == bf_cluster_session_token_verify(pcCandidate))
  {
    return BF_RPC_TOK_MOBILE;
  }
  return BF_RPC_TOK_NONE;
}

bf__rpc_tok_kind_et bf__rpc_classify_auth_token(dm_in const char *pcCandidate)
{
  return bf__rpc_classify_auth_token_dev(pcCandidate, NULL, 0u);
}

void bf__rpc_ws_mobile_track(dm_io bf__rpc_ws_conn_st *pstWs, dm_in const char *pcDevID)
{
  if ((NULL == pstWs) || (DM_ROLE_MOBILE != pstWs->u32Role) || (NULL == pcDevID) ||
      ('\0' == pcDevID[0]))
  {
    return;
  }
  if (0 == strcmp(pstWs->acMobileDevID, pcDevID))
  {
    return;
  }
  if ('\0' != pstWs->acMobileDevID[0])
  {
    bf_cluster_mobile_session_set(pstWs->acMobileDevID, DM_FALSE);
  }
  bf_str_copy(pstWs->acMobileDevID, sizeof(pstWs->acMobileDevID), pcDevID);
  bf_cluster_mobile_session_set(pstWs->acMobileDevID, DM_TRUE);
}

void bf__rpc_ws_mobile_untrack(dm_io bf__rpc_ws_conn_st *pstWs)
{
  if ((NULL == pstWs) || ('\0' == pstWs->acMobileDevID[0]))
  {
    return;
  }
  bf_cluster_mobile_session_set(pstWs->acMobileDevID, DM_FALSE);
  pstWs->acMobileDevID[0] = '\0';
}

bf__rpc_tok_kind_et bf__rpc_http_classify_req(dm_in const dm_http_req_st *pstReq,
                                              dm_out bool_t *pbHasAuthHdrOut)
{
  const char *pcAuth = NULL;
  const char *pcXTok = NULL;
  const char *pcBearer = NULL;
  const char *pcCand = NULL;
  const char *pcPath = "";
  bool_t bHasAuth = DM_FALSE;
  bool_t bHasXTok = DM_FALSE;
  bf__rpc_tok_kind_et eKind = BF_RPC_TOK_NONE;

  if (NULL != pbHasAuthHdrOut)
  {
    *pbHasAuthHdrOut = DM_FALSE;
  }
  if (DM_FALSE == g_stLocalRpc.bHasAuthToken)
  {
    return BF_RPC_TOK_NOAUTH;
  }
  if (NULL == pstReq)
  {
    return BF_RPC_TOK_NONE;
  }
  pcPath = (NULL != pstReq->pcPath) ? pstReq->pcPath : "";
  pcAuth = pstReq->pcAuthHeader;
  pcXTok = dm_http_req_header_get(pstReq, "X-BotFlow-Token");
  bHasAuth = ((NULL != pcAuth) && ('\0' != pcAuth[0])) ? DM_TRUE : DM_FALSE;
  bHasXTok = ((NULL != pcXTok) && ('\0' != pcXTok[0])) ? DM_TRUE : DM_FALSE;
  if (((DM_TRUE == bHasAuth) || (DM_TRUE == bHasXTok)) && (NULL != pbHasAuthHdrOut))
  {
    *pbHasAuthHdrOut = DM_TRUE;
  }
  if (DM_TRUE == bHasAuth)
  {
    if ((0 != strncmp(pcAuth, "Bearer ", 7u)) || ('\0' == pcAuth[7]))
    {
      bf__rpc_sec_deny_log("HTTP_AUTH_DENY", DM_PERM, pcPath, 0u, 0u, pstReq->u64ConnID,
                           "malformed_auth_hdr");
      return BF_RPC_TOK_NONE;
    }
    pcBearer = pcAuth + 7u;
  }
  if ((DM_TRUE == bHasAuth) && (DM_TRUE == bHasXTok))
  {
    size_t uBLen = strlen(pcBearer);
    if ((uBLen != strlen(pcXTok)) || (DM_FALSE == dm_crypto_const_eq(pcBearer, pcXTok, uBLen)))
    {
      bf__rpc_sec_deny_log("HTTP_AUTH_DENY", DM_PERM, pcPath, 0u, 0u, pstReq->u64ConnID,
                           "dual_hdr_mismatch");
      return BF_RPC_TOK_NONE;
    }
  }
  pcCand = (DM_TRUE == bHasAuth) ? pcBearer : pcXTok;
  if (NULL == pcCand)
  {
    return BF_RPC_TOK_NONE;
  }
  eKind = bf__rpc_classify_auth_token(pcCand);
  if (BF_RPC_TOK_NONE == eKind)
  {
    bf__rpc_sec_deny_log("HTTP_AUTH_DENY", DM_PERM, pcPath, 0u, 0u, pstReq->u64ConnID, "bad_token");
  }
  return eKind;
}

int bf__rpc_resolve_hello_role(dm_in const char *pcTransport, dm_in dm_conn_id_t u64ConnID,
                               dm_in bf__rpc_tok_kind_et eTokKind, dm_in uint32 u32ClaimedRole,
                               dm_in bool_t bAllowLegacyUiClamp, dm_out uint32 *pu32BoundOut)
{
  const char *pcEscOp = "HTTP_ROLE_ESCALATION_DENY";

  if ((NULL == pu32BoundOut) || (DM_FALSE == bf__rpc_role_is_valid_single(u32ClaimedRole)))
  {
    return DM_INVALID;
  }
  *pu32BoundOut = 0u;
  if ((NULL != pcTransport) && (0 == strcmp(pcTransport, "ws")))
  {
    pcEscOp = "WS_ROLE_ESCALATION_DENY";
  }
  else if ((NULL != pcTransport) && (0 == strcmp(pcTransport, "link")))
  {
    pcEscOp = "LINK_ROLE_ESCALATION_DENY";
  }
  if (BF_RPC_TOK_MOBILE == eTokKind)
  {
    if (DM_ROLE_MOBILE == u32ClaimedRole)
    {
      *pu32BoundOut = DM_ROLE_MOBILE;
      return DM_OK;
    }
    if ((DM_ROLE_UI == u32ClaimedRole) && (DM_TRUE == bAllowLegacyUiClamp))
    {
      *pu32BoundOut = DM_ROLE_MOBILE;
      bf__rpc_sec_deny_log("MOBILE_ROLE_CLAMP", DM_OK, pcTransport, DM_ROLE_MOBILE, 1u, u64ConnID,
                           "legacy_ui_clamped");
      return DM_OK;
    }
    bf__rpc_sec_deny_log(pcEscOp, DM_PERM, pcTransport, u32ClaimedRole, 1u, u64ConnID,
                         "mobile_tok_role_escalation");
    return DM_PERM;
  }
  if ((BF_RPC_TOK_LOCAL == eTokKind) || (BF_RPC_TOK_NOAUTH == eTokKind))
  {
    *pu32BoundOut = u32ClaimedRole;
    return DM_OK;
  }
  return DM_PERM;
}

int bf__rpc_http_resolve_role(dm_in const dm_http_req_st *pstReq, dm_in uint32 u32LinkID,
                              dm_in bool_t bIsHello, dm_in bool_t bIsPing,
                              dm_in bf__rpc_tok_kind_et eHdrTok, dm_in bool_t bHasAuthHdr,
                              dm_in bf__rpc_tok_kind_et eBodyTok, dm_in uint32 u32ClaimedRole,
                              dm_in const bf__rpc_conn_auth_st *pstEnt, dm_out uint32 *pu32RoleOut,
                              dm_out int *piHttpStatusOut, dm_out const char **ppcErrMsgOut)
{
  bool_t bConnAuthed = ((NULL != pstEnt) && (DM_TRUE == pstEnt->bAuthed) &&
                        (DM_TRUE == bf__rpc_role_is_valid_single(pstEnt->u32BoundRole)))
                           ? DM_TRUE
                           : DM_FALSE;

  *pu32RoleOut = 0u;
  *piHttpStatusOut = 200;
  *ppcErrMsgOut = NULL;

  if (DM_TRUE == bIsHello)
  {
    bf__rpc_tok_kind_et eEffTok = BF_RPC_TOK_NONE;
    if (0u == u32ClaimedRole)
    {
      *piHttpStatusOut = 400;
      *ppcErrMsgOut = "unknown hello role";
      return DM_INVALID;
    }
    if ((BF_RPC_TOK_NONE != eHdrTok) && (BF_RPC_TOK_NONE != eBodyTok) && (eHdrTok != eBodyTok))
    {
      bf__rpc_sec_deny_log("HTTP_ROLE_ESCALATION_DENY", DM_PERM, "http", u32ClaimedRole, u32LinkID,
                           pstReq->u64ConnID, "hello_hdr_body_tok_conflict");
      *piHttpStatusOut = 403;
      *ppcErrMsgOut = "conflicting auth tokens in header and body";
      return DM_PERM;
    }
    eEffTok = (BF_RPC_TOK_NONE != eHdrTok) ? eHdrTok : eBodyTok;
    if (BF_RPC_TOK_NONE == eEffTok)
    {
      *pu32RoleOut = u32ClaimedRole;
      return DM_OK;
    }
    if (DM_OK != bf__rpc_resolve_hello_role("http", pstReq->u64ConnID, eEffTok, u32ClaimedRole,
                                            (DM_FALSE == bConnAuthed) ? DM_TRUE : DM_FALSE,
                                            pu32RoleOut))
    {
      *piHttpStatusOut = 403;
      *ppcErrMsgOut = "hello role escalation rejected";
      return DM_PERM;
    }
    if ((DM_TRUE == bConnAuthed) && (pstEnt->u32BoundRole != *pu32RoleOut))
    {
      bf__rpc_sec_deny_log("HTTP_ROLE_ESCALATION_DENY", DM_PERM, "http", *pu32RoleOut, u32LinkID,
                           pstReq->u64ConnID, "keepalive_rehello_role_change");
      *piHttpStatusOut = 403;
      *ppcErrMsgOut = "cannot change bound connection role";
      return DM_PERM;
    }
    return DM_OK;
  }

  if ((BF_RPC_TOK_LOCAL == eHdrTok) || (BF_RPC_TOK_MOBILE == eHdrTok))
  {
    uint32 u32TokRole = (BF_RPC_TOK_MOBILE == eHdrTok) ? DM_ROLE_MOBILE : DM_ROLE_UI;
    if ((DM_TRUE == bConnAuthed) && (pstEnt->u32BoundRole != u32TokRole))
    {
      bf__rpc_sec_deny_log("HTTP_ROLE_ESCALATION_DENY", DM_PERM, "http", u32TokRole, u32LinkID,
                           pstReq->u64ConnID, "keepalive_role_mismatch");
      *piHttpStatusOut = 403;
      *ppcErrMsgOut = "cannot switch role on keep-alive connection";
      return DM_PERM;
    }
    *pu32RoleOut = u32TokRole;
    return DM_OK;
  }
  if (BF_RPC_TOK_NOAUTH == eHdrTok)
  {
    *pu32RoleOut = (DM_TRUE == bConnAuthed) ? pstEnt->u32BoundRole : DM_ROLE_UI;
    return DM_OK;
  }
  if ((DM_FALSE == bHasAuthHdr) && (DM_TRUE == bConnAuthed))
  {
    *pu32RoleOut = pstEnt->u32BoundRole;
    return DM_OK;
  }
  if (DM_TRUE == bIsPing)
  {
    *pu32RoleOut = DM_ROLE_MOBILE;
    return DM_OK;
  }
  *piHttpStatusOut = 401;
  *ppcErrMsgOut = "unauthorized: valid Bearer token required";
  return DM_PERM;
}

int bf__rpc_link_resolve_hello(dm_in const dm_link_msg_st *pstMsg, dm_in uint32 u32LinkID,
                               dm_in const bf__rpc_conn_auth_st *pstEnt, dm_out uint32 *pu32RoleOut,
                               dm_out const char **ppcErrMsgOut)
{
  bf__rpc_tok_kind_et eTok = BF_RPC_TOK_NONE;
  bool_t bConnAuthed = ((NULL != pstEnt) && (DM_TRUE == pstEnt->bAuthed)) ? DM_TRUE : DM_FALSE;
  uint32 u32Role = (0u != pstMsg->u16SubID) ? (uint32)pstMsg->u16SubID : DM_ROLE_CLI;

  *pu32RoleOut = 0u;
  *ppcErrMsgOut = NULL;
  if (DM_FALSE == bf__rpc_role_is_valid_single(u32Role))
  {
    *ppcErrMsgOut = "invalid hello role";
    return DM_INVALID;
  }
  if ((NULL != pstMsg->pu8Data) && (pstMsg->u32Len > 0u))
  {
    int iTokErr = DM_OK;
    dm_json_doc_t *pstHDoc = dm_json_read_sensitive((const char *)pstMsg->pu8Data,
                                                    (size_t)pstMsg->u32Len, 16384u, &iTokErr);
    if (NULL != pstHDoc)
    {
      eTok = bf__rpc_classify_auth_token(dm_json_str(dm_json_doc_root(pstHDoc), "/token", ""));
      dm_json_doc_free(pstHDoc);
    }
  }
  if ((BF_RPC_TOK_MOBILE == eTok) &&
      (DM_OK != bf__rpc_resolve_hello_role("link", pstMsg->u64ConnID, eTok, u32Role,
                                           (DM_FALSE == bConnAuthed) ? DM_TRUE : DM_FALSE,
                                           &u32Role)))
  {
    *ppcErrMsgOut = "mobile token role escalation rejected";
    return DM_PERM;
  }
  if ((DM_TRUE == bConnAuthed) && (pstEnt->u32BoundRole != u32Role))
  {
    bf__rpc_sec_deny_log("LINK_ROLE_ESCALATION_DENY", DM_PERM, "link", u32Role, u32LinkID,
                         pstMsg->u64ConnID, "rehello_role_change");
    *ppcErrMsgOut = "cannot escalate or change bound connection role";
    return DM_PERM;
  }
  *pu32RoleOut = u32Role;
  return DM_OK;
}

int bf__rpc_ws_resolve_hello(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32LinkID,
                             dm_in const bf__rpc_ws_conn_st *pstWs,
                             dm_in bf__rpc_tok_kind_et eHelloTok, dm_in uint32 u32ClaimedRole,
                             dm_out uint32 *pu32BoundRoleOut, dm_out const char **ppcErrJsonOut)
{
  bool_t bWsAuthed = ((NULL != pstWs) && (DM_TRUE == pstWs->bAuthed)) ? DM_TRUE : DM_FALSE;
  uint32 u32BoundRole = 0u;

  *pu32BoundRoleOut = 0u;
  *ppcErrJsonOut = NULL;
  if (0u == u32ClaimedRole)
  {
    *ppcErrJsonOut = "{\"ok\":false,\"error\":{\"code\":-100001,\"name\":\"DM_INVALID\","
                     "\"message\":\"unknown ws hello role\"}}";
    return DM_INVALID;
  }
  if (BF_RPC_TOK_NONE != eHelloTok)
  {
    if (DM_OK != bf__rpc_resolve_hello_role("ws", u64ConnID, eHelloTok, u32ClaimedRole,
                                            (DM_FALSE == bWsAuthed) ? DM_TRUE : DM_FALSE,
                                            &u32BoundRole))
    {
      *ppcErrJsonOut = "{\"ok\":false,\"error\":{\"code\":-100008,\"name\":\"DM_PERM\","
                       "\"message\":\"ws hello role escalation rejected\"}}";
      return DM_PERM;
    }
  }
  else
  {
    u32BoundRole = u32ClaimedRole;
  }
  if ((DM_TRUE == bWsAuthed) && (pstWs->u32Role != u32BoundRole))
  {
    bf__rpc_sec_deny_log("WS_ROLE_ESCALATION_DENY", DM_PERM, "ws", u32BoundRole, u32LinkID,
                         u64ConnID, "ws_rehello_role_change");
    *ppcErrJsonOut = "{\"ok\":false,\"error\":{\"code\":-100008,\"name\":\"DM_PERM\","
                     "\"message\":\"cannot change bound ws role\"}}";
    return DM_PERM;
  }
  *pu32BoundRoleOut = u32BoundRole;
  return DM_OK;
}

void bf__rpc_conn_close_notify(dm_in dm_conn_id_t u64ConnID)
{
  bf__rpc_conn_auth_st *pstE = bf__rpc_conn_find(u64ConnID);
  if (NULL != pstE)
  {
    memset(pstE, 0, sizeof(*pstE));
  }
}

void bf__on_dm_link_conn_ev(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                            dm_in int iErr, dm_io void *pvUser)
{
  (void)pvUser;
  if (DM_LINK_EV_CLOSE == eEv)
  {
    if ((DM_OK != iErr) && (DM_TIMEOUT != iErr) && (DM_EOF != iErr) && (DM_ECONNRESET != iErr) &&
        (DM_EPIPE != iErr))
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "IPC_CONN_ERR", .i32Rc = iErr};
      BF_DFX_WARN_RL(&g_stIpcConnErrRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                     "conn=%llu name=%s", (unsigned long long)u64ConnID, bf_errno_name(iErr));
    }
    bf__rpc_handle_ws_close(u64ConnID);
    bf__rpc_conn_close_notify(u64ConnID);
    if (NULL != g_stLocalRpc.stOpt.pfOnConnClose)
    {
      g_stLocalRpc.stOpt.pfOnConnClose(u64ConnID);
    }
  }
}

int bf__rpc_ipc_listen_and_publish(dm_in const char *pcIpcPath)
{
  dm_link_ipc_opts_st stIpcOpts;
  char acEpPath[600];
  char acTokPath[600];
  int iRc = DM_OK;

  if ((NULL == pcIpcPath) || ('\0' == pcIpcPath[0]))
  {
    return DM_INVALID;
  }
  memset(&stIpcOpts, 0, sizeof(stIpcOpts));
  stIpcOpts.eAcl = DM_IPC_ACL_OWNER_ONLY;
  stIpcOpts.u32UnixMode = 0600u;
  stIpcOpts.bRejectRemote = 1u;
  iRc = dm_link_ipc_config_set(&stIpcOpts);
  if (DM_OK != iRc)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "IPC_CONFIG_SET_FAIL", .i32Rc = iRc}), NULL);
    return iRc;
  }
  iRc = dm_link_listen(DM_LINK_PROTO_IPC, pcIpcPath, 0u);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  g_stLocalRpc.bIpcPublished = DM_TRUE;
  if ('\0' == g_stLocalRpc.acDataDir[0])
  {
    return DM_OK;
  }
  (void)dm_fs_mkdir_p(g_stLocalRpc.acDataDir, 0700);
  if (DM_OK ==
      bf__rpc_ipc_join_path(g_stLocalRpc.acDataDir, ".ipc_endpoint", acEpPath, sizeof(acEpPath)))
  {
    int iWr = dm_fs_write_atomic(acEpPath, pcIpcPath, strlen(pcIpcPath), 0600);
    if (DM_OK != iWr)
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "IPC_ENDPOINT_WRITE_FAIL", .i32Rc = iWr}), NULL);
    }
  }
  if ((DM_TRUE == g_stLocalRpc.bHasAuthToken) &&
      (DM_OK ==
       bf__rpc_ipc_join_path(g_stLocalRpc.acDataDir, ".ipc_token", acTokPath, sizeof(acTokPath))))
  {
    int iWr = dm_fs_write_atomic(acTokPath, g_stLocalRpc.acAuthToken,
                                 strlen(g_stLocalRpc.acAuthToken), 0600);
    if (DM_OK != iWr)
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "IPC_TOKEN_WRITE_FAIL", .i32Rc = iWr}), NULL);
    }
  }
  return DM_OK;
}

void bf__rpc_ipc_cleanup_files(void)
{
  char acPath[600];

  if ((DM_TRUE != g_stLocalRpc.bIpcPublished) || ('\0' == g_stLocalRpc.acDataDir[0]))
  {
    return;
  }
  if (DM_OK == bf__rpc_ipc_join_path(g_stLocalRpc.acDataDir, ".ipc_token", acPath, sizeof(acPath)))
  {
    bf__rpc_ipc_wipe_and_unlink(acPath, DM_TRUE);
  }
  if (DM_OK ==
      bf__rpc_ipc_join_path(g_stLocalRpc.acDataDir, ".ipc_endpoint", acPath, sizeof(acPath)))
  {
    bf__rpc_ipc_wipe_and_unlink(acPath, DM_FALSE);
  }
  g_stLocalRpc.bIpcPublished = DM_FALSE;
}

bool_t bf__rpc_host_is_loopback(dm_in const char *pcHost)
{
  if ((NULL == pcHost) || ('\0' == pcHost[0]))
  {
    return DM_TRUE;
  }
  if ((0 == strcmp(pcHost, "127.0.0.1")) || (0 == strcmp(pcHost, "localhost")) ||
      (0 == strcmp(pcHost, "::1")) || (0 == strcmp(pcHost, "[::1]")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf__http_valid_port_suffix(dm_in const char *pcRest)
{
  uint32 u32Port = 0u;
  size_t uI = 0u;
  if ('\0' == pcRest[0])
  {
    return DM_TRUE;
  }
  if ((':' != pcRest[0]) || ('\0' == pcRest[1]))
  {
    return DM_FALSE;
  }
  for (uI = 1u; '\0' != pcRest[uI]; uI++)
  {
    if ((pcRest[uI] < '0') || (pcRest[uI] > '9'))
    {
      return DM_FALSE;
    }
    u32Port = (u32Port * 10u) + (uint32)(pcRest[uI] - '0');
    if (u32Port > 65535u)
    {
      return DM_FALSE;
    }
  }
  return (u32Port > 0u) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__http_is_loopback_authority(dm_in const char *pcHost)
{
  if (0 == strncmp(pcHost, "127.0.0.1", 9u))
  {
    return bf__http_valid_port_suffix(pcHost + 9u);
  }
  if (0 == strncmp(pcHost, "localhost", 9u))
  {
    return bf__http_valid_port_suffix(pcHost + 9u);
  }
  if (0 == strncmp(pcHost, "[::1]", 5u))
  {
    return bf__http_valid_port_suffix(pcHost + 5u);
  }
  return DM_FALSE;
}

bool_t bf__rpc_http_origin_is_allowed(dm_in const char *pcOrigin)
{
  size_t uLen = 0u;
  size_t uI = 0u;
  if ((NULL == pcOrigin) || ('\0' == pcOrigin[0]))
  {
    return DM_FALSE;
  }
  uLen = strlen(pcOrigin);
  if (uLen > 128u)
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    unsigned char uc = (unsigned char)pcOrigin[uI];
    if ((uc < 0x20u) || (0x7Fu == uc))
    {
      return DM_FALSE;
    }
  }
  if ((0 == strcmp(pcOrigin, "null")) || (0 == strncmp(pcOrigin, "file://", 7u)) ||
      (0 == strncmp(pcOrigin, "app://", 6u)) || (0 == strncmp(pcOrigin, "bfplugin://", 11u)) ||
      (0 == strcmp(pcOrigin, "botflow://app")) ||
      (0 == strcmp(pcOrigin, "http://appassets.androidplatform.net")) ||
      (0 == strcmp(pcOrigin, "https://appassets.androidplatform.net")) ||
      (0 == strcmp(pcOrigin, "http://appassets.botflow.local")) ||
      (0 == strcmp(pcOrigin, "https://appassets.botflow.local")))
  {
    return DM_TRUE;
  }
  if (0 == strncmp(pcOrigin, "http://", 7u))
  {
    return bf__http_is_loopback_authority(pcOrigin + 7u);
  }
  if (0 == strncmp(pcOrigin, "https://", 8u))
  {
    return bf__http_is_loopback_authority(pcOrigin + 8u);
  }
  return DM_FALSE;
}

uint32 bf__rpc_http_append_cors_hdrs(dm_in const char *pcOrigin, dm_out dm_http_hdr_kv_st *pastHdrs,
                                     dm_in uint32 u32Cap)
{
  static const char s_acMethods[] = "GET, POST, OPTIONS";
  static const char s_acHeaders[] =
      "Content-Type, Authorization, X-BotFlow-Token, X-BotFlow-Filename, X-BotFlow-Mime, "
      "X-BotFlow-Proj-Id, X-Sensitive-Frame, X-BF-Frame-Flags";

  if ((NULL == pcOrigin) || ('\0' == pcOrigin[0]) || (NULL == pastHdrs) ||
      (u32Cap < BF_RPC_CORS_HDR_CAP) || (DM_FALSE == bf__rpc_http_origin_is_allowed(pcOrigin)))
  {
    return 0u;
  }
  pastHdrs[0].pcName = "Access-Control-Allow-Origin";
  pastHdrs[0].pcValue = pcOrigin;
  pastHdrs[1].pcName = "Access-Control-Allow-Methods";
  pastHdrs[1].pcValue = s_acMethods;
  pastHdrs[2].pcName = "Access-Control-Allow-Headers";
  pastHdrs[2].pcValue = s_acHeaders;
  pastHdrs[3].pcName = "Vary";
  pastHdrs[3].pcValue = "Origin";
  return BF_RPC_CORS_HDR_CAP;
}

int bf__rpc_http_reply_cors(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcOrigin,
                            dm_in int iStatus, dm_in const char *pcBaseCt, dm_in const void *pvBody,
                            dm_in uint32 u32Len)
{
  dm_http_hdr_kv_st astHdrs[BF_RPC_CORS_HDR_CAP];
  dm_http_resp_st stResp;
  uint32 u32Cnt = bf__rpc_http_append_cors_hdrs(pcOrigin, astHdrs, BF_RPC_CORS_HDR_CAP);

  memset(&stResp, 0, sizeof(stResp));
  stResp.iStatus = iStatus;
  stResp.pcContentType =
      ((NULL != pcBaseCt) && ('\0' != pcBaseCt[0])) ? pcBaseCt : "application/json";
  stResp.pastExtraHdrs = (u32Cnt > 0u) ? astHdrs : NULL;
  stResp.u32ExtraHdrCount = u32Cnt;
  stResp.pvBody = pvBody;
  stResp.u32BodyLen = u32Len;
  stResp.bForceClose = DM_FALSE;
  return dm_http_reply_ex(u64ConnID, &stResp);
}
