/**
 * @file    bf_svc_remote_sidecar.c
 * @brief   BF-652 Afar_C 宿主推流侧车发现、验签拉起、行重组与延迟释放看门狗
 *          （纯 C11、零 OS 宏、零硬编码 TeamID 字面量）。
 */

#define DM_LOG_MOD "svc.remote.sc"

#include "bf_svc_remote_priv.h"

#include <dm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_REMOTE_RX_MAX_LINE (64u * 1024u)

typedef struct bf_remote_sc_rt
{
  dm_proc_st *pstProc;
  int iPid;
  bool_t bRunning;
  bool_t bStopping;
  bf_remote_sidecar_ev_cb pfEv;
  void *pvUser;
  char *pcRxBuf;
  size_t uRxLen;
  size_t uRxCap;
} bf_remote_sc_rt_st;

static bf_remote_sc_rt_st g_stRemoteSc;

static bool_t bf_remote__try_candidate(dm_in const char *pcCand, dm_out char *pcPathOut,
                                       dm_in size_t uCap)
{
  if (DM_TRUE != bf_remote__file_exists_reg(pcCand))
    return DM_FALSE;
  bf_str_copy(pcPathOut, uCap, pcCand);
  return DM_TRUE;
}

static void bf_remote__dir_parent(dm_io char *pcPath)
{
  size_t uLen = (NULL != pcPath) ? strlen(pcPath) : 0u;

  while ((uLen > 1u) && (('/' == pcPath[uLen - 1u]) || ('\\' == pcPath[uLen - 1u])))
    pcPath[--uLen] = '\0';
  while ((uLen > 0u) && ('/' != pcPath[uLen - 1u]) && ('\\' != pcPath[uLen - 1u]))
    pcPath[--uLen] = '\0';
  if ((uLen > 1u) && (('/' == pcPath[uLen - 1u]) || ('\\' == pcPath[uLen - 1u])))
    pcPath[uLen - 1u] = '\0';
}

bool_t bf_svc_remote_sidecar_resolve_for_exe(dm_in const char *pcExePath,
                                             dm_in const char *pcPlatformTag,
                                             dm_out char *pcPathOut, dm_in size_t uCap)
{
  char acExeDir[512];
  char acParent[512];
  char acCand[768];
  const char *pcPlat = (NULL != pcPlatformTag) ? pcPlatformTag : dm_os_platform_tag();

  if ((NULL == pcExePath) || ('\0' == pcExePath[0]) || (NULL == pcPathOut) || (0u == uCap))
    return DM_FALSE;
  pcPathOut[0] = '\0';
  bf_str_copy(acExeDir, sizeof(acExeDir), pcExePath);
  bf_remote__dir_parent(acExeDir);
  if ('\0' == acExeDir[0])
    return DM_FALSE;

  if (0 == strcmp(pcPlat, "macos"))
  {
    /* GAP-05: Contents/Resources/bin/botflow-core -> two-parent Contents/Helpers/afar-host */
    bf_str_copy(acParent, sizeof(acParent), acExeDir);
    bf_remote__dir_parent(acParent); /* Resources */
    bf_remote__dir_parent(acParent); /* Contents */
    if ((snprintf(acCand, sizeof(acCand), "%s/Helpers/afar-host", acParent) > 0) &&
        (DM_TRUE == bf_remote__try_candidate(acCand, pcPathOut, uCap)))
      return DM_TRUE;
    bf_str_copy(acParent, sizeof(acParent), acExeDir);
    bf_remote__dir_parent(acParent); /* Contents when exe is in Contents/MacOS/ */
    if ((snprintf(acCand, sizeof(acCand), "%s/Helpers/afar-host", acParent) > 0) &&
        (DM_TRUE == bf_remote__try_candidate(acCand, pcPathOut, uCap)))
      return DM_TRUE;
    if ((snprintf(acCand, sizeof(acCand), "%s/afar-host", acExeDir) > 0) &&
        (DM_TRUE == bf_remote__try_candidate(acCand, pcPathOut, uCap)))
      return DM_TRUE;
    return DM_FALSE;
  }

  {
    const char *pcBin = (0 == strcmp(pcPlat, "windows")) ? "afar-host.exe" : "afar-host";
    if ((snprintf(acCand, sizeof(acCand), "%s/resources/bin/%s", acExeDir, pcBin) > 0) &&
        (DM_TRUE == bf_remote__try_candidate(acCand, pcPathOut, uCap)))
      return DM_TRUE;
    if ((snprintf(acCand, sizeof(acCand), "%s/%s", acExeDir, pcBin) > 0) &&
        (DM_TRUE == bf_remote__try_candidate(acCand, pcPathOut, uCap)))
      return DM_TRUE;
    bf_str_copy(acParent, sizeof(acParent), acExeDir);
    bf_remote__dir_parent(acParent);
    if (('\0' != acParent[0]) &&
        (snprintf(acCand, sizeof(acCand), "%s/resources/bin/%s", acParent, pcBin) > 0) &&
        (DM_TRUE == bf_remote__try_candidate(acCand, pcPathOut, uCap)))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf_remote__resolve_from_exedir(dm_out char *pcPathOut, dm_in size_t uCap)
{
  char acExe[512];
  size_t uExeLen = sizeof(acExe);

  if (0 != dm_exepath(acExe, &uExeLen))
    return DM_FALSE;
  return bf_svc_remote_sidecar_resolve_for_exe(acExe, dm_os_platform_tag(), pcPathOut, uCap);
}

bool_t bf_remote__sidecar_resolve_default_ex(dm_out char *pcPathOut, dm_in size_t uCap,
                                             dm_out char *pcVerOut, dm_in size_t uVerCap,
                                             dm_out bool_t *pbManagedOut)
{
  char acEnv[512];
  char acCand[768];
  size_t uSz = 0u;

  if (NULL != pbManagedOut)
    *pbManagedOut = DM_FALSE;
  if ((NULL == pcPathOut) || (0u == uCap))
    return DM_FALSE;
  pcPathOut[0] = '\0';
  if ((NULL != pcVerOut) && (uVerCap > 0u))
    bf_str_copy(pcVerOut, uVerCap, BF_REMOTE_SIDECAR_DEFAULT_VER);

  /* 1) 显式环境变量覆写（隔离测试与开发，使用 dm_os_getenv 兼容 Win32 环境块） */
  uSz = sizeof(acEnv);
  if ((0 == dm_os_getenv("BOTFLOW_AFAR_HOST_BIN", acEnv, &uSz)) && ('\0' != acEnv[0]) &&
      (DM_TRUE == bf_remote__try_candidate(acEnv, pcPathOut, uCap)))
    return DM_TRUE;

  /* 2) 受管热更目录（拉起前强制 SHA-256 + macOS TeamID 验签） */
  uSz = sizeof(acEnv);
  if ((0 == dm_os_getenv("BOTFLOW_DATA_DIR", acEnv, &uSz)) && ('\0' != acEnv[0]))
  {
    int iN = snprintf(acCand, sizeof(acCand), "%s/sidecars/afar-host/current/afar-host", acEnv);
    if ((iN > 0) && ((size_t)iN < sizeof(acCand)) &&
        (DM_TRUE == bf_remote__try_candidate(acCand, pcPathOut, uCap)))
    {
      if (NULL != pbManagedOut)
        *pbManagedOut = DM_TRUE;
      return DM_TRUE;
    }
    iN = snprintf(acCand, sizeof(acCand), "%s/sidecars/afar-host/current/afar-host.exe", acEnv);
    if ((iN > 0) && ((size_t)iN < sizeof(acCand)) &&
        (DM_TRUE == bf_remote__try_candidate(acCand, pcPathOut, uCap)))
    {
      if (NULL != pbManagedOut)
        *pbManagedOut = DM_TRUE;
      return DM_TRUE;
    }
  }

  /* 3) 随包内嵌基线（Contents/Helpers/afar-host 或 resources/bin/afar-host(.exe)） */
  return bf_remote__resolve_from_exedir(pcPathOut, uCap);
}

static bool_t bf_remote__def_resolve_bin(dm_out char *pcPathOut, dm_in size_t uCap,
                                         dm_out char *pcVerOut, dm_in size_t uVerCap)
{
  return bf_remote__sidecar_resolve_default_ex(pcPathOut, uCap, pcVerOut, uVerCap, NULL);
}

bool_t bf_remote__sidecar_resolve_bin(dm_out char *pcPathOut, dm_in size_t uCap,
                                      dm_out char *pcVerOut, dm_in size_t uVerCap)
{
  if (NULL != g_stRemoteMgr.stOps.pfResolveBin)
    return g_stRemoteMgr.stOps.pfResolveBin(pcPathOut, uCap, pcVerOut, uVerCap);
  return bf_remote__def_resolve_bin(pcPathOut, uCap, pcVerOut, uVerCap);
}

static void bf_remote__rx_free(void)
{
  if (NULL != g_stRemoteSc.pcRxBuf)
  {
    dm_crypto_zero(g_stRemoteSc.pcRxBuf, g_stRemoteSc.uRxCap);
    dm_free_tag(g_stRemoteSc.pcRxBuf);
    g_stRemoteSc.pcRxBuf = NULL;
  }
  g_stRemoteSc.uRxLen = 0u;
  g_stRemoteSc.uRxCap = 0u;
}

void bf_remote__sidecar_rx_feed(dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                                dm_in bf_remote_sidecar_ev_cb pfEv, dm_io void *pvUser)
{
  size_t uOldLen = g_stRemoteSc.uRxLen;
  size_t uNeed = uOldLen + (size_t)u32Len + 1u;
  size_t uStart = 0u;
  size_t uI = 0u;

  if ((NULL == pu8Data) || (0u == u32Len))
    return;
  if (uNeed > BF_REMOTE_RX_MAX_LINE)
  {
    g_stRemoteSc.uRxLen = 0u;
    return;
  }
  if (uNeed > g_stRemoteSc.uRxCap)
  {
    size_t uNewCap = (0u == g_stRemoteSc.uRxCap) ? 4096u : (g_stRemoteSc.uRxCap * 2u);
    char *pcNew = NULL;
    while (uNewCap < uNeed)
      uNewCap *= 2u;
    pcNew = (char *)dm_malloc_tag(uNewCap, DM_MEM_TAG_SCENARIO);
    if (NULL == pcNew)
      return;
    if ((NULL != g_stRemoteSc.pcRxBuf) && (uOldLen > 0u))
      memcpy(pcNew, g_stRemoteSc.pcRxBuf, uOldLen);
    bf_remote__rx_free();
    g_stRemoteSc.pcRxBuf = pcNew;
    g_stRemoteSc.uRxLen = uOldLen;
    g_stRemoteSc.uRxCap = uNewCap;
  }
  memcpy(g_stRemoteSc.pcRxBuf + g_stRemoteSc.uRxLen, pu8Data, (size_t)u32Len);
  g_stRemoteSc.uRxLen += (size_t)u32Len;
  g_stRemoteSc.pcRxBuf[g_stRemoteSc.uRxLen] = '\0';

  for (uI = 0u; (NULL != g_stRemoteSc.pcRxBuf) && (uI < g_stRemoteSc.uRxLen); uI++)
  {
    if ('\n' == g_stRemoteSc.pcRxBuf[uI])
    {
      size_t uLineLen = uI - uStart;
      if ((uLineLen > 0u) && ('\r' == g_stRemoteSc.pcRxBuf[uStart + uLineLen - 1u]))
        uLineLen--;
      g_stRemoteSc.pcRxBuf[uStart + uLineLen] = '\0';
      if ((uLineLen > 0u) && (NULL != pfEv))
        pfEv(g_stRemoteSc.pcRxBuf + uStart, uLineLen, pvUser);
      uStart = uI + 1u;
      if ((NULL == g_stRemoteSc.pcRxBuf) || (g_stRemoteSc.uRxLen < uStart))
        return;
    }
  }
  if ((uStart > 0u) && (NULL != g_stRemoteSc.pcRxBuf) && (g_stRemoteSc.uRxLen >= uStart))
  {
    size_t uRem = g_stRemoteSc.uRxLen - uStart;
    if (uRem > 0u)
      memmove(g_stRemoteSc.pcRxBuf, g_stRemoteSc.pcRxBuf + uStart, uRem);
    g_stRemoteSc.uRxLen = uRem;
    g_stRemoteSc.pcRxBuf[uRem] = '\0';
  }
}

static void bf_remote__proc_on_out(dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                                   dm_io void *pvUser)
{
  (void)pvUser;
  bf_remote__sidecar_rx_feed(pu8Data, u32Len, g_stRemoteSc.pfEv, g_stRemoteSc.pvUser);
}

static void bf_remote__proc_on_exit(dm_in int iExitCode, dm_in int iSig, dm_io void *pvUser)
{
  bool_t bWasStopping = g_stRemoteSc.bStopping;
  dm_proc_st *pstDone = g_stRemoteSc.pstProc;

  (void)pvUser;
  g_stRemoteSc.pstProc = NULL;
  g_stRemoteSc.bRunning = DM_FALSE;
  g_stRemoteSc.bStopping = DM_FALSE;
  g_stRemoteSc.iPid = 0;
  bf_remote__rx_free();
  if (NULL != pstDone)
    dm_proc_free(pstDone);
  if (DM_FALSE == bWasStopping)
    bf_remote__mgr_on_sidecar_exit(iExitCode, iSig);
}

int bf_remote__sidecar_spawn_verified(dm_in const char *pcBin, dm_in const char *pcVer,
                                      dm_in bf_remote_sidecar_ev_cb pfEv, dm_io void *pvUser)
{
  const char *apcArgs[4] = {"--botflow-stdio", NULL, NULL, NULL};
  char acDataDir[512];
  char acLogDir[576];
  size_t uDataSz = sizeof(acDataDir);
  char *apcEnv[32];
  size_t uEnvCnt = 0u;
  dm_proc_opt_st stOpt;
  int iRc = DM_OK;
  if (DM_TRUE == g_stRemoteSc.bRunning)
    return DM_OK;
  if ((DM_TRUE == g_stRemoteSc.bStopping) || (NULL != g_stRemoteSc.pstProc))
    return DM_BUSY;
  acDataDir[0] = '\0';
  acLogDir[0] = '\0';
  if ((0 == dm_os_getenv("BOTFLOW_DATA_DIR", acDataDir, &uDataSz)) && ('\0' != acDataDir[0]))
  {
    int iN = snprintf(acLogDir, sizeof(acLogDir), "%s/logs", acDataDir);
    if ((iN > 0) && ((size_t)iN < sizeof(acLogDir)))
    {
      apcArgs[1] = "--log-dir";
      apcArgs[2] = acLogDir;
    }
  }
  memset(&stOpt, 0, sizeof(stOpt));
  uEnvCnt = bf_remote__env_build_safe(apcEnv, sizeof(apcEnv) / sizeof(apcEnv[0]));
  stOpt.pcExe = pcBin;
  stOpt.ppcArgs = apcArgs;
  stOpt.ppcEnv = (uEnvCnt > 0u) ? (const char *const *)apcEnv : NULL;
  stOpt.bMergeStderr = DM_FALSE;
  stOpt.bHideWindow = DM_TRUE;
  g_stRemoteSc.pfEv = pfEv;
  g_stRemoteSc.pvUser = pvUser;
  g_stRemoteSc.bStopping = DM_FALSE;
  iRc = dm_proc_spawn(&stOpt, bf_remote__proc_on_out, bf_remote__proc_on_exit, NULL,
                      &g_stRemoteSc.pstProc);
  bf_remote__env_free_safe(apcEnv, uEnvCnt);
  if (DM_OK != iRc)
  {
    g_stRemoteSc.pstProc = NULL;
    return iRc;
  }
  g_stRemoteSc.iPid = dm_proc_pid(g_stRemoteSc.pstProc);
  g_stRemoteSc.bRunning = DM_TRUE;
  bf_str_copy(g_stRemoteMgr.acSidecarVer, sizeof(g_stRemoteMgr.acSidecarVer), pcVer);
  return DM_OK;
}

static int bf_remote__def_start(dm_in bf_remote_sidecar_ev_cb pfEv, dm_io void *pvUser)
{
  char acBin[512], acVer[32], acErr[128];
  bool_t bManaged = DM_FALSE;
  if (DM_TRUE == g_stRemoteSc.bRunning)
    return DM_OK;
  if ((DM_TRUE == g_stRemoteSc.bStopping) || (NULL != g_stRemoteSc.pstProc))
    return DM_BUSY;
  if (DM_TRUE !=
      bf_remote__sidecar_resolve_default_ex(acBin, sizeof(acBin), acVer, sizeof(acVer), &bManaged))
    return DM_IO;
  if (DM_FALSE == bf_remote__verify_sidecar_bin_worker(acBin, bManaged, acErr, sizeof(acErr)))
    return DM_PERM;
  return bf_remote__sidecar_spawn_verified(acBin, acVer, pfEv, pvUser);
}

bool_t bf_remote__sidecar_is_default_ops(void)
{
  return ((NULL == g_stRemoteMgr.stOps.pfStart) ||
          (bf_remote__def_start == g_stRemoteMgr.stOps.pfStart))
             ? DM_TRUE
             : DM_FALSE;
}
bool_t bf_remote__sidecar_is_stopping(void)
{
  return ((DM_TRUE == g_stRemoteSc.bStopping) || (NULL != g_stRemoteSc.pstProc)) ? DM_TRUE
                                                                                 : DM_FALSE;
}
bool_t bf_remote__sidecar_has_proc(void)
{
  return (NULL != g_stRemoteSc.pstProc) ? DM_TRUE : DM_FALSE;
}

static int bf_remote__def_send(dm_in const char *pcLine, dm_in size_t uLen)
{
  if ((DM_TRUE != g_stRemoteSc.bRunning) || (NULL == g_stRemoteSc.pstProc))
    return DM_IO;
  return dm_proc_write(g_stRemoteSc.pstProc, pcLine, (uint32)uLen);
}

static void bf_remote__def_stop(dm_in bool_t bForceKill)
{
  g_stRemoteSc.bStopping = DM_TRUE;
  g_stRemoteSc.bRunning = DM_FALSE;
  bf_remote__rx_free();
  if (NULL != g_stRemoteSc.pstProc)
  {
    int iPid = dm_proc_pid(g_stRemoteSc.pstProc);
    /* R-4: 严禁在 stop/exit 回调挂起时同步 dm_proc_free；统一在 bf_remote__proc_on_exit 释放 */
    if ((DM_TRUE == bForceKill) && (iPid > 0))
      (void)dm_proc_kill_tree(iPid);
    else
      (void)dm_proc_stop(g_stRemoteSc.pstProc, BF_REMOTE_FORCE_KILL_MS);
  }
  else
  {
    g_stRemoteSc.bStopping = DM_FALSE;
    g_stRemoteSc.iPid = 0;
  }
}

static bool_t bf_remote__def_is_running(void)
{
  return g_stRemoteSc.bRunning;
}
void bf_remote__sidecar_register_default(void)
{
  bf_remote_sidecar_ops_st stDef = {.pfStart = bf_remote__def_start,
                                    .pfSendCmd = bf_remote__def_send,
                                    .pfStop = bf_remote__def_stop,
                                    .pfIsRunning = bf_remote__def_is_running,
                                    .pfResolveBin = bf_remote__def_resolve_bin,
                                    .pfNowMs = bf_now_utc_ms};
  bf_svc_remote_set_ops(&stDef);
}

int bf_remote__sidecar_start(dm_in bf_remote_sidecar_ev_cb pfEv, dm_io void *pvUser)
{
  return (NULL != g_stRemoteMgr.stOps.pfStart) ? g_stRemoteMgr.stOps.pfStart(pfEv, pvUser)
                                               : bf_remote__def_start(pfEv, pvUser);
}
int bf_remote__sidecar_send(dm_in const char *pcLine, dm_in size_t uLen)
{
  if ((NULL == pcLine) || (0u == uLen))
    return DM_INVALID;
  return (NULL != g_stRemoteMgr.stOps.pfSendCmd) ? g_stRemoteMgr.stOps.pfSendCmd(pcLine, uLen)
                                                 : bf_remote__def_send(pcLine, uLen);
}
void bf_remote__sidecar_stop(dm_in bool_t bForceKill)
{
  if (NULL != g_stRemoteMgr.stOps.pfStop)
    g_stRemoteMgr.stOps.pfStop(bForceKill);
  else
    bf_remote__def_stop(bForceKill);
}
bool_t bf_remote__sidecar_is_running(void)
{
  return (NULL != g_stRemoteMgr.stOps.pfIsRunning) ? g_stRemoteMgr.stOps.pfIsRunning()
                                                   : g_stRemoteSc.bRunning;
}
void bf_remote__sidecar_reset_default_state(void)
{
  bf_remote__rx_free();
  if (NULL == g_stRemoteSc.pstProc)
    memset(&g_stRemoteSc, 0, sizeof(g_stRemoteSc));
}

const char *bf_svc_remote_input_mode_str(dm_in bf_remote_input_mode_et eMode)
{
  if (BF_REMOTE_IN_HUMAN_EXCLUSIVE == eMode)
    return "human_exclusive";
  if (BF_REMOTE_IN_VIEW_ONLY == eMode)
    return "view_only";
  return "shared_yield";
}

bool_t bf_svc_remote_input_mode_parse(dm_in const char *pcMode,
                                      dm_out bf_remote_input_mode_et *peOut)
{
  if ((NULL == pcMode) || (NULL == peOut))
    return DM_FALSE;
  if (('\0' == pcMode[0]) || (0 == strcmp(pcMode, "shared_yield")))
  {
    *peOut = BF_REMOTE_IN_SHARED_YIELD;
    return DM_TRUE;
  }
  if (0 == strcmp(pcMode, "human_exclusive"))
  {
    *peOut = BF_REMOTE_IN_HUMAN_EXCLUSIVE;
    return DM_TRUE;
  }
  if (0 == strcmp(pcMode, "view_only"))
  {
    *peOut = BF_REMOTE_IN_VIEW_ONLY;
    return DM_TRUE;
  }
  return DM_FALSE;
}

const char *bf_svc_remote_view_profile_str(dm_in bf_remote_view_profile_et eProfile)
{
  return (BF_REMOTE_PROFILE_MINI == eProfile) ? "mini" : "full";
}

bool_t bf_svc_remote_view_profile_parse(dm_in const char *pcProfile,
                                        dm_out bf_remote_view_profile_et *peOut)
{
  if ((NULL == pcProfile) || (NULL == peOut))
    return DM_FALSE;
  if (('\0' == pcProfile[0]) || (0 == strcmp(pcProfile, "full")))
  {
    *peOut = BF_REMOTE_PROFILE_FULL;
    return DM_TRUE;
  }
  if (0 == strcmp(pcProfile, "mini"))
  {
    *peOut = BF_REMOTE_PROFILE_MINI;
    return DM_TRUE;
  }
  return DM_FALSE;
}

const char *bf_svc_remote_transport_mode_str(dm_in bf_remote_transport_mode_et eMode)
{
  return (BF_REMOTE_TR_HYBRID == eMode) ? "hybrid" : "direct_udp";
}

const char *bf_svc_remote_state_str(dm_in bf_remote_state_et eState)
{
  if (BF_REMOTE_ST_STARTING == eState)
    return "starting";
  if (BF_REMOTE_ST_WAIT_HANDSHAKE == eState)
    return "wait_handshake";
  if (BF_REMOTE_ST_STREAMING == eState)
    return "streaming";
  return (BF_REMOTE_ST_CLOSING == eState) ? "closing" : "idle";
}

void bf_svc_remote_set_hooks(dm_in const bf_remote_biz_hooks_st *pstHooks)
{
  if (NULL != pstHooks)
    g_stRemoteMgr.stHooks = *pstHooks;
  else
    memset(&g_stRemoteMgr.stHooks, 0, sizeof(g_stRemoteMgr.stHooks));
}

void bf_svc_remote_set_ops(dm_in const bf_remote_sidecar_ops_st *pstOps)
{
  if (NULL != pstOps)
    g_stRemoteMgr.stOps = *pstOps;
  else
    memset(&g_stRemoteMgr.stOps, 0, sizeof(g_stRemoteMgr.stOps));
}
