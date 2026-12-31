/**
 ******************************************************************************
 * @file    bf_cli_browser_inc.h
 * @brief   BF-755: botflow-cli browser subcommand flags (--method/--params/
 *          --peer-id/--tab-id/--timeout-ms/act/takeover-resolve) and raw
 *          top-level JSON --spec-file support for 5650/5656.
 ******************************************************************************
 */
#ifndef BF_CLI_BROWSER_INC_H
#define BF_CLI_BROWSER_INC_H

#include "bf_cli_core.h"

#include <dm/json.h>

static inline bool_t bf_cli_browser_is_raw_spec_cmd(dm_in uint32 u32LinkID)
{
  return ((BF_RPC_TOOL_BROWSER_CDP == u32LinkID) || (BF_RPC_TOOL_BROWSER_ACT == u32LinkID))
             ? DM_TRUE
             : DM_FALSE;
}

static inline bool_t bf_cli_browser_is_ws(dm_in char cCh)
{
  return ((' ' == cCh) || ('\t' == cCh) || ('\r' == cCh) || ('\n' == cCh)) ? DM_TRUE : DM_FALSE;
}

static inline bool_t bf_cli_browser_validate_json_obj(dm_in const char *pcJson, dm_in size_t uLen,
                                                      dm_out size_t *puObjStart,
                                                      dm_out size_t *puObjEnd)
{
  size_t uS = 0u;
  size_t uE = uLen;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;

  if ((NULL == pcJson) || (0u == uLen))
    return DM_FALSE;
  while ((uS < uE) && (DM_TRUE == bf_cli_browser_is_ws(pcJson[uS])))
    uS++;
  while ((uE > uS) && (DM_TRUE == bf_cli_browser_is_ws(pcJson[uE - 1u])))
    uE--;
  if (((uE - uS) < 2u) || ('{' != pcJson[uS]) || ('}' != pcJson[uE - 1u]))
    return DM_FALSE;
  pstDoc = dm_json_read(pcJson + uS, uE - uS, BF_CLI_FILE_IMPORT_MAX, &iErr);
  if (NULL == pstDoc)
    return DM_FALSE;
  dm_json_doc_free(pstDoc);
  *puObjStart = uS;
  *puObjEnd = uE;
  return DM_TRUE;
}

static inline int bf_cli_browser_append_spec_file(dm_in const char *pcFlag, dm_in const char *pcVal,
                                                  dm_in const bf_cli_rpc_req_st *pstReq,
                                                  dm_io bf_cli_jb_st *pstJ, dm_out char *pcErrMsg,
                                                  dm_in size_t uErrCap)
{
  bf_cli_dynbuf_st stFileBuf;
  int iReadRc =
      bf_cli_read_file_dyn(pcVal, &stFileBuf, BF_CLI_FILE_IMPORT_MAX, pstReq->bIsSensitive);

  if (DM_OK != iReadRc)
  {
    bf_cli_str_copy(pcErrMsg, uErrCap,
                    (DM__OVERFLOW == iReadRc)
                        ? "input file exceeds 16MiB limit; refusing to truncate"
                        : "failed to read input file");
    return iReadRc;
  }
  if ((0 == strcmp(pcFlag, "--spec-file")) &&
      (DM_TRUE == bf_cli_browser_is_raw_spec_cmd(pstReq->u32LinkID)))
  {
    size_t uObjStart = 0u;
    size_t uObjEnd = 0u;
    size_t uInS = 0u;
    size_t uInE = 0u;
    const char *pcBuf = (NULL != stFileBuf.pcBuf) ? stFileBuf.pcBuf : "";
    if (DM_FALSE == bf_cli_browser_validate_json_obj(pcBuf, stFileBuf.uLen, &uObjStart, &uObjEnd))
    {
      bf_cli_dynbuf_fini(&stFileBuf, DM_TRUE);
      bf_cli_str_copy(pcErrMsg, uErrCap, "--spec-file must contain a valid JSON object");
      return DM__INVALID;
    }
    uInS = uObjStart + 1u;
    uInE = uObjEnd - 1u;
    while ((uInS < uInE) && (DM_TRUE == bf_cli_browser_is_ws(pcBuf[uInS])))
      uInS++;
    while ((uInE > uInS) && (DM_TRUE == bf_cli_browser_is_ws(pcBuf[uInE - 1u])))
      uInE--;
    if (uInE > uInS)
    {
      bf_cli_jb_comma(pstJ);
      bf_cli_jb_put_n(pstJ, pcBuf + uInS, uInE - uInS);
    }
    bf_cli_dynbuf_fini(&stFileBuf, DM_TRUE);
    return DM_OK;
  }
  bf_cli_jb_kv_str(pstJ, (0 == strcmp(pcFlag, "--spec-file")) ? "spec_json" : "payload_json",
                   (NULL != stFileBuf.pcBuf) ? stFileBuf.pcBuf : "");
  bf_cli_dynbuf_fini(&stFileBuf, DM_TRUE);
  return DM_OK;
}

static inline int bf_cli_browser_try_opt(dm_in const char *pcA, dm_in const char *pcVal,
                                         dm_io bf_cli_global_opt_st *pstOpt,
                                         dm_io bf_cli_jb_st *pstJ, dm_out char *pcErrMsg,
                                         dm_in size_t uErrCap, dm_out bool_t *pbHandled)
{
  *pbHandled = DM_FALSE;
  if (0 == strcmp(pcA, "--params"))
  {
    size_t uS = 0u;
    size_t uE = 0u;
    *pbHandled = DM_TRUE;
    if (DM_FALSE == bf_cli_browser_validate_json_obj(pcVal, strlen(pcVal), &uS, &uE))
    {
      bf_cli_str_copy(pcErrMsg, uErrCap, "--params must be a valid JSON object");
      return DM__INVALID;
    }
    bf_cli_jb_comma(pstJ);
    bf_cli_jb_jstr(pstJ, "params");
    bf_cli_jb_put_n(pstJ, ":", 1u);
    bf_cli_jb_put_n(pstJ, pcVal + uS, uE - uS);
    return DM_OK;
  }
  if (0 == strcmp(pcA, "--timeout-ms"))
  {
    int64 i64T = 0;
    *pbHandled = DM_TRUE;
    if (!bf_cli_parse_i64(pcVal, &i64T) || (i64T < 1) || (i64T > 600000))
    {
      bf_cli_str_copy(pcErrMsg, uErrCap, "invalid --timeout-ms");
      return DM__INVALID;
    }
    bf_cli_jb_kv_i64(pstJ, "timeout_ms", i64T);
    if (NULL != pstOpt)
      pstOpt->u32TimeoutMs = (uint32)i64T;
    return DM_OK;
  }
  if ((0 == strcmp(pcA, "--method")) || (0 == strcmp(pcA, "--peer-id")) ||
      (0 == strcmp(pcA, "--tab-id")) || (0 == strcmp(pcA, "--ref")) ||
      (0 == strcmp(pcA, "--selector")) || (0 == strcmp(pcA, "--value")) ||
      (0 == strcmp(pcA, "--expression")) || (0 == strcmp(pcA, "--op")) ||
      (0 == strcmp(pcA, "--todo-id")))
  {
    const char *pcJKey = pcA + 2;
    *pbHandled = DM_TRUE;
    if (0 == strcmp(pcA, "--peer-id"))
      pcJKey = "peer_id";
    else if (0 == strcmp(pcA, "--tab-id"))
      pcJKey = "tab_id";
    else if (0 == strcmp(pcA, "--todo-id"))
      pcJKey = "todo_id";
    bf_cli_jb_kv_str(pstJ, pcJKey, pcVal);
    return DM_OK;
  }
  return DM_OK;
}

#endif /* BF_CLI_BROWSER_INC_H */
