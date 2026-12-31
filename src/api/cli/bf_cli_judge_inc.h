/**
 ******************************************************************************
 * @file    bf_cli_judge_inc.h
 * @brief   botflow-cli agent semantic-judge 子命令解析辅助（BF-868）。
 ******************************************************************************
 */
#ifndef BF_CLI_JUDGE_INC_H
#define BF_CLI_JUDGE_INC_H

#define BF_CLI_JUDGE_RUBRIC_FILE_MAX 16384u
#define BF_CLI_JUDGE_EVIDENCE_FILE_MAX 98304u

static const bf_cli_cmd_spec_st g_astCliJudgeCmds[] = {
    {"agent", "semantic-judge", NULL, BF_RPC_AGENT_SEMANTIC_JUDGE, "agent.semantic.judge",
     "agent semantic-judge", NULL, DM_FALSE, DM_FALSE, NULL, NULL, DM_FALSE}};

static inline const bf_cli_cmd_spec_st *
bf_cli_match_judge_cmd(dm_in int argc, dm_in char *const *argv, dm_io int *piIdx)
{
  int iPos = *piIdx;
  if ((iPos + 1) >= argc)
  {
    return NULL;
  }
  if ((0 == strcmp(argv[iPos], g_astCliJudgeCmds[0].pcGrp)) &&
      (0 == strcmp(argv[iPos + 1], g_astCliJudgeCmds[0].pcSub1)))
  {
    *piIdx = iPos + 2;
    return &g_astCliJudgeCmds[0];
  }
  return NULL;
}

static inline int bf_cli_judge_read_file(dm_in const char *pcPath, dm_in size_t uMaxBytes,
                                         dm_out bf_cli_dynbuf_st *pstOut)
{
  FILE *pf = NULL;
  int iRc = DM_OK;

  memset(pstOut, 0, sizeof(*pstOut));
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM__INVALID;
  }
  pf = fopen(pcPath, "rb");
  if (NULL == pf)
  {
    return DM__NOT_FOUND;
  }
  iRc = bf_cli_read_stdin_dyn(pf, pstOut, uMaxBytes, DM_FALSE, DM_FALSE);
  (void)fclose(pf);
  return iRc;
}

static inline int bf_cli_handle_judge_opt(dm_in uint32 u32LinkID, dm_in const char *pcA,
                                          dm_io int *piIdx, dm_in int iCmdArgc,
                                          dm_in const char *const *apcCmdArgv, dm_in FILE *pfIn,
                                          dm_io bf_cli_jb_st *pstJ, dm_out bool_t *pbHandled,
                                          dm_out char *pcErrMsg, dm_in size_t uErrCap)
{
  *pbHandled = DM_FALSE;
  if (BF_RPC_AGENT_SEMANTIC_JUDGE != u32LinkID)
  {
    return DM_OK;
  }
  if (0 == strcmp(pcA, "--evidence-stdin"))
  {
    bf_cli_dynbuf_st stBody;
    int iRc =
        bf_cli_read_stdin_dyn(pfIn, &stBody, BF_CLI_JUDGE_EVIDENCE_FILE_MAX, DM_FALSE, DM_FALSE);
    *pbHandled = DM_TRUE;
    if (DM_OK != iRc)
    {
      bf_cli_str_copy(pcErrMsg, uErrCap,
                      (DM__OVERFLOW == iRc) ? "evidence stdin exceeds 96KiB limit"
                                            : "empty evidence from stdin");
      return iRc;
    }
    bf_cli_jb_kv_str(pstJ, "evidence", (NULL != stBody.pcBuf) ? stBody.pcBuf : "");
    bf_cli_dynbuf_fini(&stBody, DM_TRUE);
    return DM_OK;
  }
  if ((*piIdx + 1) >= iCmdArgc)
  {
    return DM_OK;
  }
  if (0 == strcmp(pcA, "--rubric"))
  {
    bf_cli_jb_kv_str(pstJ, "rubric_prompt", apcCmdArgv[++(*piIdx)]);
    *pbHandled = DM_TRUE;
    return DM_OK;
  }
  if (0 == strcmp(pcA, "--evidence"))
  {
    bf_cli_jb_kv_str(pstJ, "evidence", apcCmdArgv[++(*piIdx)]);
    *pbHandled = DM_TRUE;
    return DM_OK;
  }
  if (0 == strcmp(pcA, "--caller"))
  {
    bf_cli_jb_kv_str(pstJ, "caller", apcCmdArgv[++(*piIdx)]);
    *pbHandled = DM_TRUE;
    return DM_OK;
  }
  if (0 == strcmp(pcA, "--timeout-ms"))
  {
    int64 i64Tmo = 0;
    const char *pcVal = apcCmdArgv[++(*piIdx)];
    *pbHandled = DM_TRUE;
    if (!bf_cli_parse_i64(pcVal, &i64Tmo) || (i64Tmo <= 0))
    {
      bf_cli_str_copy(pcErrMsg, uErrCap, "invalid --timeout-ms");
      return DM__INVALID;
    }
    bf_cli_jb_kv_i64(pstJ, "timeout_ms", i64Tmo);
    return DM_OK;
  }
  if ((0 == strcmp(pcA, "--rubric-file")) || (0 == strcmp(pcA, "--evidence-file")))
  {
    bool_t bRubric = (0 == strcmp(pcA, "--rubric-file")) ? DM_TRUE : DM_FALSE;
    const char *pcPath = apcCmdArgv[++(*piIdx)];
    bf_cli_dynbuf_st stBody;
    int iRc = bf_cli_judge_read_file(pcPath,
                                     (DM_TRUE == bRubric) ? BF_CLI_JUDGE_RUBRIC_FILE_MAX
                                                          : BF_CLI_JUDGE_EVIDENCE_FILE_MAX,
                                     &stBody);
    *pbHandled = DM_TRUE;
    if (DM_OK != iRc)
    {
      bf_cli_str_copy(pcErrMsg, uErrCap,
                      (DM_TRUE == bRubric) ? "failed to read --rubric-file"
                                           : "failed to read --evidence-file");
      return iRc;
    }
    bf_cli_jb_kv_str(pstJ, (DM_TRUE == bRubric) ? "rubric_prompt" : "evidence",
                     (NULL != stBody.pcBuf) ? stBody.pcBuf : "");
    bf_cli_dynbuf_fini(&stBody, DM_TRUE);
    return DM_OK;
  }
  return DM_OK;
}

static inline void bf_cli_judge_finalize(dm_in const bf_cli_rpc_req_st *pstReq,
                                         dm_io bf_cli_jb_st *pstJ)
{
  if (BF_RPC_AGENT_SEMANTIC_JUDGE == pstReq->u32LinkID)
  {
    bf_cli_jb_kv_str(pstJ, "channel", "cli");
  }
}

#endif /* BF_CLI_JUDGE_INC_H */
