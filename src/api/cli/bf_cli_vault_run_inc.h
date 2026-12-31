/**
 ******************************************************************************
 * @file    bf_cli_vault_run_inc.h
 * @brief   botflow-cli BF-660/683/701 新增子命令解析辅助：
 *          - sec vault run（4623，支持 --ref / --inject ENV=@file[:0600]|@env / -- <exe>
 * [args...]）
 *          - sec vault grant-list / grant-set / grant-revoke（4620..4622）
 *          - dev tool exec-audit（6435）
 ******************************************************************************
 */
#ifndef BF_CLI_VAULT_RUN_INC_H
#define BF_CLI_VAULT_RUN_INC_H

#define BF_CLI_VAULT_INJ_MAX 8u
#define BF_CLI_VAULT_ARGS_MAX 32u

typedef struct bf_cli_vault_run_state
{
  const char *apcInjEnv[BF_CLI_VAULT_INJ_MAX];
  const char *apcInjMode[BF_CLI_VAULT_INJ_MAX];
  uint32 u32InjCnt;
  const char *pcExe;
  const char *apcArgs[BF_CLI_VAULT_ARGS_MAX];
  uint32 u32ArgCnt;
  char acScratch[1024];
  size_t uScratchPos;
} bf_cli_vault_run_state_st;

static const bf_cli_cmd_spec_st g_astCliVaultExtCmds[] = {
    {"sec", "vault", "run", BF_RPC_SEC_VAULT_RUN, "sec.vault.run", "sec vault run", NULL, DM_FALSE,
     DM_FALSE, NULL, NULL, DM_FALSE},
    {"sec", "vault", "grant-list", BF_RPC_SEC_VAULT_GRANT_LIST, "sec.vault.grant.list",
     "sec vault grant-list", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"sec", "vault", "grant-set", BF_RPC_SEC_VAULT_GRANT_SET, "sec.vault.grant.set",
     "sec vault grant-set", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"sec", "vault", "grant-revoke", BF_RPC_SEC_VAULT_GRANT_REVOKE, "sec.vault.grant.revoke",
     "sec vault grant-revoke", "grant_id", DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"dev", "tool", "exec-audit", BF_RPC_DEV_TOOL_EXEC_AUDIT_LIST, "dev.tool.exec.audit.list",
     "dev tool exec-audit", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE}};

static inline const bf_cli_cmd_spec_st *
bf_cli_match_vault_ext_cmd(dm_in int argc, dm_in char *const *argv, dm_io int *piIdx)
{
  int iPos = *piIdx;
  size_t uI = 0u;

  if ((iPos + 2) >= argc)
  {
    return NULL;
  }
  for (uI = 0u; uI < (sizeof(g_astCliVaultExtCmds) / sizeof(g_astCliVaultExtCmds[0])); uI++)
  {
    const bf_cli_cmd_spec_st *pstC = &g_astCliVaultExtCmds[uI];
    if ((0 == strcmp(argv[iPos], pstC->pcGrp)) && (0 == strcmp(argv[iPos + 1], pstC->pcSub1)) &&
        (0 == strcmp(argv[iPos + 2], pstC->pcSub2)))
    {
      *piIdx = iPos + 3;
      return pstC;
    }
  }
  return NULL;
}

static inline int bf_cli_vault_parse_inject(dm_in const char *pcSpec,
                                            dm_io bf_cli_vault_run_state_st *pstSt)
{
  const char *pcEq = NULL;
  size_t uEnvLen = 0u;
  const char *pcMode = NULL;
  char *pcDst = NULL;

  if ((NULL == pcSpec) || (NULL == pstSt) || (pstSt->u32InjCnt >= BF_CLI_VAULT_INJ_MAX))
  {
    return DM__INVALID;
  }
  pcEq = strchr(pcSpec, '=');
  if ((NULL == pcEq) || (pcEq == pcSpec) || ('\0' == pcEq[1]))
  {
    return DM__INVALID;
  }
  uEnvLen = (size_t)(pcEq - pcSpec);
  if ((pstSt->uScratchPos + uEnvLen + 1u) > sizeof(pstSt->acScratch))
  {
    return DM__OVERFLOW;
  }
  pcDst = pstSt->acScratch + pstSt->uScratchPos;
  memcpy(pcDst, pcSpec, uEnvLen);
  pcDst[uEnvLen] = '\0';
  pstSt->uScratchPos += uEnvLen + 1u;

  pcMode = pcEq + 1;
  if ((0 == strncmp(pcMode, "@file", 5u)) || (0 == strcmp(pcMode, "file")))
  {
    pstSt->apcInjMode[pstSt->u32InjCnt] = "file";
  }
  else if ((0 == strcmp(pcMode, "@env")) || (0 == strcmp(pcMode, "env")))
  {
    pstSt->apcInjMode[pstSt->u32InjCnt] = "env";
  }
  else
  {
    return DM__INVALID;
  }
  pstSt->apcInjEnv[pstSt->u32InjCnt] = pcDst;
  pstSt->u32InjCnt++;
  return DM_OK;
}

static inline int bf_cli_handle_vault_ext_opt(dm_in uint32 u32LinkID, dm_in const char *pcA,
                                              dm_io int *piIdx, dm_in int iCmdArgc,
                                              dm_in const char *const *apcCmdArgv,
                                              dm_io bf_cli_jb_st *pstJ,
                                              dm_io bf_cli_vault_run_state_st *pstSt,
                                              dm_out bool_t *pbHandled)
{
  *pbHandled = DM_FALSE;
  if (0 == strcmp(pcA, "--"))
  {
    int iP = *piIdx + 1;
    if (iP >= iCmdArgc)
    {
      return DM__INVALID;
    }
    pstSt->pcExe = apcCmdArgv[iP++];
    while ((iP < iCmdArgc) && (pstSt->u32ArgCnt < BF_CLI_VAULT_ARGS_MAX))
    {
      pstSt->apcArgs[pstSt->u32ArgCnt++] = apcCmdArgv[iP++];
    }
    *piIdx = iCmdArgc;
    *pbHandled = DM_TRUE;
    return DM_OK;
  }
  if ((*piIdx + 1) >= iCmdArgc)
  {
    return DM_OK;
  }
  if (0 == strcmp(pcA, "--inject"))
  {
    *pbHandled = DM_TRUE;
    return bf_cli_vault_parse_inject(apcCmdArgv[++(*piIdx)], pstSt);
  }
  if ((0 == strcmp(pcA, "--ref")) && (BF_RPC_TOOL_BROWSER_ACT != u32LinkID) &&
      (BF_RPC_TOOL_BROWSER_CDP != u32LinkID))
  {
    bf_cli_jb_kv_str(pstJ, "ref_id", apcCmdArgv[++(*piIdx)]);
    *pbHandled = DM_TRUE;
    return DM_OK;
  }
  if ((0 == strcmp(pcA, "--cwd")) || (0 == strcmp(pcA, "--usage")) ||
      (0 == strcmp(pcA, "--grant-id")) || (0 == strcmp(pcA, "--secret-kind")) ||
      (0 == strcmp(pcA, "--caller-device")) || (0 == strcmp(pcA, "--target-device")) ||
      (0 == strcmp(pcA, "--scope-pattern")))
  {
    const char *pcKey = "cwd";
    if (0 == strcmp(pcA, "--usage"))
      pcKey = "usage_kind";
    else if (0 == strcmp(pcA, "--grant-id"))
      pcKey = "grant_id";
    else if (0 == strcmp(pcA, "--secret-kind"))
      pcKey = "secret_kind";
    else if (0 == strcmp(pcA, "--caller-device"))
      pcKey = "caller_device_id";
    else if (0 == strcmp(pcA, "--target-device"))
      pcKey = "target_device_id";
    else if (0 == strcmp(pcA, "--scope-pattern"))
      pcKey = "scope_pattern";
    bf_cli_jb_kv_str(pstJ, pcKey, apcCmdArgv[++(*piIdx)]);
    *pbHandled = DM_TRUE;
    return DM_OK;
  }
  if ((0 == strcmp(pcA, "--expires-ms")) || (0 == strcmp(pcA, "--before-audit-id")))
  {
    int64 i64N = 0;
    const char *pcKey = (0 == strcmp(pcA, "--expires-ms")) ? "expires_ms" : "before_audit_id";
    if (!bf_cli_parse_i64(apcCmdArgv[++(*piIdx)], &i64N))
    {
      return DM__INVALID;
    }
    bf_cli_jb_kv_i64(pstJ, pcKey, i64N);
    *pbHandled = DM_TRUE;
    return DM_OK;
  }
  return DM_OK;
}

static inline void bf_cli_vault_ext_finalize(dm_in const bf_cli_rpc_req_st *pstReq,
                                             dm_in const bf_cli_vault_run_state_st *pstSt,
                                             dm_io bf_cli_jb_st *pstJ)
{
  uint32 u32I = 0u;

  if ((BF_RPC_SEC_VAULT_RUN != pstReq->u32LinkID) || (NULL == pstSt))
  {
    return;
  }
  if (NULL != pstSt->pcExe)
  {
    bf_cli_jb_kv_str(pstJ, "exe", pstSt->pcExe);
  }
  if (pstSt->u32ArgCnt > 0u)
  {
    bf_cli_jb_comma(pstJ);
    bf_cli_jb_put(pstJ, "\"args\":[");
    for (u32I = 0u; u32I < pstSt->u32ArgCnt; u32I++)
    {
      if (u32I > 0u)
        bf_cli_jb_put_n(pstJ, ",", 1u);
      bf_cli_jb_jstr(pstJ, pstSt->apcArgs[u32I]);
    }
    bf_cli_jb_put_n(pstJ, "]", 1u);
  }
  if (pstSt->u32InjCnt > 0u)
  {
    bf_cli_jb_comma(pstJ);
    bf_cli_jb_put(pstJ, "\"injections\":[");
    for (u32I = 0u; u32I < pstSt->u32InjCnt; u32I++)
    {
      if (u32I > 0u)
        bf_cli_jb_put_n(pstJ, ",", 1u);
      bf_cli_jb_put(pstJ, "{\"env\":");
      bf_cli_jb_jstr(pstJ, pstSt->apcInjEnv[u32I]);
      bf_cli_jb_put(pstJ, ",\"mode\":");
      bf_cli_jb_jstr(pstJ, pstSt->apcInjMode[u32I]);
      bf_cli_jb_put_n(pstJ, "}", 1u);
    }
    bf_cli_jb_put_n(pstJ, "]", 1u);
  }
}

/* 构造 --devices dev_c:7,dev_d:3 -> items:[{target_device_id,enabled,scope_mask}] */
static inline int bf_cli_append_managed_csv(dm_io bf_cli_jb_st *pstJ, dm_in const char *pcCsv)
{
  const char *pcP = pcCsv;
  bool_t bFirst = DM_TRUE;
  bf_cli_jb_comma(pstJ);
  bf_cli_jb_put(pstJ, "\"items\":[");
  while ((NULL != pcP) && ('\0' != *pcP))
  {
    char acDev[64];
    char acMask[16];
    size_t uDLen = 0u;
    size_t uMLen = 0u;
    int64 i64Mask = 7;
    while (('\0' != *pcP) && (':' != *pcP) && (',' != *pcP) && (uDLen < (sizeof(acDev) - 1u)))
    {
      acDev[uDLen++] = *pcP++;
    }
    acDev[uDLen] = '\0';
    if (':' == *pcP)
    {
      pcP++;
      while (('\0' != *pcP) && (',' != *pcP) && (uMLen < (sizeof(acMask) - 1u)))
      {
        acMask[uMLen++] = *pcP++;
      }
      acMask[uMLen] = '\0';
      if (!bf_cli_parse_i64(acMask, &i64Mask))
      {
        return DM__INVALID;
      }
    }
    if (',' == *pcP)
    {
      pcP++;
    }
    if (0u == uDLen)
    {
      return DM__INVALID;
    }
    if (DM_FALSE == bFirst)
    {
      bf_cli_jb_put_n(pstJ, ",", 1u);
    }
    bFirst = DM_FALSE;
    bf_cli_jb_put(pstJ, "{\"target_device_id\":");
    bf_cli_jb_jstr(pstJ, acDev);
    bf_cli_jb_put(pstJ, ",\"enabled\":true,\"scope_mask\":");
    {
      char acN[32];
      int iN = snprintf(acN, sizeof(acN), "%lld", (long long)i64Mask);
      if (iN > 0)
      {
        bf_cli_jb_put_n(pstJ, acN, (size_t)iN);
      }
    }
    bf_cli_jb_put_n(pstJ, "}", 1u);
  }
  bf_cli_jb_put_n(pstJ, "]", 1u);
  return DM_OK;
}

#endif /* BF_CLI_VAULT_RUN_INC_H */
