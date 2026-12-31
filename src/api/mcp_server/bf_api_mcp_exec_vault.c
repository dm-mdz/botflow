/**
 ******************************************************************************
 * @file    bf_api_mcp_exec_vault.c
 * @brief   BF-701 / BF-683 / BF-750 MCP 处理器：
 *          - botflow_tool_exec（4 道安全关 + 同项目强制隔离 + 6435 持久化审计落库）
 *          - botflow_sec_vault_run（全量 injections 授权 + 离环异步代执 + 授权卡热唤醒）
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.exec_vault"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <stdio.h>
#include <string.h>

static bool_t bf_mcp__ev_decode_hex64(dm_in const char *pcHex, dm_out uint8 au8Out[64])
{
  uint32 u32I = 0u;

  if ((NULL == pcHex) || (128u != strlen(pcHex)))
    return DM_FALSE;
  for (u32I = 0u; u32I < 64u; u32I++)
  {
    int aiN[2] = {-1, -1};
    uint32 u32K = 0u;
    for (u32K = 0u; u32K < 2u; u32K++)
    {
      char c = pcHex[u32I * 2u + u32K];
      if ((c >= '0') && (c <= '9'))
        aiN[u32K] = (int)(c - '0');
      else if ((c >= 'a') && (c <= 'f'))
        aiN[u32K] = 10 + (int)(c - 'a');
      else if ((c >= 'A') && (c <= 'F'))
        aiN[u32K] = 10 + (int)(c - 'A');
      else
        return DM_FALSE;
    }
    au8Out[u32I] = (uint8)((aiN[0] << 4) | aiN[1]);
  }
  return DM_TRUE;
}

static void bf_mcp__audit_tool_exec_denied(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                           dm_in const char *pcTarget, dm_in const char *pcOp,
                                           dm_in const char *pcReason)
{
  bf_exec_audit_item_st stAud;
  memset(&stAud, 0, sizeof(stAud));
  stAud.i64BotID = pstCtx->i64BotID;
  stAud.i64ProjID = pstCtx->i64ProjID;
  bf_str_copy(stAud.acTargetDeviceID, sizeof(stAud.acTargetDeviceID), pcTarget);
  bf_str_copy(stAud.acOp, sizeof(stAud.acOp), pcOp);
  bf_str_copy(stAud.acCmdSummary, sizeof(stAud.acCmdSummary), pcReason);
  bf_str_copy(stAud.acStatus, sizeof(stAud.acStatus), "denied");
  stAud.i32ErrorCode = BF_MCP_E_FORBIDDEN;
  (void)bf_cluster_exec_audit_record(&stAud);
}

/* ======================== 1. BF-701 botflow_tool_exec ======================== */

void bf_mcp__tool_exec_remote(dm_in const bf_mcp_call_ctx_st *pstCtx,
                              dm_in const dm_json_val_t *pstRoot)
{
  bf_tool_exec_req_st stReq;
  bf_tool_exec_resp_st stResp;
  const char *pcTarget = dm_json_str(pstRoot, "/params/arguments/target_device_id", NULL);
  const char *pcOp = dm_json_str(pstRoot, "/params/arguments/op", NULL);
  const char *pcSigHex = dm_json_str(pstRoot, "/params/arguments/sig_hex", NULL);
  int64 i64ReqBot = dm_json_int(pstRoot, "/params/arguments/bot_id", -1);
  int64 i64ReqProj = dm_json_int(pstRoot, "/params/arguments/proj_id", -1);
  bool_t bIsDirector = bf_mcp_tier_at_least(pstCtx, BF_MCP_TIER_DIRECTOR);
  char acResp[256];
  int iRc = DM_OK;

  if ((NULL == pcTarget) || ('\0' == pcTarget[0]) || (NULL == pcOp) || ('\0' == pcOp[0]))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing target_device_id or op");
    return;
  }
  /* 严格项目边界：即使总监也不允许跨项目改写 proj_id */
  if ((i64ReqProj >= 0) && (i64ReqProj != pstCtx->i64ProjID))
  {
    bf_mcp__audit_tool_exec_denied(pstCtx, pcTarget, pcOp, "cross_project_rejected");
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "cross-project proj_id forbidden in botflow_tool_exec");
    return;
  }
  if ((DM_TRUE != bIsDirector) && (i64ReqBot >= 0) && (i64ReqBot != pstCtx->i64BotID))
  {
    bf_mcp__audit_tool_exec_denied(pstCtx, pcTarget, pcOp, "spoofed_identity_rejected");
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "cannot spoof bot_id in botflow_tool_exec");
    return;
  }
  if ((DM_TRUE == bIsDirector) && (0 == i64ReqBot))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "invalid bot_id");
    return;
  }

  memset(&stReq, 0, sizeof(stReq));
  memset(&stResp, 0, sizeof(stResp));
  stReq.i64BotID = ((DM_TRUE == bIsDirector) && (i64ReqBot > 0)) ? i64ReqBot : pstCtx->i64BotID;
  stReq.i64ProjID = pstCtx->i64ProjID;
  stReq.u64ClusterEpoch = dm_json_u64(pstRoot, "/params/arguments/cluster_epoch", 1u);
  stReq.i64BindEpoch = dm_json_int(pstRoot, "/params/arguments/bind_epoch", 1);
  bf_str_copy(stReq.acProjUID, sizeof(stReq.acProjUID),
              dm_json_str(pstRoot, "/params/arguments/proj_uid", ""));
  bf_str_copy(stReq.acOriginDeviceID, sizeof(stReq.acOriginDeviceID),
              dm_json_str(pstRoot, "/params/arguments/origin_device_id", ""));
  bf_str_copy(stReq.acTargetDeviceID, sizeof(stReq.acTargetDeviceID), pcTarget);
  bf_str_copy(stReq.acOp, sizeof(stReq.acOp), pcOp);
  bf_str_copy(stReq.acTargetPath, sizeof(stReq.acTargetPath),
              dm_json_str(pstRoot, "/params/arguments/target_path", ""));
  bf_str_copy(stReq.acPayloadSha256, sizeof(stReq.acPayloadSha256),
              dm_json_str(pstRoot, "/params/arguments/payload_sha256", ""));
  bf_str_copy(stReq.acNonce, sizeof(stReq.acNonce),
              dm_json_str(pstRoot, "/params/arguments/nonce", ""));
  if ((NULL != pcSigHex) && ('\0' != pcSigHex[0]))
    stReq.bHasSig = bf_mcp__ev_decode_hex64(pcSigHex, stReq.au8Sig);

  iRc = bf_cluster_dev_tool_exec(&stReq, &stResp);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    return;
  }
  (void)snprintf(acResp, sizeof(acResp),
                 "{\"ok\":true,\"allowed\":%s,\"pending_approval\":%s,\"todo_id\":\"%s\"}",
                 (DM_TRUE == stResp.bAllowed) ? "true" : "false",
                 (DM_TRUE == stResp.bPendingApproval) ? "true" : "false", stResp.acTodoID);
  bf_mcp__reply_tool_ok(pstCtx->u64ConnID, pstCtx->acRpcIDRaw, acResp);
}

/* ======================== 2. BF-683/750 botflow_sec_vault_run ======================== */

typedef struct bf_mcp_vault_run_wait
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  bool_t bAcceptSse;
  bool_t bSseUpgraded;
  char acBotName[128];
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  char acRefID[65];
  char acExe[512];
  char acExeBase[128];
  char acCwd[512];
  uint32 u32TimeoutMs;
  bf_vault_run_inject_st astInj[BF_VAULT_RUN_INJECT_MAX];
  uint32 u32InjCnt;
  char aacAuthRefs[BF_VAULT_RUN_INJECT_MAX][65];
  uint32 u32AuthRefCnt;
  uint32 u32NextAuthIdx;
  char *apcArgs[BF_VAULT_RUN_ARGS_MAX];
  uint32 u32ArgCnt;
} bf_mcp_vault_run_wait_st;

static void bf_mcp__vault_run_wait_free(dm_io bf_mcp_vault_run_wait_st *pstW)
{
  uint32 u32I = 0u;
  if (NULL == pstW)
    return;
  for (u32I = 0u; u32I < pstW->u32ArgCnt; u32I++)
    dm_free_tag(pstW->apcArgs[u32I]);
  dm_free_tag(pstW);
}

static void bf_mcp__on_vault_run_exec_done(dm_in int iRc, dm_io bf_vault_run_res_st *pstRes,
                                           dm_io void *pvUser)
{
  bf_mcp_vault_run_wait_st *pstW = (bf_mcp_vault_run_wait_st *)pvUser;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[160];
  int iB = DM_OK;

  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) && (DM_TIMEOUT != iRc))
  {
    bf_mcp__reply_rpc_err(pstW->u64ConnID, bf_mcp__http_status_for_err(iRc), pstW->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__vault_run_wait_free(pstW);
    return;
  }
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"ok\":%s,\"exit_code\":%d,\"timed_out\":%s,\"redacted_hits\":%u,\"output\":",
                 (DM_OK == iRc) ? "true" : "false", (NULL != pstRes) ? pstRes->iExitCode : -1,
                 ((NULL != pstRes) && (DM_TRUE == pstRes->bTimedOut)) ? "true" : "false",
                 (unsigned)((NULL != pstRes) ? pstRes->u32RedactedHits : 0u));
  iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_json_str(
        &pcBuf, &uLen, &uCap,
        ((NULL != pstRes) && (NULL != pstRes->pcOutput)) ? pstRes->pcOutput : "");
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  if ((DM_OK == iB) && (NULL != pcBuf))
    bf_mcp__reply_tool_ok(pstW->u64ConnID, pstW->acRpcIDRaw, pcBuf);
  else
    bf_mcp__reply_rpc_err(pstW->u64ConnID, 500, pstW->acRpcIDRaw, DM_ALLOC, "out of memory");
  dm_free_tag(pcBuf);
  bf_mcp__vault_run_wait_free(pstW);
}

static void bf_mcp__vault_run_advance(dm_io bf_mcp_vault_run_wait_st *pstW);

static void bf_mcp__on_vault_run_card_resumed(dm_in int iRc,
                                              dm_in bf_vault_card_decision_et eDecision,
                                              dm_in const char *pcGrantIDOpt, dm_io void *pvUser)
{
  bf_mcp_vault_run_wait_st *pstW = (bf_mcp_vault_run_wait_st *)pvUser;
  (void)pcGrantIDOpt;
  if (NULL == pstW)
    return;
  if ((DM_OK == iRc) && (BF_VAULT_DEC_DENY != eDecision))
  {
    pstW->u32NextAuthIdx++;
    bf_mcp__vault_run_advance(pstW);
    return;
  }
  if (DM_CANCELLED != iRc)
    bf_mcp__reply_rpc_err(pstW->u64ConnID, (DM_TIMEOUT == iRc) ? 408 : 403, pstW->acRpcIDRaw,
                          (DM_TIMEOUT == iRc) ? DM_TIMEOUT : BF_MCP_E_FORBIDDEN,
                          (DM_TIMEOUT == iRc) ? "vault grant approval timed out"
                                              : "vault grant denied by human");
  bf_mcp__vault_run_wait_free(pstW);
}

static bool_t bf_mcp__vault_run_grant_check(dm_in const char *pcRef, dm_in int64 i64BotID,
                                            dm_in const char *pcExe, dm_in const char *pcExeBase)
{
  int64 i64Now = bf_now_utc_ms();

  if ((NULL != pcExe) && ('\0' != pcExe[0]) &&
      (DM_TRUE == gate_vault_grant_check_consume(pcRef, i64BotID, NULL, NULL, "vault_run", pcExe,
                                                 i64Now, NULL, 0u)))
    return DM_TRUE;
  if ((NULL != pcExeBase) && ('\0' != pcExeBase[0]) &&
      ((NULL == pcExe) || (0 != strcmp(pcExe, pcExeBase))) &&
      (DM_TRUE == gate_vault_grant_check_consume(pcRef, i64BotID, NULL, NULL, "vault_run",
                                                 pcExeBase, i64Now, NULL, 0u)))
    return DM_TRUE;
  return DM_FALSE;
}

static void bf_mcp__vault_run_advance(dm_io bf_mcp_vault_run_wait_st *pstW)
{
  bf_vault_run_req_st stReq;
  int iRc = DM_OK;

  while (pstW->u32NextAuthIdx < pstW->u32AuthRefCnt)
  {
    const char *pcRef = pstW->aacAuthRefs[pstW->u32NextAuthIdx];
    bf_vault_card_req_st stCard;
    if (DM_TRUE ==
        bf_mcp__vault_run_grant_check(pcRef, pstW->i64BotID, pstW->acExe, pstW->acExeBase))
    {
      pstW->u32NextAuthIdx++;
      continue;
    }
    memset(&stCard, 0, sizeof(stCard));
    stCard.i64ProjID = pstW->i64ProjID;
    stCard.i64ConvID = pstW->i64ConvID;
    stCard.i64BotID = pstW->i64BotID;
    stCard.pcBotName = pstW->acBotName;
    stCard.pcRefID = pcRef;
    stCard.pcUsageKind = "vault_run";
    stCard.pcScopePattern = ('\0' != pstW->acExe[0]) ? pstW->acExe : pstW->acExeBase;
    stCard.u64McpConnID = (uint64)pstW->u64ConnID;
    iRc = gate_vault_card_request(&stCard, bf_mcp__on_vault_run_card_resumed, pstW, NULL, 0u);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstW->u64ConnID, bf_mcp__http_status_for_err(iRc), pstW->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      bf_mcp__vault_run_wait_free(pstW);
      return;
    }
    if (DM_FALSE == pstW->bSseUpgraded)
    {
      (void)bf_mcp__sse_wait_upgrade(pstW->u64ConnID, pstW->bAcceptSse);
      pstW->bSseUpgraded = DM_TRUE;
    }
    return;
  }

  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = pstW->i64ProjID;
  stReq.i64BotID = pstW->i64BotID;
  stReq.bSkipGrantCheck = DM_TRUE;
  stReq.pcRefID = pstW->acRefID;
  stReq.pastInjects = pstW->astInj;
  stReq.u32InjectCount = pstW->u32InjCnt;
  stReq.pcExe = pstW->acExe;
  stReq.ppcArgs = (const char *const *)pstW->apcArgs;
  stReq.u32ArgCount = pstW->u32ArgCnt;
  stReq.pcCwd = ('\0' != pstW->acCwd[0]) ? pstW->acCwd : NULL;
  stReq.u32TimeoutMs = pstW->u32TimeoutMs;

  iRc = gate_vault_run_exec_async(&stReq, bf_mcp__on_vault_run_exec_done, pstW);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstW->u64ConnID, bf_mcp__http_status_for_err(iRc), pstW->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    bf_mcp__vault_run_wait_free(pstW);
  }
}

static void bf_mcp__vault_run_add_auth_ref(dm_io bf_mcp_vault_run_wait_st *pstW,
                                           dm_in const char *pcRef)
{
  uint32 u32I = 0u;
  if ((NULL == pcRef) || ('\0' == pcRef[0]) || (pstW->u32AuthRefCnt >= BF_VAULT_RUN_INJECT_MAX))
    return;
  for (u32I = 0u; u32I < pstW->u32AuthRefCnt; u32I++)
  {
    if (0 == strcmp(pstW->aacAuthRefs[u32I], pcRef))
      return;
  }
  bf_str_copy(pstW->aacAuthRefs[pstW->u32AuthRefCnt],
              sizeof(pstW->aacAuthRefs[pstW->u32AuthRefCnt]), pcRef);
  pstW->u32AuthRefCnt++;
}

static int bf_mcp__parse_vault_run_wait(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                        dm_in const dm_json_val_t *pstRoot,
                                        dm_io bf_mcp_vault_run_wait_st *pstW)
{
  const char *pcRef = dm_json_str(pstRoot, "/params/arguments/ref_id", "");
  uint32 u32I = 0u;
  char acPtr[80];

  pstW->u64ConnID = pstCtx->u64ConnID;
  pstW->i64ProjID = pstCtx->i64ProjID;
  pstW->i64ConvID = dm_json_int(pstRoot, "/params/arguments/conv_id", 0);
  pstW->i64BotID = pstCtx->i64BotID;
  pstW->bAcceptSse = pstCtx->bAcceptSse;
  bf_mcp__fill_bot_name(pstCtx, pstW->acBotName, sizeof(pstW->acBotName));
  bf_str_copy(pstW->acRpcIDRaw, sizeof(pstW->acRpcIDRaw), pstCtx->acRpcIDRaw);
  bf_str_copy(pstW->acRefID, sizeof(pstW->acRefID), pcRef);
  bf_str_copy(pstW->acExe, sizeof(pstW->acExe), dm_json_str(pstRoot, "/params/arguments/exe", ""));
  gate_vault_run_exe_basename_lower(pstW->acExe, pstW->acExeBase, sizeof(pstW->acExeBase));
  bf_str_copy(pstW->acCwd, sizeof(pstW->acCwd), dm_json_str(pstRoot, "/params/arguments/cwd", ""));
  pstW->u32TimeoutMs = (uint32)dm_json_u64(pstRoot, "/params/arguments/timeout_ms", 30000u);

  for (u32I = 0u; u32I < BF_VAULT_RUN_INJECT_MAX; u32I++)
  {
    const char *pcEnv = NULL;
    const char *pcMode = NULL;
    const char *pcInjRef = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/injections/%u/env", (unsigned)u32I);
    pcEnv = dm_json_str(pstRoot, acPtr, NULL);
    if ((NULL == pcEnv) || ('\0' == pcEnv[0]))
      break;
    bf_str_copy(pstW->astInj[pstW->u32InjCnt].acEnvName,
                sizeof(pstW->astInj[pstW->u32InjCnt].acEnvName), pcEnv);
    (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/injections/%u/ref_id", (unsigned)u32I);
    pcInjRef = dm_json_str(pstRoot, acPtr, pcRef);
    bf_str_copy(pstW->astInj[pstW->u32InjCnt].acRefID,
                sizeof(pstW->astInj[pstW->u32InjCnt].acRefID), pcInjRef);
    (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/injections/%u/mode", (unsigned)u32I);
    pcMode = dm_json_str(pstRoot, acPtr, "env");
    pstW->astInj[pstW->u32InjCnt].bAsFile =
        ((0 == strcmp(pcMode, "file")) || (0 == strncmp(pcMode, "@file", 5u))) ? DM_TRUE : DM_FALSE;
    if ('\0' == pstW->acRefID[0])
      bf_str_copy(pstW->acRefID, sizeof(pstW->acRefID), pstW->astInj[pstW->u32InjCnt].acRefID);
    bf_mcp__vault_run_add_auth_ref(pstW, pstW->astInj[pstW->u32InjCnt].acRefID);
    pstW->u32InjCnt++;
  }
  if (0u == pstW->u32AuthRefCnt)
    bf_mcp__vault_run_add_auth_ref(pstW, pstW->acRefID);

  for (u32I = 0u; u32I < BF_VAULT_RUN_ARGS_MAX; u32I++)
  {
    const char *pcArg = NULL;
    size_t uALen = 0u;
    (void)snprintf(acPtr, sizeof(acPtr), "/params/arguments/args/%u", (unsigned)u32I);
    pcArg = dm_json_str(pstRoot, acPtr, NULL);
    if (NULL == pcArg)
      break;
    uALen = strlen(pcArg);
    pstW->apcArgs[pstW->u32ArgCnt] = (char *)dm_malloc_tag(uALen + 1u, BF_MEM_TAG_HTTP);
    if (NULL == pstW->apcArgs[pstW->u32ArgCnt])
      return DM_ALLOC;
    memcpy(pstW->apcArgs[pstW->u32ArgCnt], pcArg, uALen + 1u);
    pstW->u32ArgCnt++;
  }
  return DM_OK;
}

void bf_mcp__tool_sec_vault_run(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_vault_run_wait_st *pstW = NULL;

  if ('\0' == dm_json_str(pstRoot, "/params/arguments/exe", "")[0])
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing exe");
    return;
  }
  pstW = (bf_mcp_vault_run_wait_st *)dm_calloc_tag(1u, sizeof(*pstW), BF_MEM_TAG_HTTP);
  if ((NULL == pstW) || (DM_OK != bf_mcp__parse_vault_run_wait(pstCtx, pstRoot, pstW)))
  {
    bf_mcp__vault_run_wait_free(pstW);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  if (DM_FALSE ==
      gate_vault_run_cmd_allowed(pstW->acExe, (const char *const *)pstW->apcArgs, pstW->u32ArgCnt))
  {
    bf_mcp__vault_run_wait_free(pstW);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 403, pstCtx->acRpcIDRaw, BF_SEC_E_FORBIDDEN_CMD,
                          "reflective or shell command forbidden in botflow_sec_vault_run");
    return;
  }
  if ((0u == pstW->u32AuthRefCnt) || ('\0' == pstW->acRefID[0]))
  {
    bf_mcp__vault_run_wait_free(pstW);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing ref_id");
    return;
  }
  bf_mcp__vault_run_advance(pstW);
}
