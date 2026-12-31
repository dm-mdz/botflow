/**
 ******************************************************************************
 * @file    bf_svc_gate_vault_run_policy.c
 * @brief   BF-683 4623 sec.vault.run 命令反射黑名单、全量注入鉴权、
 *          便携 0x00 覆写+fsync 擦除与启动期孤儿临时文件清扫。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.vault.run"

#include "bf_svc_sec_priv.h"

#include <dm.h>
#include <dm/fs_util.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

void gate_vault_run_exe_basename_lower(dm_in const char *pcExe, dm_out char *pcOut,
                                       dm_in size_t uCap)
{
  const char *pcSlash = NULL;
  const char *pcBslash = NULL;
  const char *pcBase = pcExe;
  size_t uLen = 0u;
  size_t uI = 0u;

  if ((NULL == pcOut) || (0u == uCap))
    return;
  pcOut[0] = '\0';
  if ((NULL == pcExe) || ('\0' == pcExe[0]))
    return;
  pcSlash = strrchr(pcExe, '/');
  pcBslash = strrchr(pcExe, '\\');
  if ((NULL != pcSlash) && (pcSlash + 1 > pcBase))
    pcBase = pcSlash + 1;
  if ((NULL != pcBslash) && (pcBslash + 1 > pcBase))
    pcBase = pcBslash + 1;
  uLen = strlen(pcBase);
  if (uLen >= uCap)
    uLen = uCap - 1u;
  for (uI = 0u; uI < uLen; uI++)
    pcOut[uI] = (char)tolower((unsigned char)pcBase[uI]);
  pcOut[uLen] = '\0';
  if ((uLen > 4u) && (0 == strcmp(pcOut + uLen - 4u, ".exe")))
    pcOut[uLen - 4u] = '\0';
}

static bool_t vault_run__is_python_exe(dm_in const char *pcBase)
{
  return ((0 == strcmp(pcBase, "python")) || (0 == strncmp(pcBase, "python3", 7u)) ||
          (0 == strncmp(pcBase, "python2", 7u)) || (0 == strcmp(pcBase, "py")))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t vault_run__is_js_exe(dm_in const char *pcBase)
{
  return ((0 == strcmp(pcBase, "node")) || (0 == strcmp(pcBase, "nodejs")) ||
          (0 == strcmp(pcBase, "deno")) || (0 == strcmp(pcBase, "bun")))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t vault_run__curl_arg_forbidden(dm_in const char *pcA)
{
  if ((0 == strcmp(pcA, "-v")) || (0 == strcmp(pcA, "--verbose")) ||
      (0 == strcmp(pcA, "--trace")) || (0 == strcmp(pcA, "--trace-ascii")) ||
      (0 == strcmp(pcA, "--trace-time")) || (0 == strcmp(pcA, "-K")) ||
      (0 == strcmp(pcA, "--config")) || (0 == strncmp(pcA, "--config=", 9u)) ||
      (0 == strcmp(pcA, "-D")) || (0 == strcmp(pcA, "--dump-header")) ||
      (0 == strncmp(pcA, "--dump-header=", 14u)))
  {
    return DM_TRUE;
  }
  if (('-' == pcA[0]) && ('-' != pcA[1]) && ('\0' != pcA[1]))
  {
    const char *pcP = pcA + 1;
    while ('\0' != *pcP)
    {
      if (('v' == *pcP) || ('K' == *pcP) || ('D' == *pcP))
        return DM_TRUE;
      pcP++;
    }
  }
  return DM_FALSE;
}

bool_t gate_vault_run_cmd_allowed(dm_in const char *pcExe, dm_in const char *const *ppcArgs,
                                  dm_in uint32 u32ArgCount)
{
  static const char *const s_apcDeny[] = {
      "sh",         "bash",    "zsh",     "dash",   "fish", "csh",      "tcsh", "ksh",    "cmd",
      "powershell", "pwsh",    "cat",     "head",   "tail", "more",     "less", "nl",     "od",
      "xxd",        "hexdump", "strings", "base64", "env",  "printenv", "set",  "export", "echo",
      "printf",     "awk",     "sed",     "grep",   "tee",  "cp",       "mv",   "tar",    "zip"};
  char acBase[128];
  uint32 u32I = 0u;
  bool_t bPy = DM_FALSE;
  bool_t bJs = DM_FALSE;
  bool_t bPerlRuby = DM_FALSE;
  bool_t bCurl = DM_FALSE;

  if ((NULL == pcExe) || ('\0' == pcExe[0]))
    return DM_FALSE;
  gate_vault_run_exe_basename_lower(pcExe, acBase, sizeof(acBase));
  if ('\0' == acBase[0])
    return DM_FALSE;
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcDeny); u32I++)
  {
    if (0 == strcmp(acBase, s_apcDeny[u32I]))
      return DM_FALSE;
  }
  bPy = vault_run__is_python_exe(acBase);
  bJs = vault_run__is_js_exe(acBase);
  bPerlRuby = ((0 == strcmp(acBase, "perl")) || (0 == strcmp(acBase, "ruby"))) ? DM_TRUE : DM_FALSE;
  bCurl = (0 == strcmp(acBase, "curl")) ? DM_TRUE : DM_FALSE;

  for (u32I = 0u; (NULL != ppcArgs) && (u32I < u32ArgCount); u32I++)
  {
    const char *pcA = ppcArgs[u32I];
    if (NULL == pcA)
      continue;
    if ((NULL != strstr(pcA, "os.getenv")) || (NULL != strstr(pcA, "os.environ")) ||
        (NULL != strstr(pcA, "process.env")) || (NULL != strstr(pcA, "ENV[")))
      return DM_FALSE;
    if ((DM_TRUE == bCurl) && (DM_TRUE == vault_run__curl_arg_forbidden(pcA)))
      return DM_FALSE;
    if ((DM_TRUE == bPy) &&
        ((0 == strcmp(pcA, "-c")) || (0 == strncmp(pcA, "-c", 2u)) ||
         (('-' == pcA[0]) && ('-' != pcA[1]) && (NULL != strchr(pcA + 1, 'c')))))
      return DM_FALSE;
    if ((DM_TRUE == bJs) && ((0 == strcmp(pcA, "-e")) || (0 == strncmp(pcA, "-e", 2u)) ||
                             (0 == strcmp(pcA, "--eval")) || (0 == strncmp(pcA, "--eval=", 7u)) ||
                             (0 == strcmp(pcA, "-p")) || (0 == strcmp(pcA, "--print")) ||
                             (0 == strncmp(pcA, "--print=", 8u))))
      return DM_FALSE;
    if ((DM_TRUE == bPerlRuby) && ((0 == strcmp(pcA, "-e")) || (0 == strncmp(pcA, "-e", 2u)) ||
                                   (0 == strcmp(pcA, "-E")) || (0 == strncmp(pcA, "-E", 2u))))
      return DM_FALSE;
    if (((0 == strcmp(pcA, "-c")) || (0 == strcmp(pcA, "-e")) || (0 == strcmp(pcA, "--eval"))) &&
        ((u32I + 1u) < u32ArgCount) && (NULL != ppcArgs[u32I + 1u]) &&
        ((NULL != strstr(ppcArgs[u32I + 1u], "environ")) ||
         (NULL != strstr(ppcArgs[u32I + 1u], "process.env")) ||
         (NULL != strchr(ppcArgs[u32I + 1u], '$'))))
      return DM_FALSE;
  }
  return DM_TRUE;
}

void sec__vault_run_secure_wipe_file(dm_in const char *pcPath, dm_in size_t uLen)
{
  uint8 au8Zero[256];
  dm_fs_st stFs;
  int iFd = -1;
  size_t uRem = uLen;
  int64 i64Off = 0;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return;
  memset(au8Zero, 0, sizeof(au8Zero));
  memset(&stFs, 0, sizeof(stFs));
  iFd = dm_fs_open(NULL, &stFs, pcPath, UV_FS_O_RDWR, 0, NULL);
  dm_fs_req_cleanup(&stFs);
  if (iFd >= 0)
  {
    if (0u == uRem)
    {
      memset(&stFs, 0, sizeof(stFs));
      if ((0 == dm_fs_fstat(NULL, &stFs, (dm_file)iFd, NULL)) && (stFs.statbuf.st_size > 0u))
        uRem = (size_t)stFs.statbuf.st_size;
      else
        uRem = sizeof(au8Zero);
      dm_fs_req_cleanup(&stFs);
    }
    while (uRem > 0u)
    {
      size_t uW = (uRem < sizeof(au8Zero)) ? uRem : sizeof(au8Zero);
      dm_buf_st stBuf = dm_buf_init((char *)au8Zero, (unsigned int)uW);
      int iWr = 0;
      memset(&stFs, 0, sizeof(stFs));
      iWr = dm_fs_write(NULL, &stFs, (dm_file)iFd, &stBuf, 1u, i64Off, NULL);
      dm_fs_req_cleanup(&stFs);
      if (iWr <= 0)
        break;
      i64Off += (int64)iWr;
      uRem = ((size_t)iWr < uRem) ? (uRem - (size_t)iWr) : 0u;
    }
    memset(&stFs, 0, sizeof(stFs));
    (void)dm_fs_fsync(NULL, &stFs, (dm_file)iFd, NULL);
    dm_fs_req_cleanup(&stFs);
    memset(&stFs, 0, sizeof(stFs));
    (void)dm_fs_close(NULL, &stFs, (dm_file)iFd, NULL);
    dm_fs_req_cleanup(&stFs);
  }
  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_unlink(NULL, &stFs, pcPath, NULL);
  dm_fs_req_cleanup(&stFs);
}

uint32 gate_vault_run_sweep_orphan_tmp(dm_in const char *pcDataDirOpt)
{
  const char *pcDir =
      ((NULL != pcDataDirOpt) && ('\0' != pcDataDirOpt[0])) ? pcDataDirOpt : sec__vault_data_dir();
  char acTmpDir[576];
  char acPath[768];
  dm_fs_st stScan;
  dm_dirent_st stEnt;
  uint32 u32Swept = 0u;

  if ((NULL == pcDir) || ('\0' == pcDir[0]))
    return 0u;
  (void)snprintf(acTmpDir, sizeof(acTmpDir), "%s/tmp", pcDir);
  memset(&stScan, 0, sizeof(stScan));
  if (dm_fs_scandir(NULL, &stScan, acTmpDir, 0, NULL) < 0)
  {
    dm_fs_req_cleanup(&stScan);
    return 0u;
  }
  while (0 == dm_fs_scandir_next(&stScan, &stEnt))
  {
    if ((NULL != stEnt.name) &&
        ((0 == strncmp(stEnt.name, "bf_vr_", 6u)) || (0 == strncmp(stEnt.name, "vault_run_", 10u))))
    {
      (void)snprintf(acPath, sizeof(acPath), "%s/%s", acTmpDir, stEnt.name);
      sec__vault_run_secure_wipe_file(acPath, 0u);
      u32Swept++;
    }
  }
  dm_fs_req_cleanup(&stScan);
  return u32Swept;
}

static bool_t sec__vault_run_authorize_one(dm_in const char *pcRef, dm_in int64 i64BotID,
                                           dm_in const char *pcExe, dm_in const char *pcExeBase)
{
  char acOwnerDev[65];
  int64 i64Now = bf_now_utc_ms();

  if ((NULL != pcExe) && ('\0' != pcExe[0]) &&
      (BF_VAULT_ROUTE_DENIED != gate_vault_grant_decide_route(
                                    pcRef, i64BotID, sec__local_device_id(), sec__local_device_id(),
                                    "vault_run", pcExe, i64Now, acOwnerDev, sizeof(acOwnerDev))))
    return DM_TRUE;
  if ((NULL != pcExeBase) && ('\0' != pcExeBase[0]) &&
      ((NULL == pcExe) || (0 != strcmp(pcExe, pcExeBase))) &&
      (BF_VAULT_ROUTE_DENIED !=
       gate_vault_grant_decide_route(pcRef, i64BotID, sec__local_device_id(),
                                     sec__local_device_id(), "vault_run", pcExeBase, i64Now,
                                     acOwnerDev, sizeof(acOwnerDev))))
    return DM_TRUE;
  return DM_FALSE;
}

int sec__vault_run_authorize_all(dm_in const bf_vault_run_req_st *pstReq,
                                 dm_in const char *pcExeBase)
{
  const char *apcChecked[BF_VAULT_RUN_INJECT_MAX + 1u];
  uint32 u32Checked = 0u;
  uint32 u32I = 0u;
  uint32 u32J = 0u;

  if (DM_TRUE == pstReq->bSkipGrantCheck)
    return DM_OK;
  if (pstReq->i64BotID <= 0)
    return DM_PERM;
  if (0u == pstReq->u32InjectCount)
  {
    if ((NULL == pstReq->pcRefID) || ('\0' == pstReq->pcRefID[0]))
      return DM_PERM;
    return (DM_TRUE == sec__vault_run_authorize_one(pstReq->pcRefID, pstReq->i64BotID,
                                                    pstReq->pcExe, pcExeBase))
               ? DM_OK
               : DM_PERM;
  }
  for (u32I = 0u; u32I < pstReq->u32InjectCount; u32I++)
  {
    const char *pcRef = ('\0' != pstReq->pastInjects[u32I].acRefID[0])
                            ? pstReq->pastInjects[u32I].acRefID
                            : pstReq->pcRefID;
    bool_t bDup = DM_FALSE;
    if ((NULL == pcRef) || ('\0' == pcRef[0]))
      return DM_INVALID;
    for (u32J = 0u; u32J < u32Checked; u32J++)
    {
      if (0 == strcmp(apcChecked[u32J], pcRef))
      {
        bDup = DM_TRUE;
        break;
      }
    }
    if (DM_TRUE == bDup)
      continue;
    if (DM_FALSE == sec__vault_run_authorize_one(pcRef, pstReq->i64BotID, pstReq->pcExe, pcExeBase))
      return DM_PERM;
    apcChecked[u32Checked++] = pcRef;
  }
  return DM_OK;
}
