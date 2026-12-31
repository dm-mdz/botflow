/**
 * @file    bf_svc_remote_env.c
 * @brief   BF-652 Afar_C 侧车安全环境白名单构建与停机期子进程有界排空（纯 C11、零 OS 宏）。
 */

#define DM_LOG_MOD "svc.remote.env"

#include "bf_svc_remote_priv.h"

#include <stdio.h>
#include <string.h>

#define BF_REMOTE_ENV_VAL_CAP 4096u

static const char *const s_apcSafeEnvKeys[] = {
    "PATH",
    "HOME",
    "USER",
    "LOGNAME",
    "TMPDIR",
    "DISPLAY",
    "WAYLAND_DISPLAY",
    "XDG_RUNTIME_DIR",
    "DBUS_SESSION_BUS_ADDRESS",
    "XAUTHORITY",
    "XDG_SESSION_TYPE",
    "XDG_CURRENT_DESKTOP",
    "XDG_SESSION_CLASS",
    "PIPEWIRE_RUNTIME_DIR",
    "PULSE_SERVER",
    "LANG",
    "LC_ALL",
    "SYSTEMROOT",
    "WINDIR",
    "TEMP",
    "TMP",
    "APPDATA",
    "LOCALAPPDATA",
    "USERPROFILE",
    "COMSPEC",
    "PATHEXT",
};

size_t bf_remote__env_build_safe(dm_out char **ppcOut, dm_in size_t uCap)
{
  char *pcVal = NULL;
  size_t uCnt = 0u;
  size_t uI = 0u;

  if ((NULL == ppcOut) || (uCap < 2u))
    return 0u;
  ppcOut[0] = NULL;
  pcVal = (char *)dm_malloc_tag(BF_REMOTE_ENV_VAL_CAP, DM_MEM_TAG_SCENARIO);
  if (NULL == pcVal)
    return 0u;
  for (uI = 0u; (uI < ARRAY_SIZE(s_apcSafeEnvKeys)) && ((uCnt + 1u) < uCap); uI++)
  {
    const char *pcKey = s_apcSafeEnvKeys[uI];
    size_t uSz = BF_REMOTE_ENV_VAL_CAP;
    if ((0 == dm_os_getenv(pcKey, pcVal, &uSz)) && ('\0' != pcVal[0]))
    {
      size_t uNeed = strlen(pcKey) + 1u + strlen(pcVal) + 1u;
      char *pcEntry = (char *)dm_malloc_tag(uNeed, DM_MEM_TAG_SCENARIO);
      if (NULL == pcEntry)
        continue;
      (void)snprintf(pcEntry, uNeed, "%s=%s", pcKey, pcVal);
      ppcOut[uCnt++] = pcEntry;
    }
  }
  ppcOut[uCnt] = NULL;
  dm_free_tag(pcVal);
  return uCnt;
}

void bf_remote__env_free_safe(dm_io char **ppcEnv, dm_in size_t uCount)
{
  size_t uI = 0u;

  if (NULL == ppcEnv)
    return;
  for (uI = 0u; uI < uCount; uI++)
  {
    if (NULL != ppcEnv[uI])
    {
      dm_free_tag(ppcEnv[uI]);
      ppcEnv[uI] = NULL;
    }
  }
}

typedef struct bf_remote_drain_ctx
{
  bool_t bTimedOut;
  bool_t bClosed;
} bf_remote_drain_ctx_st;

static void bf_remote__on_drain_tmo(dm_io dm_timer_st *pstT)
{
  bf_remote_drain_ctx_st *pstC = (NULL != pstT) ? (bf_remote_drain_ctx_st *)pstT->data : NULL;
  if (NULL != pstC)
    pstC->bTimedOut = DM_TRUE;
}

static void bf_remote__on_drain_close(dm_io dm_handle_st *pstH)
{
  bf_remote_drain_ctx_st *pstC = (NULL != pstH) ? (bf_remote_drain_ctx_st *)pstH->data : NULL;
  if (NULL != pstC)
    pstC->bClosed = DM_TRUE;
}

void bf_remote__sidecar_drain_shutdown(dm_in uint32 u32TimeoutMs)
{
  dm_loop_st *pstLoop = dm_default_loop();
  dm_timer_st stDl;
  bf_remote_drain_ctx_st stCtx;
  uint32 u32Spin = 0u;

  if ((DM_TRUE != bf_remote__sidecar_has_proc()) || (NULL == pstLoop))
    return;
  memset(&stCtx, 0, sizeof(stCtx));
  if (0 != dm_timer_init(pstLoop, &stDl))
    return;
  stDl.data = &stCtx;
  (void)dm_timer_start(&stDl, bf_remote__on_drain_tmo,
                       (u32TimeoutMs > 0u) ? (uint64)u32TimeoutMs : 500u, 0u);
  while ((DM_TRUE == bf_remote__sidecar_has_proc()) && (DM_TRUE != stCtx.bTimedOut))
  {
    if (0 == dm_run(pstLoop, DM_RUN_ONCE))
      break;
  }
  (void)dm_timer_stop(&stDl);
  dm_close((dm_handle_st *)&stDl, bf_remote__on_drain_close);
  for (u32Spin = 0u; (DM_TRUE != stCtx.bClosed) && (u32Spin < 16u); u32Spin++)
  {
    if (0 == dm_run(pstLoop, DM_RUN_NOWAIT))
      break;
  }
}

bool_t bf_svc_remote_sid_is_replayed(dm_in const char *pcSidHex)
{
  uint32 u32I = 0u;

  if ((NULL == pcSidHex) || ('\0' == pcSidHex[0]))
    return DM_FALSE;
  for (u32I = 0u; u32I < g_stRemoteMgr.u32ReplayCount; u32I++)
  {
    if (0 == strcmp(g_stRemoteMgr.aacReplaySids[u32I], pcSidHex))
      return DM_TRUE;
  }
  return DM_FALSE;
}

void bf_remote__replay_add(dm_in const char *pcSidHex)
{
  if ((NULL == pcSidHex) || ('\0' == pcSidHex[0]))
    return;
  bf_str_copy(g_stRemoteMgr.aacReplaySids[g_stRemoteMgr.u32ReplayHead], BF_REMOTE_SID_HEX_CAP,
              pcSidHex);
  g_stRemoteMgr.u32ReplayHead = (g_stRemoteMgr.u32ReplayHead + 1u) % BF_REMOTE_REPLAY_RING_CAP;
  if (g_stRemoteMgr.u32ReplayCount < BF_REMOTE_REPLAY_RING_CAP)
    g_stRemoteMgr.u32ReplayCount++;
}
