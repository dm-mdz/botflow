/**
 ******************************************************************************
 * @file    bf_cli_handoff_inc.h
 * @brief   botflow-cli chat handoff status / trigger 子命令解析辅助（BF-533）。
 ******************************************************************************
 */
#ifndef BF_CLI_HANDOFF_INC_H
#define BF_CLI_HANDOFF_INC_H

static const bf_cli_cmd_spec_st g_astCliHandoffCmds[] = {
    {"chat", "handoff", "status", BF_RPC_CHAT_HANDOFF_STATUS, "chat.handoff.status",
     "chat handoff status", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE},
    {"chat", "handoff", "trigger", BF_RPC_CHAT_HANDOFF_TRIGGER, "chat.handoff.trigger",
     "chat handoff trigger", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE}};

static inline const bf_cli_cmd_spec_st *
bf_cli_match_handoff_cmd(dm_in int argc, dm_in char *const *argv, dm_io int *piIdx)
{
  int iPos = *piIdx;
  size_t uI = 0u;

  if ((iPos + 2) >= argc)
  {
    return NULL;
  }
  for (uI = 0u; uI < (sizeof(g_astCliHandoffCmds) / sizeof(g_astCliHandoffCmds[0])); uI++)
  {
    const bf_cli_cmd_spec_st *pstC = &g_astCliHandoffCmds[uI];
    if ((0 == strcmp(argv[iPos], pstC->pcGrp)) && (0 == strcmp(argv[iPos + 1], pstC->pcSub1)) &&
        (0 == strcmp(argv[iPos + 2], pstC->pcSub2)))
    {
      *piIdx = iPos + 3;
      return pstC;
    }
  }
  return NULL;
}

static inline bool_t bf_cli_handle_handoff_opt(dm_in const char *pcA, dm_io int *piIdx,
                                               dm_in int iCmdArgc,
                                               dm_in const char *const *apcCmdArgv,
                                               dm_io bf_cli_jb_st *pstJ, dm_io bool_t *pbDeferSet)
{
  if (0 == strcmp(pcA, "--now"))
  {
    bf_cli_jb_kv_bool(pstJ, "defer_after_turn", DM_FALSE);
    *pbDeferSet = DM_TRUE;
    return DM_TRUE;
  }
  if ((*piIdx + 1) >= iCmdArgc)
  {
    return DM_FALSE;
  }
  if (0 == strcmp(pcA, "--summary"))
  {
    bf_cli_jb_kv_str(pstJ, "summary", apcCmdArgv[++(*piIdx)]);
    return DM_TRUE;
  }
  if (0 == strcmp(pcA, "--handoff-file"))
  {
    bf_cli_jb_kv_str(pstJ, "handoff_file", apcCmdArgv[++(*piIdx)]);
    return DM_TRUE;
  }
  if (0 == strcmp(pcA, "--state-file"))
  {
    bf_cli_jb_kv_str(pstJ, "state_file", apcCmdArgv[++(*piIdx)]);
    return DM_TRUE;
  }
  if (0 == strcmp(pcA, "--blocker-fp"))
  {
    bf_cli_jb_kv_str(pstJ, "blocker_fp", apcCmdArgv[++(*piIdx)]);
    return DM_TRUE;
  }
  if (0 == strcmp(pcA, "--must-read"))
  {
    bf_cli_append_str_csv(pstJ, "must_read", apcCmdArgv[++(*piIdx)]);
    return DM_TRUE;
  }
  return DM_FALSE;
}

static inline void bf_cli_handoff_finalize(dm_in const bf_cli_rpc_req_st *pstReq,
                                           dm_io bf_cli_jb_st *pstJ, dm_in bool_t bDeferSet)
{
  if ((BF_RPC_CHAT_HANDOFF_TRIGGER == pstReq->u32LinkID) && (DM_FALSE == bDeferSet))
  {
    bf_cli_jb_kv_bool(pstJ, "defer_after_turn", DM_TRUE);
  }
}

#endif /* BF_CLI_HANDOFF_INC_H */
