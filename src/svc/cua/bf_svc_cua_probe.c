/**
 ******************************************************************************
 * @file    bf_svc_cua_probe.c
 * @brief   BF-761 CUA 探测与验签辅助：文件/环境/版本号解析、SHA-256 校验、
 *          macOS codesign TeamIdentifier 守卫、--version 探测与平台能力采集。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.cua.probe"

#include "bf_svc_cua_mgr_priv.h"

#include <dm/fs_util.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>
#include <dm.h>
#include <dm/sha256.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

bool_t bf__cua_is_windows(void)
{
  return (0 == strcmp(dm_os_platform_tag(), "windows")) ? DM_TRUE : DM_FALSE;
}

bool_t bf__cua_is_macos(void)
{
  return (0 == strcmp(dm_os_platform_tag(), "macos")) ? DM_TRUE : DM_FALSE;
}

const char *bf__cua_bin_name(void)
{
  return (DM_TRUE == bf__cua_is_windows()) ? "cua-driver.exe" : "cua-driver";
}

bool_t bf__cua_file_exists_reg(dm_in const char *pcPath)
{
  dm_fs_st stReq;
  bool_t bOk = DM_FALSE;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stReq, 0, sizeof(stReq));
  if (0 == dm_fs_stat(NULL, &stReq, pcPath, NULL))
  {
    bOk = (0x8000u == (stReq.statbuf.st_mode & 0xF000u)) ? DM_TRUE : DM_FALSE;
  }
  dm_fs_req_cleanup(&stReq);
  return bOk;
}

bool_t bf__cua_getenv_str(dm_in const char *pcKey, dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uSz = uCap;

  if ((NULL == pcKey) || (NULL == pcOut) || (uCap < 2u))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  if ((0 == dm_os_getenv(pcKey, pcOut, &uSz)) && ('\0' != pcOut[0]))
  {
    return DM_TRUE;
  }
  pcOut[0] = '\0';
  return DM_FALSE;
}

static void bf__cua_parse_semver_nums(dm_in const char *pcVer, dm_out uint32 auOut[3])
{
  const char *pcP = pcVer;
  uint32 u32Idx = 0u;

  auOut[0] = 0u;
  auOut[1] = 0u;
  auOut[2] = 0u;
  if (NULL == pcP)
  {
    return;
  }
  while (('\0' != *pcP) && (0 == isdigit((unsigned char)*pcP)))
  {
    pcP++;
  }
  while (('\0' != *pcP) && (u32Idx < 3u))
  {
    uint32 u32Val = 0u;
    while (0 != isdigit((unsigned char)*pcP))
    {
      u32Val = (u32Val * 10u) + (uint32)(*pcP - '0');
      pcP++;
    }
    auOut[u32Idx++] = u32Val;
    if ('.' == *pcP)
    {
      pcP++;
    }
    else
    {
      break;
    }
  }
}

int bf__cua_semver_cmp(dm_in const char *pcA, dm_in const char *pcB)
{
  uint32 auA[3];
  uint32 auB[3];
  uint32 u32I = 0u;

  bf__cua_parse_semver_nums(pcA, auA);
  bf__cua_parse_semver_nums(pcB, auB);
  for (u32I = 0u; u32I < 3u; u32I++)
  {
    if (auA[u32I] > auB[u32I])
    {
      return 1;
    }
    if (auA[u32I] < auB[u32I])
    {
      return -1;
    }
  }
  return 0;
}

bool_t bf__cua_parse_version_str(dm_in const char *pcRaw, dm_out char *pcOut, dm_in size_t uCap)
{
  const char *pcP = pcRaw;
  size_t uW = 0u;

  if ((NULL == pcOut) || (uCap < 2u))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  if (NULL == pcP)
  {
    return DM_FALSE;
  }
  while (('\0' != *pcP) && (0 == isdigit((unsigned char)*pcP)))
  {
    pcP++;
  }
  while (('\0' != *pcP) && (uW + 1u < uCap))
  {
    char cCh = *pcP++;
    if ((0 != isdigit((unsigned char)cCh)) || ('.' == cCh) || ('-' == cCh) || ('+' == cCh) ||
        (0 != isalpha((unsigned char)cCh)))
    {
      pcOut[uW++] = cCh;
    }
    else
    {
      break;
    }
  }
  pcOut[uW] = '\0';
  return (uW > 0u) ? DM_TRUE : DM_FALSE;
}

bool_t bf__cua_read_trimmed(dm_in const char *pcPath, dm_out char *pcOut, dm_in size_t uCap)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uStart = 0u;
  size_t uEnd = 0u;

  if ((NULL == pcOut) || (uCap < 2u))
  {
    return DM_FALSE;
  }
  pcOut[0] = '\0';
  if (DM_OK != dm_fs_read_file(pcPath, 4096u, &pcBuf, &uLen))
  {
    return DM_FALSE;
  }
  uEnd = uLen;
  while ((uStart < uEnd) && (0 != isspace((unsigned char)pcBuf[uStart])))
  {
    uStart++;
  }
  while ((uEnd > uStart) && (0 != isspace((unsigned char)pcBuf[uEnd - 1u])))
  {
    uEnd--;
  }
  if (uEnd > uStart)
  {
    size_t uCopy = uEnd - uStart;
    if (uCopy >= uCap)
    {
      uCopy = uCap - 1u;
    }
    memcpy(pcOut, pcBuf + uStart, uCopy);
    pcOut[uCopy] = '\0';
  }
  dm_free_tag(pcBuf);
  return ('\0' != pcOut[0]) ? DM_TRUE : DM_FALSE;
}

bool_t bf__cua_verify_file_sha256(dm_in const char *pcPath, dm_in const char *pcExpectedHex,
                                  dm_out char *pcActualHexOpt, dm_in size_t uActualCap)
{
  uint8 auDig[DM_SHA256_DIGEST_SIZE];
  char acActual[DM_SHA256_HEX_SIZE];
  size_t uI = 0u;

  if ((NULL != pcActualHexOpt) && (uActualCap > 0u))
  {
    pcActualHexOpt[0] = '\0';
  }
  if ((NULL == pcPath) || (DM_OK != dm_sha256_file(pcPath, auDig)) ||
      (DM_OK != dm_sha256_to_hex(auDig, acActual, sizeof(acActual))))
  {
    return DM_FALSE;
  }
  if ((NULL != pcActualHexOpt) && (uActualCap > 0u))
  {
    bf_str_copy(pcActualHexOpt, uActualCap, acActual);
  }
  if ((NULL == pcExpectedHex) || (64u != strlen(pcExpectedHex)))
  {
    return DM_FALSE;
  }
  for (uI = 0u; uI < 64u; uI++)
  {
    if (bf_ascii_lower(acActual[uI]) != bf_ascii_lower(pcExpectedHex[uI]))
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t bf__cua_extract_team_id(dm_in const char *pcText, dm_out char *pcOut,
                                      dm_in size_t uCap)
{
  const char *pcP = strstr(pcText, "TeamIdentifier=");
  size_t uW = 0u;

  pcOut[0] = '\0';
  if (NULL == pcP)
  {
    return DM_FALSE;
  }
  pcP += strlen("TeamIdentifier=");
  while (('\0' != *pcP) && ('\n' != *pcP) && ('\r' != *pcP) && (uW + 1u < uCap))
  {
    pcOut[uW++] = *pcP++;
  }
  pcOut[uW] = '\0';
  if (('\0' == pcOut[0]) || (0 == strcmp(pcOut, "not set")))
  {
    pcOut[0] = '\0';
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf__cua_macos_read_team_id_worker(dm_in const char *pcBinPath, dm_out char *pcTeamOut,
                                                dm_in size_t uTeamCap)
{
  const char *apcArgs[3] = {"-dv", pcBinPath, NULL};
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  char acOut[2048];
  size_t uOutLen = 0u;

  pcTeamOut[0] = '\0';
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.pcExe = "/usr/bin/codesign";
  stOpt.ppcArgs = apcArgs;
  stOpt.u32TimeoutMs = 5000u;
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_TRUE;
  if ((DM_OK != dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut), &uOutLen, &stRes)) ||
      (0 != stRes.iExitCode))
  {
    return DM_FALSE;
  }
  return bf__cua_extract_team_id(acOut, pcTeamOut, uTeamCap);
}

bool_t bf__cua_macos_verify_team_worker(dm_in const char *pcBinPath, dm_out char *pcTeamOut,
                                        dm_in size_t uTeamCap, dm_out char *pcErrOut,
                                        dm_in size_t uErrCap)
{
  char acExpected[32];
  char acActual[32];
  const char *apcVerArgs[4] = {"--verify", "--strict", pcBinPath, NULL};
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  char acOut[1024];
  size_t uOutLen = 0u;

  pcTeamOut[0] = '\0';
  pcErrOut[0] = '\0';
  if (DM_FALSE == bf__cua_is_macos())
  {
    return DM_TRUE;
  }
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.pcExe = "/usr/bin/codesign";
  stOpt.ppcArgs = apcVerArgs;
  stOpt.u32TimeoutMs = 5000u;
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_TRUE;
  if ((DM_OK != dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut), &uOutLen, &stRes)) ||
      (0 != stRes.iExitCode))
  {
    bf_str_copy(pcErrOut, uErrCap, "macOS codesign --verify --strict failed");
    return DM_FALSE;
  }
  if (DM_FALSE == bf__cua_macos_read_team_id_worker(pcBinPath, acActual, sizeof(acActual)))
  {
    bf_str_copy(pcErrOut, uErrCap, "macOS binary missing valid TeamIdentifier (unsigned/ad-hoc)");
    return DM_FALSE;
  }
  bf_str_copy(pcTeamOut, uTeamCap, acActual);
  if ((DM_FALSE ==
       bf__cua_getenv_str("BOTFLOW_CUA_EXPECTED_TEAM_ID", acExpected, sizeof(acExpected))) &&
      (DM_FALSE == bf__cua_getenv_str("BOTFLOW_APPLE_TEAM_ID", acExpected, sizeof(acExpected))))
  {
    char acSelfExe[BF_CUA_PATH_CAP];
    size_t uSz = sizeof(acSelfExe);
    acExpected[0] = '\0';
    if (0 == dm_exepath(acSelfExe, &uSz))
    {
      (void)bf__cua_macos_read_team_id_worker(acSelfExe, acExpected, sizeof(acExpected));
    }
  }
  if (('\0' == acExpected[0]) || (0 != strcmp(acActual, acExpected)))
  {
    (void)snprintf(pcErrOut, uErrCap,
                   "macOS TeamIdentifier mismatch (got=%s, expected=%s); use host_app_update",
                   acActual, ('\0' != acExpected[0]) ? acExpected : "host-signed");
    return DM_FALSE;
  }
  return DM_TRUE;
}

bool_t bf__cua_probe_bin_version_worker(dm_in const char *pcBinPath, dm_out char *pcVerOut,
                                        dm_in size_t uVerCap)
{
  const char *apcArgs[2] = {"--version", NULL};
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  char acOut[512];
  size_t uOutLen = 0u;

  pcVerOut[0] = '\0';
  if (DM_FALSE == bf__cua_file_exists_reg(pcBinPath))
  {
    return DM_FALSE;
  }
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.pcExe = pcBinPath;
  stOpt.ppcArgs = apcArgs;
  stOpt.u32TimeoutMs = 5000u;
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_TRUE;
  if ((DM_OK != dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut), &uOutLen, &stRes)) ||
      (0 != stRes.iExitCode))
  {
    return DM_FALSE;
  }
  return bf__cua_parse_version_str(acOut, pcVerOut, uVerCap);
}

void bf__cua_fill_platform_caps(dm_out bf_cua_status_res_st *pstRes)
{
  char acDisp[64];

  if (DM_TRUE == bf__cua_is_macos())
  {
    bf_str_copy(pstRes->acDisplayBackend, sizeof(pstRes->acDisplayBackend), "macos_quartz");
    bf_str_copy(pstRes->acTccAccessibility, sizeof(pstRes->acTccAccessibility), "unknown");
    bf_str_copy(pstRes->acTccScreenRecording, sizeof(pstRes->acTccScreenRecording), "unknown");
    bf_str_copy(pstRes->acUpgradeMode, sizeof(pstRes->acUpgradeMode), "host_app_update");
  }
  else if (DM_TRUE == bf__cua_is_windows())
  {
    bf_str_copy(pstRes->acDisplayBackend, sizeof(pstRes->acDisplayBackend), "win32");
    bf_str_copy(pstRes->acTccAccessibility, sizeof(pstRes->acTccAccessibility), "na");
    bf_str_copy(pstRes->acTccScreenRecording, sizeof(pstRes->acTccScreenRecording), "na");
    bf_str_copy(pstRes->acUpgradeMode, sizeof(pstRes->acUpgradeMode), "hot_sidecar");
  }
  else
  {
    bf_str_copy(pstRes->acTccAccessibility, sizeof(pstRes->acTccAccessibility), "na");
    bf_str_copy(pstRes->acTccScreenRecording, sizeof(pstRes->acTccScreenRecording), "na");
    bf_str_copy(pstRes->acUpgradeMode, sizeof(pstRes->acUpgradeMode), "hot_sidecar");
    if (DM_TRUE == bf__cua_getenv_str("WAYLAND_DISPLAY", acDisp, sizeof(acDisp)))
    {
      bf_str_copy(pstRes->acDisplayBackend, sizeof(pstRes->acDisplayBackend), "wayland");
    }
    else if (DM_TRUE == bf__cua_getenv_str("DISPLAY", acDisp, sizeof(acDisp)))
    {
      bf_str_copy(pstRes->acDisplayBackend, sizeof(pstRes->acDisplayBackend), "x11");
    }
    else
    {
      bf_str_copy(pstRes->acDisplayBackend, sizeof(pstRes->acDisplayBackend), "headless");
    }
  }
}
