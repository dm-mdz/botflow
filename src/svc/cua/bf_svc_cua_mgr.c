/**
 ******************************************************************************
 * @file    bf_svc_cua_mgr.c
 * @brief   BF-761 CUA 生命周期管理：4 级二进制解析与 5714 tool.cua.status
 *          异步工作线程探测（零 OS 宏、零主线程阻塞）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.cua"

#include "bf_cua_screen.h"
#include "bf_svc_cua_mgr_priv.h"

#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

bf__cua_mgr_state_st g_stCuaMgr;

void bf__cua_build_sidecar_root(dm_out char *pcOut, dm_in size_t uCap)
{
  char acDir[512];

  pcOut[0] = '\0';
  if (DM_FALSE == g_stCuaMgr.bInited)
  {
    return;
  }
  dm_mutex_lock(&g_stCuaMgr.stLock);
  bf_str_copy(acDir, sizeof(acDir), g_stCuaMgr.acDataDir);
  dm_mutex_unlock(&g_stCuaMgr.stLock);
  if ('\0' != acDir[0])
  {
    (void)snprintf(pcOut, uCap, "%s/sidecars/cua-driver", acDir);
  }
}

static void bf__cua_dir_parent(dm_io char *pcPath)
{
  size_t uLen = strlen(pcPath);

  while ((uLen > 1u) && (('/' == pcPath[uLen - 1u]) || ('\\' == pcPath[uLen - 1u])))
  {
    pcPath[--uLen] = '\0';
  }
  while ((uLen > 0u) && ('/' != pcPath[uLen - 1u]) && ('\\' != pcPath[uLen - 1u]))
  {
    pcPath[--uLen] = '\0';
  }
  if ((uLen > 1u) && (('/' == pcPath[uLen - 1u]) || ('\\' == pcPath[uLen - 1u])))
  {
    pcPath[uLen - 1u] = '\0';
  }
}

static bool_t bf__cua_resolve_bundled_path(dm_out char *pcOut, dm_in size_t uCap)
{
  char acExe[BF_CUA_PATH_CAP];
  char acCand[BF_CUA_PATH_CAP + 64u];
  size_t uSz = sizeof(acExe);

  pcOut[0] = '\0';
  if (DM_TRUE == bf__cua_getenv_str("BOTFLOW_CUA_BUNDLED_BIN", acCand, BF_CUA_PATH_CAP))
  {
    if (DM_TRUE == bf__cua_file_exists_reg(acCand))
    {
      bf_str_copy(pcOut, uCap, acCand);
      return DM_TRUE;
    }
    return DM_FALSE;
  }
  if (0 != dm_exepath(acExe, &uSz))
  {
    return DM_FALSE;
  }
  bf__cua_dir_parent(acExe); /* <exe_dir> */
  if (DM_TRUE == bf__cua_is_macos())
  {
    char acContents[BF_CUA_PATH_CAP];
    bf_str_copy(acContents, sizeof(acContents), acExe);
    bf__cua_dir_parent(acContents); /* Resources */
    bf__cua_dir_parent(acContents); /* Contents */
    (void)snprintf(acCand, sizeof(acCand), "%s/Helpers/cua-driver", acContents);
    if (DM_TRUE == bf__cua_file_exists_reg(acCand))
    {
      bf_str_copy(pcOut, uCap, acCand);
      return DM_TRUE;
    }
  }
  (void)snprintf(acCand, sizeof(acCand), "%s/%s", acExe, bf__cua_bin_name());
  if (DM_TRUE == bf__cua_file_exists_reg(acCand))
  {
    bf_str_copy(pcOut, uCap, acCand);
    return DM_TRUE;
  }
  return DM_FALSE;
}

static bool_t bf__cua_resolve_external_path(dm_out char *pcOut, dm_in size_t uCap)
{
  char acDis[16];
  char acHome[512];
  char acCand[BF_CUA_PATH_CAP];

  pcOut[0] = '\0';
  if ((DM_TRUE == bf__cua_getenv_str("BOTFLOW_CUA_DISABLE_EXTERNAL", acDis, sizeof(acDis))) &&
      (0 == strcmp(acDis, "1")))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == bf__cua_getenv_str("HOME", acHome, sizeof(acHome))) ||
      (DM_TRUE == bf__cua_getenv_str("USERPROFILE", acHome, sizeof(acHome))))
  {
    (void)snprintf(acCand, sizeof(acCand), "%s/.local/bin/%s", acHome, bf__cua_bin_name());
    if (DM_TRUE == bf__cua_file_exists_reg(acCand))
    {
      bf_str_copy(pcOut, uCap, acCand);
      return DM_TRUE;
    }
  }
  if (DM_TRUE == bf__cua_is_macos())
  {
    static const char s_acMacExt[] =
        "/Applications/CuaDriverLocal.app/Contents/MacOS/cua-driver-local";
    if (DM_TRUE == bf__cua_file_exists_reg(s_acMacExt))
    {
      bf_str_copy(pcOut, uCap, s_acMacExt);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf__cua_check_managed_valid(dm_in const char *pcSidecarRoot,
                                          dm_in const char *pcBundledVerOpt,
                                          dm_out char *pcManagedBinOut, dm_in size_t uBinCap,
                                          dm_out char *pcShaOut, dm_in size_t uShaCap)
{
  char acShaPath[BF_CUA_PATH_CAP];
  char acVerPath[BF_CUA_PATH_CAP];
  char acExpSha[80];
  char acMgrVer[BF_CUA_VER_CAP];

  pcManagedBinOut[0] = '\0';
  pcShaOut[0] = '\0';
  if ('\0' == pcSidecarRoot[0])
  {
    return DM_FALSE;
  }
  (void)snprintf(pcManagedBinOut, uBinCap, "%s/current/%s", pcSidecarRoot, bf__cua_bin_name());
  (void)snprintf(acShaPath, sizeof(acShaPath), "%s/current.sha256", pcSidecarRoot);
  (void)snprintf(acVerPath, sizeof(acVerPath), "%s/current.version", pcSidecarRoot);
  if ((DM_FALSE == bf__cua_file_exists_reg(pcManagedBinOut)) ||
      (DM_FALSE == bf__cua_read_trimmed(acShaPath, acExpSha, sizeof(acExpSha))) ||
      (DM_FALSE == bf__cua_verify_file_sha256(pcManagedBinOut, acExpSha, pcShaOut, uShaCap)))
  {
    pcManagedBinOut[0] = '\0';
    return DM_FALSE;
  }
  if ((NULL != pcBundledVerOpt) && ('\0' != pcBundledVerOpt[0]) &&
      (DM_TRUE == bf__cua_read_trimmed(acVerPath, acMgrVer, sizeof(acMgrVer))) &&
      (bf__cua_semver_cmp(acMgrVer, pcBundledVerOpt) <= 0))
  {
    pcManagedBinOut[0] = '\0';
    return DM_FALSE;
  }
  return DM_TRUE;
}

int bf_svc_cua_mgr_init(dm_in const char *pcDataDir)
{
  if (DM_TRUE == g_stCuaMgr.bInited)
  {
    if ((NULL != pcDataDir) && ('\0' != pcDataDir[0]))
    {
      dm_mutex_lock(&g_stCuaMgr.stLock);
      bf_str_copy(g_stCuaMgr.acDataDir, sizeof(g_stCuaMgr.acDataDir), pcDataDir);
      g_stCuaMgr.bHasCache = DM_FALSE;
      dm_mutex_unlock(&g_stCuaMgr.stLock);
    }
    return DM_OK;
  }
  memset(&g_stCuaMgr, 0, sizeof(g_stCuaMgr));
  if (0 != dm_mutex_init(&g_stCuaMgr.stLock))
  {
    return DM_FAILD;
  }
  if (NULL != pcDataDir)
  {
    bf_str_copy(g_stCuaMgr.acDataDir, sizeof(g_stCuaMgr.acDataDir), pcDataDir);
  }
  g_stCuaMgr.bInited = DM_TRUE;
  return DM_OK;
}

void bf_svc_cua_mgr_fini(void)
{
  bf_cua_screen_fini();
  if (DM_FALSE == g_stCuaMgr.bInited)
  {
    return;
  }
  dm_mutex_destroy(&g_stCuaMgr.stLock);
  memset(&g_stCuaMgr, 0, sizeof(g_stCuaMgr));
}

int bf_svc_cua_resolve(dm_out bf_cua_resolve_info_st *pstOut)
{
  char acOverride[BF_CUA_PATH_CAP];
  char acSidecarRoot[600];
  char acManagedBin[BF_CUA_PATH_CAP];
  char acManagedSha[65];
  char acBundled[BF_CUA_PATH_CAP];
  char acExternal[BF_CUA_PATH_CAP];
  char acBundledVer[BF_CUA_VER_CAP];
  bool_t bHasBundled = DM_FALSE;

  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acSource, sizeof(pstOut->acSource), "missing");

  bHasBundled = bf__cua_resolve_bundled_path(acBundled, sizeof(acBundled));
  if (DM_TRUE == bHasBundled)
  {
    bf_str_copy(pstOut->acBundledPath, sizeof(pstOut->acBundledPath), acBundled);
  }
  if (DM_TRUE == bf__cua_getenv_str("BOTFLOW_CUA_DRIVER_BIN", acOverride, sizeof(acOverride)))
  {
    if (DM_TRUE == bf__cua_file_exists_reg(acOverride))
    {
      pstOut->bInstalled = DM_TRUE;
      bf_str_copy(pstOut->acSource, sizeof(pstOut->acSource), "override");
      bf_str_copy(pstOut->acPath, sizeof(pstOut->acPath), acOverride);
      return DM_OK;
    }
  }
  bf__cua_build_sidecar_root(acSidecarRoot, sizeof(acSidecarRoot));
  acBundledVer[0] = '\0';
  if (DM_TRUE == g_stCuaMgr.bInited)
  {
    dm_mutex_lock(&g_stCuaMgr.stLock);
    bf_str_copy(acBundledVer, sizeof(acBundledVer), g_stCuaMgr.stCachedStatus.acBundledVersion);
    dm_mutex_unlock(&g_stCuaMgr.stLock);
  }
  if (DM_TRUE == bf__cua_check_managed_valid(acSidecarRoot, acBundledVer, acManagedBin,
                                             sizeof(acManagedBin), acManagedSha,
                                             sizeof(acManagedSha)))
  {
    pstOut->bInstalled = DM_TRUE;
    bf_str_copy(pstOut->acSource, sizeof(pstOut->acSource), "managed");
    bf_str_copy(pstOut->acPath, sizeof(pstOut->acPath), acManagedBin);
    bf_str_copy(pstOut->acManagedPath, sizeof(pstOut->acManagedPath), acManagedBin);
    bf_str_copy(pstOut->acSha256, sizeof(pstOut->acSha256), acManagedSha);
    return DM_OK;
  }
  if (DM_TRUE == bHasBundled)
  {
    pstOut->bInstalled = DM_TRUE;
    bf_str_copy(pstOut->acSource, sizeof(pstOut->acSource), "bundled");
    bf_str_copy(pstOut->acPath, sizeof(pstOut->acPath), acBundled);
    return DM_OK;
  }
  if (DM_TRUE == bf__cua_resolve_external_path(acExternal, sizeof(acExternal)))
  {
    pstOut->bInstalled = DM_TRUE;
    pstOut->bExternalFallbackWarn = DM_TRUE;
    bf_str_copy(pstOut->acSource, sizeof(pstOut->acSource), "external");
    bf_str_copy(pstOut->acPath, sizeof(pstOut->acPath), acExternal);
    return DM_OK;
  }
  return DM_OK;
}

int bf_svc_cua_summary_get(dm_out bf_cua_status_res_st *pstOut)
{
  bf_cua_resolve_info_st stInfo;

  if (NULL == pstOut)
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  if (DM_TRUE == g_stCuaMgr.bInited)
  {
    dm_mutex_lock(&g_stCuaMgr.stLock);
    if (DM_TRUE == g_stCuaMgr.bHasCache)
    {
      *pstOut = g_stCuaMgr.stCachedStatus;
      dm_mutex_unlock(&g_stCuaMgr.stLock);
      return DM_OK;
    }
    dm_mutex_unlock(&g_stCuaMgr.stLock);
  }
  (void)bf_svc_cua_resolve(&stInfo);
  pstOut->bInstalled = stInfo.bInstalled;
  bf_str_copy(pstOut->acSource, sizeof(pstOut->acSource), stInfo.acSource);
  bf_str_copy(pstOut->acPath, sizeof(pstOut->acPath), stInfo.acPath);
  bf_str_copy(pstOut->acSha256, sizeof(pstOut->acSha256), stInfo.acSha256);
  bf__cua_fill_platform_caps(pstOut);
  return DM_OK;
}

typedef struct bf__cua_status_job
{
  dm_work_st stWork;
  bool_t bForceRefresh;
  int iRc;
  bf_cua_status_res_st stRes;
  bf_cua_status_cb pfDone;
  void *pvUser;
} bf__cua_status_job_st;

static void bf__cua_status_work_cb(dm_io dm_work_st *pstReq)
{
  bf__cua_status_job_st *pstJ = (bf__cua_status_job_st *)pstReq->data;
  bf_cua_resolve_info_st stInfo;
  char acErr[128];

  memset(&pstJ->stRes, 0, sizeof(pstJ->stRes));
  bf__cua_fill_platform_caps(&pstJ->stRes);
  (void)bf_svc_cua_resolve(&stInfo);
  if ((DM_TRUE == stInfo.bInstalled) && (0 == strcmp(stInfo.acSource, "managed")) &&
      (DM_TRUE == bf__cua_is_macos()))
  {
    char acTeam[32];
    if (DM_FALSE == bf__cua_macos_verify_team_worker(stInfo.acPath, acTeam, sizeof(acTeam), acErr,
                                                     sizeof(acErr)))
    {
      stInfo.bInstalled = DM_FALSE;
      if ('\0' != stInfo.acBundledPath[0])
      {
        stInfo.bInstalled = DM_TRUE;
        bf_str_copy(stInfo.acSource, sizeof(stInfo.acSource), "bundled");
        bf_str_copy(stInfo.acPath, sizeof(stInfo.acPath), stInfo.acBundledPath);
      }
      else
      {
        bf_str_copy(stInfo.acSource, sizeof(stInfo.acSource), "missing");
        stInfo.acPath[0] = '\0';
      }
    }
    else
    {
      bf_str_copy(pstJ->stRes.acTeamID, sizeof(pstJ->stRes.acTeamID), acTeam);
    }
  }
  pstJ->stRes.bInstalled = stInfo.bInstalled;
  bf_str_copy(pstJ->stRes.acSource, sizeof(pstJ->stRes.acSource), stInfo.acSource);
  bf_str_copy(pstJ->stRes.acPath, sizeof(pstJ->stRes.acPath), stInfo.acPath);
  if (DM_TRUE == stInfo.bInstalled)
  {
    (void)bf__cua_verify_file_sha256(stInfo.acPath, NULL, pstJ->stRes.acSha256,
                                     sizeof(pstJ->stRes.acSha256));
    (void)bf__cua_probe_bin_version_worker(stInfo.acPath, pstJ->stRes.acVersion,
                                           sizeof(pstJ->stRes.acVersion));
    if (('\0' == pstJ->stRes.acVersion[0]) && (0 == strcmp(stInfo.acSource, "managed")))
    {
      char acRoot[600];
      char acVerFile[BF_CUA_PATH_CAP];
      bf__cua_build_sidecar_root(acRoot, sizeof(acRoot));
      if ('\0' != acRoot[0])
      {
        (void)snprintf(acVerFile, sizeof(acVerFile), "%s/current.version", acRoot);
        (void)bf__cua_read_trimmed(acVerFile, pstJ->stRes.acVersion, sizeof(pstJ->stRes.acVersion));
      }
    }
    if (('\0' != pstJ->stRes.acVersion[0]) &&
        (bf__cua_semver_cmp(pstJ->stRes.acVersion, BF_CUA_MIN_COMPAT_VER) >= 0))
    {
      pstJ->stRes.bCompatOk = DM_TRUE;
    }
  }
  if ('\0' != stInfo.acBundledPath[0])
  {
    (void)bf__cua_probe_bin_version_worker(stInfo.acBundledPath, pstJ->stRes.acBundledVersion,
                                           sizeof(pstJ->stRes.acBundledVersion));
  }
  pstJ->stRes.i64ProbedAtMs = bf_now_utc_ms();
  pstJ->iRc = DM_OK;
}

static void bf__cua_status_after_cb(dm_io dm_work_st *pstReq, dm_in int iStatus)
{
  bf__cua_status_job_st *pstJ = (bf__cua_status_job_st *)pstReq->data;
  int iRc = (0 == iStatus) ? pstJ->iRc : DM_FAILD;

  if ((DM_OK == iRc) && (DM_TRUE == g_stCuaMgr.bInited))
  {
    dm_mutex_lock(&g_stCuaMgr.stLock);
    g_stCuaMgr.stCachedStatus = pstJ->stRes;
    g_stCuaMgr.bHasCache = DM_TRUE;
    dm_mutex_unlock(&g_stCuaMgr.stLock);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_svc_cua_status_async(dm_in bool_t bForceRefresh, dm_in bf_cua_status_cb pfDone,
                            dm_io void *pvUser)
{
  bf__cua_status_job_st *pstJ = NULL;
  int64 i64Now = bf_now_utc_ms();

  if (NULL == pfDone)
  {
    return DM_INVALID;
  }
  if ((DM_FALSE == bForceRefresh) && (DM_TRUE == g_stCuaMgr.bInited))
  {
    bf_cua_status_res_st stSnap;
    bool_t bHit = DM_FALSE;
    dm_mutex_lock(&g_stCuaMgr.stLock);
    if ((DM_TRUE == g_stCuaMgr.bHasCache) &&
        ((i64Now - g_stCuaMgr.stCachedStatus.i64ProbedAtMs) < BF_CUA_STATUS_CACHE_TTL_MS))
    {
      stSnap = g_stCuaMgr.stCachedStatus;
      bHit = DM_TRUE;
    }
    dm_mutex_unlock(&g_stCuaMgr.stLock);
    if (DM_TRUE == bHit)
    {
      pfDone(DM_OK, &stSnap, pvUser);
      return DM_OK;
    }
  }
  pstJ = (bf__cua_status_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->bForceRefresh = bForceRefresh;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  pstJ->stWork.data = pstJ;
  if (0 != dm_queue_work(dm_default_loop(), &pstJ->stWork, bf__cua_status_work_cb,
                         bf__cua_status_after_cb))
  {
    dm_free_tag(pstJ);
    return DM_FAILD;
  }
  return DM_OK;
}
