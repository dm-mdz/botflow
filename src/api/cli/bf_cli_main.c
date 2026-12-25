/**
 ******************************************************************************
 * @file    bf_cli_main.c
 * @brief   BotFlow 全功能命令行客户端入口（覆盖 15 组运维命令与顶层 status 快捷入口、
 *          真实 dm_plug_full IPC/TCP 线缆通讯与 DM_FRAME_F_SENSITIVE(0x04) 透传、
 *          --json 独占 stdout、日志全进 stderr、敏感位置参数拦截与 0..9 语义退出码）。
 ******************************************************************************
 */

#include "bf_cli_cmds_inc.h"

#if defined(BF_CLI_USE_PLUG_FULL)
#include <plug_client.h>

static int bf__cli_parse_addr(dm_in const char *pcAddr, dm_out char *pcHostOut,
                              dm_in size_t uHostCap, dm_out uint16 *pu16PortOut)
{
  const char *pcColon = NULL;
  size_t uHLen = 0u;
  int64 i64Port = 0;

  if ((NULL == pcAddr) || ('\0' == pcAddr[0]))
  {
    return DM__INVALID;
  }
  pcColon = strrchr(pcAddr, ':');
  if (NULL == pcColon)
  {
    return DM__INVALID;
  }
  uHLen = (size_t)(pcColon - pcAddr);
  if ((0u == uHLen) || (uHLen >= uHostCap))
  {
    return DM__INVALID;
  }
  memcpy(pcHostOut, pcAddr, uHLen);
  pcHostOut[uHLen] = '\0';
  if (!bf_cli_parse_i64(pcColon + 1, &i64Port) || (i64Port < 1) || (i64Port > 65535))
  {
    return DM__INVALID;
  }
  *pu16PortOut = (uint16)i64Port;
  return DM_OK;
}

static bool_t bf__cli_read_first_line(dm_in const char *pcPath, dm_out char *pcOut,
                                      dm_in size_t uCap)
{
  FILE *pf = NULL;
  size_t uRead = 0u;
  size_t uEnd = 0u;

  if ((NULL == pcPath) || ('\0' == pcPath[0]) || (NULL == pcOut) || (uCap < 2u))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  pf = fopen(pcPath, "rb");
  if (NULL == pf)
  {
    return DM_FALSE;
  }
  uRead = fread(pcOut, 1u, uCap - 1u, pf);
  (void)fclose(pf);
  pcOut[uRead] = '\0';
  while ((uEnd < uRead) && ('\n' != pcOut[uEnd]) && ('\r' != pcOut[uEnd]))
  {
    uEnd++;
  }
  while ((uEnd > 0u) && ((' ' == pcOut[uEnd - 1u]) || ('\t' == pcOut[uEnd - 1u])))
  {
    uEnd--;
  }
  pcOut[uEnd] = '\0';
  return (uEnd > 0u) ? DM_TRUE : DM_FALSE;
}

static void bf__cli_parent_dir(dm_in const char *pcPath, dm_out char *pcDirOut, dm_in size_t uCap)
{
  const char *pcSlash = NULL;
  const char *pcBslash = NULL;
  const char *pcSep = NULL;
  size_t uLen = 0u;

  if ((NULL == pcDirOut) || (0u == uCap))
  {
    return;
  }
  pcDirOut[0] = '\0';
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return;
  }
  pcSlash = strrchr(pcPath, '/');
  pcBslash = strrchr(pcPath, '\\');
  pcSep = (pcSlash > pcBslash) ? pcSlash : pcBslash;
  if ((NULL == pcSep) || (pcSep <= pcPath))
  {
    return;
  }
  uLen = (size_t)(pcSep - pcPath);
  if (uLen >= uCap)
  {
    uLen = uCap - 1u;
  }
  memcpy(pcDirOut, pcPath, uLen);
  pcDirOut[uLen] = '\0';
}

static bool_t bf__cli_probe_dir_ipc(dm_in const char *pcDir, dm_out char *pcIpcOut,
                                    dm_in size_t uIpcCap, dm_out char *pcDirOut,
                                    dm_in size_t uDirCap)
{
  char acProbe[600];
  size_t uDirLen = 0u;
  int iN = 0;

  if ((NULL == pcDir) || ('\0' == pcDir[0]))
  {
    return DM_FALSE;
  }
  uDirLen = strlen(pcDir);
  while ((uDirLen > 1u) && (('/' == pcDir[uDirLen - 1u]) || ('\\' == pcDir[uDirLen - 1u])))
  {
    uDirLen--;
  }
  iN = snprintf(acProbe, sizeof(acProbe), "%.*s/.ipc_endpoint", (int)uDirLen, pcDir);
  if ((iN > 0) && ((size_t)iN < sizeof(acProbe)) &&
      (DM_TRUE == bf__cli_read_first_line(acProbe, pcIpcOut, uIpcCap)))
  {
    bf_cli_str_copy(pcDirOut, uDirCap, pcDir);
    return DM_TRUE;
  }
  iN = snprintf(acProbe, sizeof(acProbe), "%.*s/.ipc_token", (int)uDirLen, pcDir);
  if ((iN > 0) && ((size_t)iN < sizeof(acProbe)))
  {
    FILE *pf = fopen(acProbe, "rb");
    if (NULL != pf)
    {
      (void)fclose(pf);
      iN = snprintf(pcIpcOut, uIpcCap, "%.*s/botflow.sock", (int)uDirLen, pcDir);
      if ((iN > 0) && ((size_t)iN < uIpcCap))
      {
        bf_cli_str_copy(pcDirOut, uDirCap, pcDir);
        return DM_TRUE;
      }
    }
  }
  return DM_FALSE;
}

/* 纯 ISO C 0 OS 宏自动发现本机 IPC 端点（优先级：BOTFLOW_IPC_PATH > BOTFLOW_DATA_DIR >
 * 默认桌面目录） */
static bool_t bf__cli_auto_discover_ipc(dm_out char *pcIpcOut, dm_in size_t uIpcCap,
                                        dm_out char *pcDirOut, dm_in size_t uDirCap)
{
  const char *pcEnv = NULL;
  char acCand[600];

  pcIpcOut[0] = '\0';
  pcDirOut[0] = '\0';
  pcEnv = getenv("BOTFLOW_IPC_PATH");
  if ((NULL != pcEnv) && ('\0' != pcEnv[0]))
  {
    bf_cli_str_copy(pcIpcOut, uIpcCap, pcEnv);
    bf__cli_parent_dir(pcEnv, pcDirOut, uDirCap);
    return DM_TRUE;
  }
  pcEnv = getenv("BOTFLOW_DATA_DIR");
  if ((NULL != pcEnv) && ('\0' != pcEnv[0]) &&
      (DM_TRUE == bf__cli_probe_dir_ipc(pcEnv, pcIpcOut, uIpcCap, pcDirOut, uDirCap)))
  {
    return DM_TRUE;
  }
  pcEnv = getenv("HOME");
  if ((NULL != pcEnv) && ('\0' != pcEnv[0]))
  {
    if ((snprintf(acCand, sizeof(acCand), "%s/Library/Application Support/botflow-desktop/data",
                  pcEnv) > 0) &&
        (DM_TRUE == bf__cli_probe_dir_ipc(acCand, pcIpcOut, uIpcCap, pcDirOut, uDirCap)))
    {
      return DM_TRUE;
    }
  }
  pcEnv = getenv("XDG_CONFIG_HOME");
  if ((NULL != pcEnv) && ('\0' != pcEnv[0]) &&
      (snprintf(acCand, sizeof(acCand), "%s/botflow-desktop/data", pcEnv) > 0) &&
      (DM_TRUE == bf__cli_probe_dir_ipc(acCand, pcIpcOut, uIpcCap, pcDirOut, uDirCap)))
  {
    return DM_TRUE;
  }
  pcEnv = getenv("HOME");
  if ((NULL != pcEnv) && ('\0' != pcEnv[0]) &&
      (snprintf(acCand, sizeof(acCand), "%s/.config/botflow-desktop/data", pcEnv) > 0) &&
      (DM_TRUE == bf__cli_probe_dir_ipc(acCand, pcIpcOut, uIpcCap, pcDirOut, uDirCap)))
  {
    return DM_TRUE;
  }
  pcEnv = getenv("APPDATA");
  if ((NULL != pcEnv) && ('\0' != pcEnv[0]) &&
      (snprintf(acCand, sizeof(acCand), "%s/botflow-desktop/data", pcEnv) > 0) &&
      (DM_TRUE == bf__cli_probe_dir_ipc(acCand, pcIpcOut, uIpcCap, pcDirOut, uDirCap)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

/* 优先级：--token（环境变量名/文件）> BF_AUTH_TOKEN > 同目录 0600 .ipc_token（仅本机 IPC） */
static bool_t bf__cli_resolve_auth_token(dm_in const bf_cli_global_opt_st *pstOpt,
                                         dm_in bool_t bIsIpc, dm_in const char *pcIpcDir,
                                         dm_out char *pcTokOut, dm_in size_t uTokCap)
{
  const char *pcEnv = NULL;
  char acTokPath[600];

  if ((NULL == pcTokOut) || (uTokCap < 2u))
  {
    return DM_FALSE;
  }
  pcTokOut[0] = '\0';
  if ((NULL != pstOpt) && (NULL != pstOpt->pcTokenPath) && ('\0' != pstOpt->pcTokenPath[0]))
  {
    pcEnv = getenv(pstOpt->pcTokenPath);
    if ((NULL != pcEnv) && ('\0' != pcEnv[0]))
    {
      bf_cli_str_copy(pcTokOut, uTokCap, pcEnv);
      return DM_TRUE;
    }
    if (DM_TRUE == bf__cli_read_first_line(pstOpt->pcTokenPath, pcTokOut, uTokCap))
    {
      return DM_TRUE;
    }
  }
  pcEnv = getenv("BF_AUTH_TOKEN");
  if ((NULL != pcEnv) && ('\0' != pcEnv[0]))
  {
    bf_cli_str_copy(pcTokOut, uTokCap, pcEnv);
    return DM_TRUE;
  }
  if (DM_TRUE == bIsIpc)
  {
    if ((NULL != pcIpcDir) && ('\0' != pcIpcDir[0]) &&
        (snprintf(acTokPath, sizeof(acTokPath), "%s/.ipc_token", pcIpcDir) > 0) &&
        (DM_TRUE == bf__cli_read_first_line(acTokPath, pcTokOut, uTokCap)))
    {
      return DM_TRUE;
    }
    pcEnv = getenv("BOTFLOW_DATA_DIR");
    if ((NULL != pcEnv) && ('\0' != pcEnv[0]) &&
        (snprintf(acTokPath, sizeof(acTokPath), "%s/.ipc_token", pcEnv) > 0) &&
        (DM_TRUE == bf__cli_read_first_line(acTokPath, pcTokOut, uTokCap)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int bf__cli_send_hello(dm_io dm_plug_client_t *pstCli, dm_in const char *pcToken,
                              dm_in uint32 u32TimeoutMs)
{
  char acHello[512];
  bf_cli_jb_st stJ;
  dm_plug_req_st stHReq;
  dm_plug_resp_st stHResp;
  int iRc = DM_OK;

  memset(acHello, 0, sizeof(acHello));
  memset(&stHReq, 0, sizeof(stHReq));
  memset(&stHResp, 0, sizeof(stHResp));

  bf_cli_jb_init(&stJ, acHello, sizeof(acHello));
  bf_cli_jb_put_n(&stJ, "{", 1u);
  bf_cli_jb_kv_str(&stJ, "role", "cli");
  if ((NULL != pcToken) && ('\0' != pcToken[0]))
  {
    bf_cli_jb_kv_str(&stJ, "token", pcToken);
  }
  bf_cli_jb_put_n(&stJ, "}", 1u);

  stHReq.u16OpID = (uint16)BF_RPC_DM_HELLO;
  stHReq.u16SubOp = (uint16)DM_ROLE_CLI;
  stHReq.u8Flag = (uint8)DM_FRAME_F_SENSITIVE;
  stHReq.pvReq = acHello;
  stHReq.uReqLen = stJ.uLen;
  stHReq.u32TimeoutMs = (u32TimeoutMs > 0u) ? u32TimeoutMs : 5000u;

  iRc = dm_plug_client_request(pstCli, &stHReq, &stHResp);
  bf_cli_zero_mem(acHello, sizeof(acHello));
  if (DM_PLUG_OK != iRc)
  {
    if ((NULL != stHResp.pu8Body) && (stHResp.uLen > 0u))
    {
      bf_cli_zero_mem(stHResp.pu8Body, stHResp.uLen);
    }
    dm_plug_resp_free(&stHResp);
    return DM__TIMEOUT;
  }
  iRc = stHResp.iStatus;
  if ((NULL != stHResp.pu8Body) && (stHResp.uLen > 0u))
  {
    bf_cli_zero_mem(stHResp.pu8Body, stHResp.uLen);
  }
  dm_plug_resp_free(&stHResp);
  return iRc;
}

static int bf__cli_plug_full_call(dm_in const bf_cli_global_opt_st *pstOpt,
                                  dm_in const bf_cli_rpc_req_st *pstReq,
                                  dm_out dm_plug_resp_st *pstRespOut)
{
  dm_plug_client_opt_st stCOpt;
  dm_plug_client_t *pstCli = NULL;
  dm_plug_req_st stPReq;
  char acHost[128];
  char acIpcPath[512];
  char acIpcDir[512];
  char acToken[256];
  bool_t bIsIpc = DM_FALSE;
  bool_t bHasToken = DM_FALSE;
  uint16 u16Port = DM_PLUG_DEFAULT_PORT;
  uint32 u32TimeoutMs = 15000u;
  int iErr = DM_OK;
  int iRc = DM_OK;

  memset(&stCOpt, 0, sizeof(stCOpt));
  memset(&stPReq, 0, sizeof(stPReq));
  memset(pstRespOut, 0, sizeof(*pstRespOut));
  memset(acIpcPath, 0, sizeof(acIpcPath));
  memset(acIpcDir, 0, sizeof(acIpcDir));
  memset(acToken, 0, sizeof(acToken));
  bf_cli_str_copy(acHost, sizeof(acHost), (NULL != pstOpt->pcHost) ? pstOpt->pcHost : "127.0.0.1");
  if (pstOpt->u32TimeoutMs > 0u)
  {
    u32TimeoutMs = pstOpt->u32TimeoutMs;
  }

  if ((NULL != pstOpt->pcIpcPath) && ('\0' != pstOpt->pcIpcPath[0]))
  {
    bIsIpc = DM_TRUE;
    bf_cli_str_copy(acIpcPath, sizeof(acIpcPath), pstOpt->pcIpcPath);
    bf__cli_parent_dir(acIpcPath, acIpcDir, sizeof(acIpcDir));
  }
  else if ((DM_FALSE == pstOpt->bHasHostOrPort) &&
           (DM_TRUE ==
            bf__cli_auto_discover_ipc(acIpcPath, sizeof(acIpcPath), acIpcDir, sizeof(acIpcDir))))
  {
    bIsIpc = DM_TRUE;
  }

  if (DM_TRUE == bIsIpc)
  {
    stCOpt.u16Proto = DM_PLUG_PROTO_IPC;
    stCOpt.pcHost = acIpcPath;
    stCOpt.u16Port = 0u;
  }
  else
  {
    if ((NULL != pstOpt->pcAddr) && ('\0' != pstOpt->pcAddr[0]))
    {
      if (DM_OK != bf__cli_parse_addr(pstOpt->pcAddr, acHost, sizeof(acHost), &u16Port))
      {
        return DM__INVALID;
      }
    }
    else if (pstOpt->u16Port > 0u)
    {
      u16Port = pstOpt->u16Port;
    }
    stCOpt.u16Proto = DM_PLUG_PROTO_TCP;
    stCOpt.pcHost = acHost;
    stCOpt.u16Port = u16Port;
  }
  stCOpt.u32ConnectMs = u32TimeoutMs;

  bHasToken = bf__cli_resolve_auth_token(pstOpt, bIsIpc, acIpcDir, acToken, sizeof(acToken));
  pstCli = dm_plug_client_open(&stCOpt, &iErr);
  if (NULL == pstCli)
  {
    bf_cli_zero_mem(acToken, sizeof(acToken));
    return DM__TIMEOUT;
  }

  /* 若携带鉴权令牌或非 hello/ping 常规调用，同连接先执行 dm.hello 绑定 DM_ROLE_CLI */
  if ((BF_RPC_DM_HELLO != pstReq->u32LinkID) && (BF_RPC_DM_PING != pstReq->u32LinkID) &&
      (DM_TRUE == bHasToken))
  {
    iRc = bf__cli_send_hello(pstCli, acToken, u32TimeoutMs);
    bf_cli_zero_mem(acToken, sizeof(acToken));
    if (DM_OK != iRc)
    {
      dm_plug_client_close(pstCli);
      return iRc;
    }
  }
  else
  {
    bf_cli_zero_mem(acToken, sizeof(acToken));
  }

  stPReq.u16OpID = (uint16)pstReq->u32LinkID;
  stPReq.u16SubOp = (uint16)DM_ROLE_CLI;
  stPReq.u8Flag = (DM_TRUE == pstReq->bIsSensitive)
                      ? (uint8)DM_FRAME_F_SENSITIVE
                      : (uint8)(pstReq->u8FrameFlags & (uint8)DM_FRAME_F_SENSITIVE);
  stPReq.pvReq = pstReq->pcReqJson;
  stPReq.uReqLen = pstReq->uReqLen;
  stPReq.u32TimeoutMs = u32TimeoutMs;

  iRc = dm_plug_client_request(pstCli, &stPReq, pstRespOut);
  dm_plug_client_close(pstCli);
  if (DM_PLUG_OK != iRc)
  {
    if ((NULL != pstRespOut->pu8Body) && (pstRespOut->uLen > 0u))
    {
      bf_cli_zero_mem(pstRespOut->pu8Body, pstRespOut->uLen);
    }
    dm_plug_resp_free(pstRespOut);
    return DM__TIMEOUT;
  }
  return DM_OK;
}

static int bf__cli_plug_full_transport(dm_in const bf_cli_global_opt_st *pstOpt,
                                       dm_in const bf_cli_rpc_req_st *pstReq,
                                       dm_out char *pcRespBuf, dm_in size_t uRespCap,
                                       dm_out size_t *puRespLen, dm_io void *pvUser)
{
  dm_plug_resp_st stPResp;
  int iRc = DM_OK;

  (void)pvUser;
  iRc = bf__cli_plug_full_call(pstOpt, pstReq, &stPResp);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if ((NULL != stPResp.pu8Body) && (stPResp.uLen > 0u))
  {
    if ((0u == uRespCap) || (stPResp.uLen >= uRespCap))
    {
      if (DM_TRUE == pstReq->bIsSensitive)
      {
        bf_cli_zero_mem(stPResp.pu8Body, stPResp.uLen);
      }
      dm_plug_resp_free(&stPResp);
      return DM__OVERFLOW;
    }
    memcpy(pcRespBuf, stPResp.pu8Body, stPResp.uLen);
    pcRespBuf[stPResp.uLen] = '\0';
    if (NULL != puRespLen)
    {
      *puRespLen = stPResp.uLen;
    }
    if (DM_TRUE == pstReq->bIsSensitive)
    {
      bf_cli_zero_mem(stPResp.pu8Body, stPResp.uLen);
    }
  }
  else
  {
    if ((NULL != pcRespBuf) && (uRespCap > 0u))
    {
      pcRespBuf[0] = '\0';
    }
    if (NULL != puRespLen)
    {
      *puRespLen = 0u;
    }
  }
  iRc = stPResp.iStatus;
  dm_plug_resp_free(&stPResp);
  return iRc;
}

static int bf__cli_plug_full_transport_dyn(dm_in const bf_cli_global_opt_st *pstOpt,
                                           dm_in const bf_cli_rpc_req_st *pstReq,
                                           dm_io bf_cli_dynbuf_st *pstRespBuf, dm_io void *pvUser)
{
  dm_plug_resp_st stPResp;
  int iRc = DM_OK;

  (void)pvUser;
  if (NULL == pstRespBuf)
  {
    return DM__INVALID;
  }
  iRc = bf__cli_plug_full_call(pstOpt, pstReq, &stPResp);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if ((NULL != stPResp.pu8Body) && (stPResp.uLen > 0u))
  {
    if ((stPResp.uLen >= BF_CLI_RESP_MAX) || (stPResp.uLen >= pstRespBuf->uMaxCap) ||
        (DM_OK != bf_cli_dynbuf_append_n(pstRespBuf, (const char *)stPResp.pu8Body, stPResp.uLen)))
    {
      if (DM_TRUE == pstReq->bIsSensitive)
      {
        bf_cli_zero_mem(stPResp.pu8Body, stPResp.uLen);
      }
      dm_plug_resp_free(&stPResp);
      return DM__OVERFLOW;
    }
    if (DM_TRUE == pstReq->bIsSensitive)
    {
      bf_cli_zero_mem(stPResp.pu8Body, stPResp.uLen);
    }
  }
  iRc = stPResp.iStatus;
  dm_plug_resp_free(&stPResp);
  return iRc;
}
#endif

int main(int argc, char **argv)
{
  bf_cli_io_st stIo;

  memset(&stIo, 0, sizeof(stIo));
  stIo.pfIn = stdin;
  stIo.pfOut = stdout;
  stIo.pfErr = stderr;
#if defined(BF_CLI_USE_PLUG_FULL)
  stIo.pfTransport = bf__cli_plug_full_transport;
  stIo.pfTransportDyn = bf__cli_plug_full_transport_dyn;
#endif
  return bf_cli_exec(argc, argv, &stIo);
}
