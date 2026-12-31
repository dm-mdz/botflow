/**
 ******************************************************************************
 * @file    bf_biz_tool_cua_exec.c
 * @brief   B4 跨平台零 OS 宏 CUA 真执行与人工空闲探测默认实现：
 *          通过 dm_fs_stat 动态探测本机工具（macOS screencapture/osascript/ioreg，
 *          Linux xdotool），所有子进程调用严格限定在工作线程（dm_queue_work）内
 *          经 dm_proc_run_isolated 执行，严守 BF-ARCH-03 与 BF-ARCH-05。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.cua.exec"

#include "bf_biz_tool_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/cua/bf_cua_screen.h"

#include <dm.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct bf__cua_exec_work_ctx
{
  dm_work_st stWork;
  char acAction[24];
  char acTarget[256];
  char acKey[64];
  char acText[512];
  bool_t bNormCoord;
  double dNormX;
  double dNormY;
  double dNormToX;
  double dNormToY;
  int32 i32X;
  int32 i32Y;
  int32 i32ToX;
  int32 i32ToY;
  int32 i32DeltaX;
  int32 i32DeltaY;
  uint32 u32Modifiers;
  int iRc;
} bf__cua_exec_work_ctx_st;

typedef struct bf__cua_idle_probe
{
  bool_t bPending;
  uint64 u64LastIdleMs;
  uint64 u64LastSampleMonoMs;
  dm_work_st stWork;
  uint64 u64SampledMs;
} bf__cua_idle_probe_st;

static bf__cua_idle_probe_st g_stCuaIdle = {DM_FALSE, UINT64_MAX, 0u, {0}, UINT64_MAX};
static bf_dfx_rl_bucket_st s_stCuaExecRl;

static bool_t bf__cua_exec_env_match(dm_in const char *pcName, dm_in const char *pcExpectOpt)
{
  char acBuf[128];
  size_t uSz = sizeof(acBuf);

  if ((NULL == pcName) || ('\0' == pcName[0]))
    return DM_FALSE;
  acBuf[0] = '\0';
  if (0 != dm_os_getenv(pcName, acBuf, &uSz))
    return DM_FALSE;
  return (NULL != pcExpectOpt) ? ((0 == strcmp(acBuf, pcExpectOpt)) ? DM_TRUE : DM_FALSE)
                               : (('\0' != acBuf[0]) ? DM_TRUE : DM_FALSE);
}

static int bf__cua_linux_preflight_input(dm_in const char *pcAction)
{
  bool_t bWayland = (bf__cua_exec_env_match("WAYLAND_DISPLAY", NULL) ||
                     bf__cua_exec_env_match("XDG_SESSION_TYPE", "wayland"))
                        ? DM_TRUE
                        : DM_FALSE;
  bool_t bX11 = bf__cua_exec_env_match("DISPLAY", NULL);

  if (0 == strcmp(pcAction, "shot"))
    return DM_OK;
  if ((DM_FALSE == bWayland) && (DM_FALSE == bX11))
    return DM_UNSUPPORTED;
  if (DM_TRUE == bWayland)
  {
    if (0 == strcmp(pcAction, "click"))
      return bf__tool_file_is_regular("/usr/bin/ydotool") ? DM_OK : DM_UNSUPPORTED;
    if (0 == strcmp(pcAction, "type"))
      return (bf__tool_file_is_regular("/usr/bin/ydotool") ||
              bf__tool_file_is_regular("/usr/bin/wtype"))
                 ? DM_OK
                 : DM_UNSUPPORTED;
    return DM_UNSUPPORTED;
  }
  if ((0 == strcmp(pcAction, "click")) || (0 == strcmp(pcAction, "type")))
    return bf__tool_file_is_regular("/usr/bin/xdotool") ? DM_OK : DM_UNSUPPORTED;
  return DM_UNSUPPORTED;
}

static int bf__cua_run_cmd_work(dm_in const char *pcExe, dm_in const char *const *ppcArgs)
{
  char acOut[512];
  size_t uOutLen = 0u;
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  int iRc = DM_OK;

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.pcExe = pcExe;
  stOpt.ppcArgs = ppcArgs;
  stOpt.u32TimeoutMs = 4000u;
  stOpt.u32MaxOutBytes = sizeof(acOut) - 1u;
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_TRUE;
  iRc = dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut) - 1u, &uOutLen, &stRes);
  return ((DM_OK == iRc) && (DM_FALSE == stRes.bTimedOut) && (0 == stRes.iExitCode)) ? DM_OK
                                                                                     : DM_IO;
}

static bool_t bf__cua_exec_ydotool_work(dm_io bf__cua_exec_work_ctx_st *pstC, dm_in int32 i32PxX,
                                        dm_in int32 i32PxY)
{
  if ((0 == strcmp(pstC->acAction, "click")) &&
      (DM_TRUE == bf__tool_file_is_regular("/usr/bin/ydotool")))
  {
    char acX[24];
    char acY[24];
    const char *apcMove[7] = {"mousemove", "--absolute", "-x", acX, "-y", acY, NULL};
    const char *apcClick[3] = {"click", "0xC0", NULL};
    (void)snprintf(acX, sizeof(acX), "%d", (int)i32PxX);
    (void)snprintf(acY, sizeof(acY), "%d", (int)i32PxY);
    pstC->iRc = bf__cua_run_cmd_work("/usr/bin/ydotool", apcMove);
    if (DM_OK == pstC->iRc)
      pstC->iRc = bf__cua_run_cmd_work("/usr/bin/ydotool", apcClick);
    return DM_TRUE;
  }
  if (0 == strcmp(pstC->acAction, "type"))
  {
    const char *pcTxt = ('\0' != pstC->acText[0]) ? pstC->acText : pstC->acTarget;
    if (DM_TRUE == bf__tool_file_is_regular("/usr/bin/ydotool"))
    {
      const char *apcType[4] = {"type", "--", pcTxt, NULL};
      pstC->iRc = bf__cua_run_cmd_work("/usr/bin/ydotool", apcType);
      return DM_TRUE;
    }
    if (DM_TRUE == bf__tool_file_is_regular("/usr/bin/wtype"))
    {
      const char *apcWtype[3] = {"--", pcTxt, NULL};
      pstC->iRc = bf__cua_run_cmd_work("/usr/bin/wtype", apcWtype);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf__cua_idle_work(dm_io dm_work_st *pstWork)
{
  bf__cua_idle_probe_st *pstP = container_of(pstWork, bf__cua_idle_probe_st, stWork);
  char acOut[2048];
  size_t uOutLen = 0u;
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;

  pstP->u64SampledMs = UINT64_MAX;
  if (DM_TRUE == bf__tool_file_is_regular("/usr/sbin/ioreg"))
  {
    static const char *const s_apcArgs[] = {"-c", "IOHIDSystem", "-d", "4", NULL};
    memset(&stOpt, 0, sizeof(stOpt));
    memset(&stRes, 0, sizeof(stRes));
    memset(acOut, 0, sizeof(acOut));
    stOpt.pcExe = "/usr/sbin/ioreg";
    stOpt.ppcArgs = s_apcArgs;
    stOpt.u32TimeoutMs = 1500u;
    stOpt.u32MaxOutBytes = sizeof(acOut) - 1u;
    stOpt.bHideWindow = DM_TRUE;
    if ((DM_OK == dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut) - 1u, &uOutLen, &stRes)) &&
        (DM_FALSE == stRes.bTimedOut) && (uOutLen > 0u))
    {
      const char *pcHit = strstr(acOut, "\"HIDIdleTime\" = ");
      if (NULL != pcHit)
      {
        uint64 u64Ns = (uint64)strtoull(pcHit + 16u, NULL, 10);
        pstP->u64SampledMs = u64Ns / 1000000ULL;
      }
    }
  }
}

static void bf__cua_idle_after(dm_io dm_work_st *pstWork, dm_in int iStatus)
{
  bf__cua_idle_probe_st *pstP = container_of(pstWork, bf__cua_idle_probe_st, stWork);
  if (0 == iStatus)
  {
    pstP->u64LastIdleMs = pstP->u64SampledMs;
    pstP->u64LastSampleMonoMs = dm_hrtime() / 1000000ULL;
  }
  pstP->bPending = DM_FALSE;
}

uint64 bf_biz_tool_cua_default_idle_ms(dm_io void *pvUser)
{
  uint64 u64NowMono = dm_hrtime() / 1000000ULL;
  (void)pvUser;

  if ((DM_FALSE == g_stCuaIdle.bPending) &&
      ((0u == g_stCuaIdle.u64LastSampleMonoMs) ||
       ((u64NowMono - g_stCuaIdle.u64LastSampleMonoMs) >= 500u)))
  {
    g_stCuaIdle.bPending = DM_TRUE;
    if (0 != dm_queue_work(dm_default_loop(), &g_stCuaIdle.stWork, bf__cua_idle_work,
                           bf__cua_idle_after))
    {
      g_stCuaIdle.bPending = DM_FALSE;
    }
  }
  return g_stCuaIdle.u64LastIdleMs;
}

static bool_t bf__cua_map_input_kind(dm_in const char *pcAction,
                                     dm_out bf_cua_screen_input_kind_et *peKindOut)
{
  if (0 == strcmp(pcAction, "click"))
  {
    *peKindOut = BF_CUA_SCR_IN_CLICK;
    return DM_TRUE;
  }
  if (0 == strcmp(pcAction, "dblclick"))
  {
    *peKindOut = BF_CUA_SCR_IN_DBLCLICK;
    return DM_TRUE;
  }
  if (0 == strcmp(pcAction, "rclick"))
  {
    *peKindOut = BF_CUA_SCR_IN_RCLICK;
    return DM_TRUE;
  }
  if (0 == strcmp(pcAction, "drag"))
  {
    *peKindOut = BF_CUA_SCR_IN_DRAG;
    return DM_TRUE;
  }
  if (0 == strcmp(pcAction, "scroll"))
  {
    *peKindOut = BF_CUA_SCR_IN_SCROLL;
    return DM_TRUE;
  }
  if (0 == strcmp(pcAction, "key"))
  {
    *peKindOut = BF_CUA_SCR_IN_KEY;
    return DM_TRUE;
  }
  if (0 == strcmp(pcAction, "type"))
  {
    *peKindOut = BF_CUA_SCR_IN_TYPE;
    return DM_TRUE;
  }
  if (0 == strcmp(pcAction, "hotkey"))
  {
    *peKindOut = BF_CUA_SCR_IN_HOTKEY;
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf__cua_exec_work(dm_io dm_work_st *pstWork)
{
  bf__cua_exec_work_ctx_st *pstC = container_of(pstWork, bf__cua_exec_work_ctx_st, stWork);
  char acOut[1024];
  size_t uOutLen = 0u;
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  bf_cua_screen_input_kind_et eKind = BF_CUA_SCR_IN_CLICK;
  int32 i32PxX = pstC->i32X;
  int32 i32PxY = pstC->i32Y;

  pstC->iRc = DM_OK;
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.u32TimeoutMs = 4000u;
  stOpt.u32MaxOutBytes = sizeof(acOut) - 1u;
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_TRUE;

  if ((0 == strcmp(pstC->acAction, "shot")) &&
      (DM_TRUE == bf__tool_file_is_regular("/usr/sbin/screencapture")))
  {
    const char *pcOutPath = ('\0' != pstC->acTarget[0]) ? pstC->acTarget : "/tmp/bf_cua_shot.jpg";
    const char *apcArgs[6];
    apcArgs[0] = "-x";
    apcArgs[1] = "-t";
    apcArgs[2] = "jpg";
    apcArgs[3] = pcOutPath;
    apcArgs[4] = NULL;
    stOpt.pcExe = "/usr/sbin/screencapture";
    stOpt.ppcArgs = apcArgs;
    pstC->iRc = dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut) - 1u, &uOutLen, &stRes);
    if ((DM_OK == pstC->iRc) && (0 != stRes.iExitCode))
    {
      pstC->iRc = DM_PERM;
    }
    return;
  }

  if (DM_TRUE == bf__cua_map_input_kind(pstC->acAction, &eKind))
  {
    bf_cua_screen_input_req_st stIn;
    uint32 u32W = 0u;
    uint32 u32H = 0u;
    int iInjRc = DM_UNSUPPORTED;

    if ((DM_TRUE == pstC->bNormCoord) && (DM_OK == bf_cua_screen_primary_bounds(&u32W, &u32H)) &&
        (u32W > 0u) && (u32H > 0u))
    {
      i32PxX = (int32)(pstC->dNormX * (double)u32W);
      i32PxY = (int32)(pstC->dNormY * (double)u32H);
    }
    memset(&stIn, 0, sizeof(stIn));
    stIn.eKind = eKind;
    stIn.bNormCoord = pstC->bNormCoord;
    stIn.dNormX = pstC->dNormX;
    stIn.dNormY = pstC->dNormY;
    stIn.dNormToX = pstC->dNormToX;
    stIn.dNormToY = pstC->dNormToY;
    stIn.i32X = pstC->i32X;
    stIn.i32Y = pstC->i32Y;
    stIn.i32ToX = pstC->i32ToX;
    stIn.i32ToY = pstC->i32ToY;
    stIn.i32DeltaX = pstC->i32DeltaX;
    stIn.i32DeltaY = pstC->i32DeltaY;
    stIn.u32Modifiers = pstC->u32Modifiers;
    stIn.pcKey = ('\0' != pstC->acKey[0]) ? pstC->acKey : pstC->acTarget;
    stIn.pcText = ('\0' != pstC->acText[0]) ? pstC->acText : pstC->acTarget;
    iInjRc = bf_cua_screen_input_inject(&stIn);
    if (DM_UNSUPPORTED != iInjRc)
    {
      pstC->iRc = iInjRc;
      return;
    }
  }

  if (bf__cua_exec_env_match("WAYLAND_DISPLAY", NULL) ||
      bf__cua_exec_env_match("XDG_SESSION_TYPE", "wayland"))
  {
    if (DM_FALSE == bf__cua_exec_ydotool_work(pstC, i32PxX, i32PxY))
      pstC->iRc = DM_UNSUPPORTED;
    return;
  }

  if (DM_TRUE == bf__tool_file_is_regular("/usr/bin/xdotool"))
  {
    char acX[24];
    char acY[24];
    (void)snprintf(acX, sizeof(acX), "%d", (int)i32PxX);
    (void)snprintf(acY, sizeof(acY), "%d", (int)i32PxY);
    if (0 == strcmp(pstC->acAction, "type"))
    {
      const char *apcArgs[4] = {"type", "--",
                                ('\0' != pstC->acText[0]) ? pstC->acText : pstC->acTarget, NULL};
      pstC->iRc = bf__cua_run_cmd_work("/usr/bin/xdotool", apcArgs);
    }
    else if (0 == strcmp(pstC->acAction, "click"))
    {
      const char *apcArgs[6] = {"mousemove", acX, acY, "click", "1", NULL};
      pstC->iRc = bf__cua_run_cmd_work("/usr/bin/xdotool", apcArgs);
    }
    else
    {
      pstC->iRc = DM_UNSUPPORTED;
    }
    return;
  }
  pstC->iRc = DM_UNSUPPORTED;
}

static void bf__cua_exec_after(dm_io dm_work_st *pstWork, dm_in int iStatus)
{
  bf__cua_exec_work_ctx_st *pstC = container_of(pstWork, bf__cua_exec_work_ctx_st, stWork);
  if ((0 != iStatus) || (DM_OK != pstC->iRc))
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "CUA_EXEC_FAIL";
    stDfx.i32Rc = pstC->iRc;
    BF_DFX_WARN_RL(&s_stCuaExecRl, 60000ULL, 5u, &stDfx, "action=%s rc=%d status=%d",
                   pstC->acAction, pstC->iRc, iStatus);
  }
  dm_free_tag(pstC);
}

int bf_biz_tool_cua_default_exec(dm_in const bf_tool_cua_action_req_st *pstReq, dm_io void *pvUser)
{
  bf__cua_exec_work_ctx_st *pstC = NULL;
  (void)pvUser;

  if ((NULL == pstReq) || (NULL == pstReq->pcAction) || ('\0' == pstReq->pcAction[0]))
  {
    return DM_INVALID;
  }
  if (0 == strcmp(dm_os_platform_tag(), "linux"))
  {
    int iPreRc = bf__cua_linux_preflight_input(pstReq->pcAction);
    if (DM_OK != iPreRc)
    {
      return iPreRc;
    }
  }
  pstC = (bf__cua_exec_work_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_SCENARIO);
  if (NULL == pstC)
  {
    return DM_ALLOC;
  }
  bf_str_copy(pstC->acAction, sizeof(pstC->acAction), pstReq->pcAction);
  bf_str_copy(pstC->acTarget, sizeof(pstC->acTarget),
              (NULL != pstReq->pcTargetDesc) ? pstReq->pcTargetDesc : "");
  bf_str_copy(pstC->acKey, sizeof(pstC->acKey), (NULL != pstReq->pcKey) ? pstReq->pcKey : "");
  bf_str_copy(pstC->acText, sizeof(pstC->acText), (NULL != pstReq->pcText) ? pstReq->pcText : "");
  pstC->bNormCoord = pstReq->bNormCoord;
  pstC->dNormX = pstReq->dNormX;
  pstC->dNormY = pstReq->dNormY;
  pstC->dNormToX = pstReq->dNormToX;
  pstC->dNormToY = pstReq->dNormToY;
  pstC->i32X = pstReq->i32X;
  pstC->i32Y = pstReq->i32Y;
  pstC->i32ToX = pstReq->i32ToX;
  pstC->i32ToY = pstReq->i32ToY;
  pstC->i32DeltaX = pstReq->i32DeltaX;
  pstC->i32DeltaY = pstReq->i32DeltaY;
  pstC->u32Modifiers = pstReq->u32Modifiers;

  if (0 != dm_queue_work(dm_default_loop(), &pstC->stWork, bf__cua_exec_work, bf__cua_exec_after))
  {
    dm_free_tag(pstC);
    return DM_IO;
  }
  return DM_OK;
}
