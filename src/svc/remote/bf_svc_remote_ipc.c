/**
 * @file    bf_svc_remote_ipc.c
 * @brief   BF-652 Afar_C 侧车 JSON-Line 编解码、Base64/Hex 与 TOOL_STATE 推送。
 */

#define DM_LOG_MOD "svc.remote.ipc"

#include "bf_svc_remote_priv.h"

#include <dm/codec.h>

#include <stdio.h>
#include <string.h>

static void bf_remote__jb_str(dm_io bf_jbuf_st *pstB, dm_in const char *pcKey,
                              dm_in const char *pcVal)
{
  (void)bf_jbuf_append_s(pstB, pcKey);
  (void)bf_jbuf_append_json_str(pstB, (NULL != pcVal) ? pcVal : "");
}
static void bf_remote__jb_u64(dm_io bf_jbuf_st *pstB, dm_in const char *pcKey, dm_in uint64 u64Val)
{
  (void)bf_jbuf_append_s(pstB, pcKey);
  (void)bf_jbuf_append_u64(pstB, u64Val);
}
static void bf_remote__jb_bool(dm_io bf_jbuf_st *pstB, dm_in const char *pcKey, dm_in bool_t bVal)
{
  (void)bf_jbuf_append_s(pstB, pcKey);
  (void)bf_jbuf_append_s(pstB, (DM_TRUE == bVal) ? "true" : "false");
}
static int bf_remote__send_jbuf(dm_io bf_jbuf_st *pstB, dm_in bool_t bSensitive)
{
  int iRc = bf_jbuf_append_c(pstB, '\n');
  if ((DM_OK == iRc) && (NULL != pstB->pcBuf) && (pstB->uLen > 0u))
    iRc = bf_remote__sidecar_send(pstB->pcBuf, pstB->uLen);
  if ((DM_TRUE == bSensitive) && (NULL != pstB->pcBuf) && (pstB->uCap > 0u))
    dm_crypto_zero(pstB->pcBuf, pstB->uCap);
  bf_jbuf_fini(pstB);
  return iRc;
}

void bf_remote__encode_hex(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcHexOut)
{
  if ((NULL == pcHexOut) || ((NULL == pu8In) && (uLen > 0u)))
  {
    return;
  }
  (void)dm_hex_encode(pu8In, uLen, pcHexOut, (uLen * 2u) + 1u, DM_HEX_FLAG_LOWER);
}

void bf_remote__encode_b64(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcB64Out)
{
  size_t uNeed = 0u;

  if ((NULL == pcB64Out) || ((NULL == pu8In) && (uLen > 0u)))
  {
    return;
  }
  uNeed = dm_base64_encode_size(uLen, DM_BASE64_FLAG_STANDARD);
  if (0u == uNeed)
  {
    return;
  }
  (void)dm_base64_encode(pu8In, uLen, pcB64Out, uNeed, DM_BASE64_FLAG_STANDARD);
}

int bf_remote__ipc_send_open(dm_in uint64 u64ReqID, dm_in const char *pcSidHex,
                             dm_in const char *pcMasterB64, dm_in const bf_remote_open_req_st *pstR)
{
  bf_jbuf_st stB;
  int iRc = bf_jbuf_init(&stB, 512u, DM_MEM_TAG_SCENARIO);

  if (DM_OK != iRc)
    return iRc;
  bf_remote__jb_u64(&stB, "{\"id\":", u64ReqID);
  bf_remote__jb_str(&stB, ",\"op\":\"open\",\"sid_hex\":", pcSidHex);
  bf_remote__jb_str(&stB, ",\"master_key_b64\":", pcMasterB64);
  bf_remote__jb_u64(&stB, ",\"display_id\":", pstR->u32DisplayID);
  bf_remote__jb_u64(&stB, ",\"max_w\":", pstR->u16MaxWidth);
  bf_remote__jb_u64(&stB, ",\"max_h\":", pstR->u16MaxHeight);
  bf_remote__jb_u64(&stB, ",\"fps\":", pstR->u16Fps);
  bf_remote__jb_bool(&stB, ",\"chroma444\":", pstR->bChroma444);
  bf_remote__jb_bool(&stB, ",\"no_cursor\":", pstR->bNoCursor);
  bf_remote__jb_bool(&stB, ",\"audio_down\":", pstR->bAudioDown);
  bf_remote__jb_bool(&stB, ",\"audio_up\":", pstR->bAudioUp);
  bf_remote__jb_str(&stB, ",\"input_mode\":", bf_svc_remote_input_mode_str(pstR->eInputMode));
  bf_remote__jb_str(&stB, ",\"view_profile\":", bf_svc_remote_view_profile_str(pstR->eViewProfile));
  bf_remote__jb_bool(&stB, ",\"clipboard_sync\":", pstR->bClipboardSync);
  if (DM_TRUE == pstR->bVirtualDisplay)
    bf_remote__jb_bool(&stB, ",\"virtual_display\":", DM_TRUE);
  if (pstR->u32ScreenW > 0u)
    bf_remote__jb_u64(&stB, ",\"screen_w\":", pstR->u32ScreenW);
  if (pstR->u32ScreenH > 0u)
    bf_remote__jb_u64(&stB, ",\"screen_h\":", pstR->u32ScreenH);
  if (pstR->dScale > 0.0)
  {
    char acSc[32];
    (void)snprintf(acSc, sizeof(acSc), ",\"scale\":%.2f", pstR->dScale);
    (void)bf_jbuf_append_s(&stB, acSc);
  }
  else if ('\0' != pstR->acScale[0])
    bf_remote__jb_str(&stB, ",\"scale\":", pstR->acScale);
  (void)bf_jbuf_append_c(&stB, '}');
  return bf_remote__send_jbuf(&stB, DM_TRUE);
}

int bf_remote__ipc_send_close(dm_in uint64 u64ReqID, dm_in const char *pcSidHex,
                              dm_in bool_t bSendBye, dm_in bool_t bReleaseMods,
                              dm_in const char *pcReason)
{
  bf_jbuf_st stB;
  int iRc = bf_jbuf_init(&stB, 256u, DM_MEM_TAG_SCENARIO);

  if (DM_OK != iRc)
    return iRc;
  bf_remote__jb_u64(&stB, "{\"id\":", u64ReqID);
  bf_remote__jb_str(&stB, ",\"op\":\"close\",\"sid_hex\":", pcSidHex);
  bf_remote__jb_bool(&stB, ",\"send_bye\":", bSendBye);
  bf_remote__jb_bool(&stB, ",\"release_modifiers\":", bReleaseMods);
  bf_remote__jb_str(&stB, ",\"reason\":", (NULL != pcReason) ? pcReason : "user_close");
  (void)bf_jbuf_append_c(&stB, '}');
  return bf_remote__send_jbuf(&stB, DM_FALSE);
}

int bf_remote__ipc_send_display_set(dm_in uint64 u64ReqID,
                                    dm_in const bf_remote_display_req_st *pstReq)
{
  bf_jbuf_st stB;
  int iRc = bf_jbuf_init(&stB, 256u, DM_MEM_TAG_SCENARIO);

  if (DM_OK != iRc)
    return iRc;
  bf_remote__jb_u64(&stB, "{\"id\":", u64ReqID);
  bf_remote__jb_str(&stB, ",\"op\":\"display_set\",\"sid_hex\":", pstReq->acSessionHex);
  bf_remote__jb_u64(&stB, ",\"display_id\":", pstReq->u32DisplayID);
  bf_remote__jb_u64(&stB, ",\"max_w\":", pstReq->u16MaxWidth);
  bf_remote__jb_u64(&stB, ",\"max_h\":", pstReq->u16MaxHeight);
  bf_remote__jb_u64(&stB, ",\"fps\":", pstReq->u16Fps);
  bf_remote__jb_bool(&stB, ",\"chroma444\":", pstReq->bChroma444);
  bf_remote__jb_bool(&stB, ",\"no_cursor\":", pstReq->bNoCursor);
  bf_remote__jb_bool(&stB, ",\"force_idr\":", pstReq->bForceIdr);
  if (DM_TRUE == pstReq->bHasViewProfile)
    bf_remote__jb_str(&stB,
                      ",\"view_profile\":", bf_svc_remote_view_profile_str(pstReq->eViewProfile));
  (void)bf_jbuf_append_c(&stB, '}');
  return bf_remote__send_jbuf(&stB, DM_FALSE);
}

int bf_remote__ipc_send_input_policy(dm_in uint64 u64ReqID,
                                     dm_in const bf_remote_input_policy_req_st *pstReq)
{
  bf_jbuf_st stB;
  int iRc = bf_jbuf_init(&stB, 256u, DM_MEM_TAG_SCENARIO);

  if (DM_OK != iRc)
    return iRc;
  bf_remote__jb_u64(&stB, "{\"id\":", u64ReqID);
  bf_remote__jb_str(&stB, ",\"op\":\"input_policy\",\"sid_hex\":", pstReq->acSessionHex);
  bf_remote__jb_str(&stB, ",\"input_mode\":", bf_svc_remote_input_mode_str(pstReq->eInputMode));
  bf_remote__jb_bool(&stB, ",\"audio_down\":", pstReq->bAudioDown);
  bf_remote__jb_bool(&stB, ",\"audio_up\":", pstReq->bAudioUp);
  bf_remote__jb_bool(&stB, ",\"release_modifiers\":", pstReq->bReleaseModifiers);
  if (DM_TRUE == pstReq->bHasClipboardSync)
    bf_remote__jb_bool(&stB, ",\"clipboard_sync\":", pstReq->bClipboardSync);
  (void)bf_jbuf_append_c(&stB, '}');
  return bf_remote__send_jbuf(&stB, DM_FALSE);
}

int bf_remote__ipc_send_enum_displays(dm_in uint64 u64ReqID)
{
  bf_jbuf_st stB;
  int iRc = bf_jbuf_init(&stB, 96u, DM_MEM_TAG_SCENARIO);

  if (DM_OK != iRc)
    return iRc;
  bf_remote__jb_u64(&stB, "{\"id\":", u64ReqID);
  (void)bf_jbuf_append_s(&stB, ",\"op\":\"enum_displays\"}");
  return bf_remote__send_jbuf(&stB, DM_FALSE);
}

int bf_remote__ipc_send_request_permissions(dm_in uint64 u64ReqID, dm_in const char *pcPerm)
{
  bf_jbuf_st stB;
  int iRc = bf_jbuf_init(&stB, 128u, DM_MEM_TAG_SCENARIO);

  if (DM_OK != iRc)
    return iRc;
  bf_remote__jb_u64(&stB, "{\"id\":", u64ReqID);
  bf_remote__jb_str(&stB, ",\"op\":\"request_permissions\",\"permission\":",
                    ((NULL != pcPerm) && ('\0' != pcPerm[0])) ? pcPerm : "accessibility");
  (void)bf_jbuf_append_c(&stB, '}');
  return bf_remote__send_jbuf(&stB, DM_FALSE);
}

static const char *bf_remote__dptr(dm_out char *pcBuf, dm_in size_t uCap, dm_in uint32 u32Idx,
                                   dm_in const char *pcFld)
{
  (void)snprintf(pcBuf, uCap, "/displays/%u/%s", (unsigned)u32Idx, pcFld);
  return pcBuf;
}

void bf_remote__parse_displays_arr(dm_in const dm_json_val_t *pstRoot,
                                   dm_out bf_remote_display_st *pastOut, dm_in uint32 u32Cap,
                                   dm_out uint32 *pu32CountOut)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  char acP[48];

  if (NULL != pu32CountOut)
    *pu32CountOut = 0u;
  if ((NULL == pstRoot) || (NULL == pastOut) || (0u == u32Cap))
    return;
  for (u32I = 0u; u32I < u32Cap; u32I++)
  {
    bf_remote_display_st *pstD = &pastOut[u32Cnt];
    uint32 u32Did =
        (uint32)dm_json_u64(pstRoot, bf_remote__dptr(acP, sizeof(acP), u32I, "display_id"), 0u);
    if (0u == u32Did)
      break;
    memset(pstD, 0, sizeof(*pstD));
    pstD->u32DisplayID = u32Did;
    bf_str_copy(pstD->acName, sizeof(pstD->acName),
                dm_json_str(pstRoot, bf_remote__dptr(acP, sizeof(acP), u32I, "name"), "Display"));
    pstD->u16Width =
        (uint16)dm_json_u64(pstRoot, bf_remote__dptr(acP, sizeof(acP), u32I, "width"), 1920u);
    pstD->u16Height =
        (uint16)dm_json_u64(pstRoot, bf_remote__dptr(acP, sizeof(acP), u32I, "height"), 1080u);
    pstD->dScale = dm_json_double(pstRoot, bf_remote__dptr(acP, sizeof(acP), u32I, "scale"), 1.0);
    pstD->bIsPrimary = dm_json_bool(pstRoot, bf_remote__dptr(acP, sizeof(acP), u32I, "is_primary"),
                                    (0u == u32Cnt) ? DM_TRUE : DM_FALSE);
    pstD->bIsVirtual =
        dm_json_bool(pstRoot, bf_remote__dptr(acP, sizeof(acP), u32I, "is_virtual"), DM_FALSE);
    pstD->i32OriginX =
        (int32)dm_json_int(pstRoot, bf_remote__dptr(acP, sizeof(acP), u32I, "origin_x"), 0);
    pstD->i32OriginY =
        (int32)dm_json_int(pstRoot, bf_remote__dptr(acP, sizeof(acP), u32I, "origin_y"), 0);
    {
      uint16 u16DefDpi = (uint16)((pstD->dScale > 0.1) ? (pstD->dScale * 96.0 + 0.5) : 96.0);
      uint16 u16Rot =
          (uint16)dm_json_u64(pstRoot, bf_remote__dptr(acP, sizeof(acP), u32I, "rotation"), 0u);
      pstD->u16Dpi = (uint16)dm_json_u64(pstRoot, bf_remote__dptr(acP, sizeof(acP), u32I, "dpi"),
                                         (uint64)u16DefDpi);
      pstD->u16RefreshHz =
          (uint16)dm_json_u64(pstRoot, bf_remote__dptr(acP, sizeof(acP), u32I, "refresh_hz"), 60u);
      pstD->u16Rotation = ((90u == u16Rot) || (180u == u16Rot) || (270u == u16Rot)) ? u16Rot : 0u;
    }
    u32Cnt++;
  }
  if (NULL != pu32CountOut)
    *pu32CountOut = u32Cnt;
}

void bf_remote__parse_caps(dm_in const dm_json_val_t *pstRoot, dm_io bf_remote_caps_st *pstCaps)
{
  const dm_json_val_t *pstObj = NULL;
  const dm_json_val_t *pstPermAx = NULL;
  const dm_json_val_t *pstPermSc = NULL;
  const dm_json_val_t *pstHintTop = NULL;
  const dm_json_val_t *pstHintSub = NULL;
  const char *pcOs = NULL;

  if ((NULL == pstRoot) || (NULL == pstCaps))
    return;
  pstObj = dm_json_obj_get(pstRoot, "capabilities");
  pstPermAx = dm_json_obj_get(pstRoot, "perm_ax");
  pstPermSc = dm_json_obj_get(pstRoot, "perm_sc");
  pstHintTop = dm_json_obj_get(pstRoot, "perm_hint");
  if ((NULL != pstObj) && (DM_JSON_OBJ == dm_json_val_type(pstObj)))
  {
    pstCaps->bHasCaps = DM_TRUE;
    pstCaps->acPermHint[0] = '\0';
    pstCaps->bAxTrusted = dm_json_bool(pstObj, "/ax_trusted", pstCaps->bAxTrusted);
    pstCaps->bScreenCapture = dm_json_bool(pstObj, "/screen_capture", pstCaps->bScreenCapture);
    pstCaps->bScreenLocked = dm_json_bool(pstObj, "/screen_locked", pstCaps->bScreenLocked);
    pstCaps->bNativeTouch = dm_json_bool(pstObj, "/native_touch", pstCaps->bNativeTouch);
    pstCaps->bVirtualDisplay = dm_json_bool(pstObj, "/virtual_display", pstCaps->bVirtualDisplay);
    pstCaps->bAudioUpAvail = dm_json_bool(pstObj, "/audio_up_available", pstCaps->bAudioUpAvail);
    pstCaps->bElevated = dm_json_bool(pstObj, "/elevated", pstCaps->bElevated);
    pcOs = dm_json_str(pstObj, "/host_os", "");
    if ('\0' != pcOs[0])
      bf_str_copy(pstCaps->acHostOs, sizeof(pstCaps->acHostOs), pcOs);
    pstHintSub = dm_json_obj_get(pstObj, "perm_hint");
  }
  if (NULL != pstPermAx)
  {
    pstCaps->bHasCaps = DM_TRUE;
    pstCaps->bAxTrusted = dm_json_bool(pstRoot, "/perm_ax", pstCaps->bAxTrusted);
  }
  if (NULL != pstPermSc)
  {
    pstCaps->bHasCaps = DM_TRUE;
    pstCaps->bScreenCapture = dm_json_bool(pstRoot, "/perm_sc", pstCaps->bScreenCapture);
  }
  if (NULL != pstHintTop)
    bf_str_copy(pstCaps->acPermHint, sizeof(pstCaps->acPermHint),
                dm_json_str(pstRoot, "/perm_hint", ""));
  else if (NULL != pstHintSub)
    bf_str_copy(pstCaps->acPermHint, sizeof(pstCaps->acPermHint),
                dm_json_str(pstObj, "/perm_hint", ""));
}

static int64 s_i64LastDiagWarnMs = 0;
static uint32 s_u32DiagSuppressed = 0u;

void bf_remote__diag_rl_reset(void)
{
  s_i64LastDiagWarnMs = 0;
  s_u32DiagSuppressed = 0u;
}

static void bf_remote__record_stderr(dm_in const char *pcLine, dm_in size_t uLen)
{
  size_t uCopy = 0u;
  uint32 u32Slot = 0u;
  int64 i64Now = 0;

  if ((NULL == pcLine) || (0u == uLen))
    return;
  uCopy = (uLen < (BF_REMOTE_STDERR_LINE_CAP - 1u)) ? uLen : (BF_REMOTE_STDERR_LINE_CAP - 1u);
  i64Now = bf_remote__now_ms();
  if ((0 == s_i64LastDiagWarnMs) || ((i64Now - s_i64LastDiagWarnMs) >= 60000LL))
  {
    DM_LOG_WARN("afar_host.stderr: %.*s (suppressed=%u)", (int)uCopy, pcLine,
                (unsigned)s_u32DiagSuppressed);
    s_i64LastDiagWarnMs = i64Now;
    s_u32DiagSuppressed = 0u;
  }
  else
    s_u32DiagSuppressed++;
  u32Slot = g_stRemoteMgr.u32StderrHead;
  memcpy(g_stRemoteMgr.aacStderrRing[u32Slot], pcLine, uCopy);
  g_stRemoteMgr.aacStderrRing[u32Slot][uCopy] = '\0';
  g_stRemoteMgr.u32StderrHead = (u32Slot + 1u) % BF_REMOTE_STDERR_RING_CAP;
  if (g_stRemoteMgr.u32StderrCount < BF_REMOTE_STDERR_RING_CAP)
    g_stRemoteMgr.u32StderrCount++;
}

void bf_remote__ipc_on_line(dm_in const char *pcLine, dm_in size_t uLen, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  uint64 u64ID = 0u;
  const char *pcEv = NULL;

  (void)pvUser;
  if ((NULL == pcLine) || (0u == uLen))
    return;
  if ('{' != pcLine[0])
  {
    bf_remote__record_stderr(pcLine, uLen);
    return;
  }
  pstDoc = dm_json_read(pcLine, uLen, 32768u, &iErr);
  if (NULL == pstDoc)
  {
    bf_remote__record_stderr(pcLine, uLen);
    return;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  u64ID = dm_json_u64(pstRoot, "/id", 0u);
  pcEv = dm_json_str(pstRoot, "/ev", "");
  if (u64ID > 0u)
    bf_remote__mgr_on_ipc_reply(u64ID, pstRoot);
  else if ('\0' != pcEv[0])
    bf_remote__mgr_on_sidecar_ev(pcEv, pstRoot);
  else
    bf_remote__record_stderr(pcLine, uLen);
  dm_json_doc_free(pstDoc);
}

void bf_remote__emit_state_event(dm_in const char *pcState, dm_in const char *pcReason)
{
  bf_jbuf_st stB;
  char acHostDev[64] = "";
  char acHostOs[24] = "";
  char aacAddrs[BF_REMOTE_HOST_ADDR_MAX][64];
  uint32 u32AddrCnt = 0u;

  if (NULL != g_stRemoteMgr.stHooks.pfGetHostMeta)
    g_stRemoteMgr.stHooks.pfGetHostMeta(acHostDev, sizeof(acHostDev), acHostOs, sizeof(acHostOs),
                                        aacAddrs, &u32AddrCnt);
  if (DM_OK != bf_jbuf_init(&stB, 320u, DM_MEM_TAG_SCENARIO))
    return;
  bf_remote__jb_str(&stB, "{\"kind\":\"remote_desk_state\",\"host_device_id\":", acHostDev);
  bf_remote__jb_str(&stB, ",\"session_id\":", g_stRemoteMgr.stSess.acSessionHex);
  bf_remote__jb_str(&stB, ",\"state\":", (NULL != pcState) ? pcState : "closed");
  bf_remote__jb_str(
      &stB, ",\"input_mode\":", bf_svc_remote_input_mode_str(g_stRemoteMgr.stSess.eInputMode));
  bf_remote__jb_str(&stB, ",\"viewer_device_id\":", g_stRemoteMgr.stSess.acViewerDevID);
  bf_remote__jb_str(&stB, ",\"viewer_name\":", g_stRemoteMgr.stSess.acViewerName);
  bf_remote__jb_str(&stB, ",\"reason\":", pcReason);
  (void)bf_jbuf_append_s(&stB, ",\"ts_ms\":");
  (void)bf_jbuf_append_i64(&stB, bf_remote__now_ms());
  (void)bf_jbuf_append_c(&stB, '}');
  if ((NULL != stB.pcBuf) && (stB.uLen > 0u))
    (void)push_emit(BF_REMOTE_TOPIC_TOOL_STATE, "remote_desk_state", stB.pcBuf, (uint32)stB.uLen);
  bf_jbuf_fini(&stB);
}

void bf_remote__fill_status(dm_in bool_t bIncludeDisplays, dm_out bf_remote_status_st *pstSt)
{
  char acPath[512];
  char acVer[32];
  char aacAddrs[BF_REMOTE_HOST_ADDR_MAX][64];
  uint32 u32AddrCnt = 0u;

  memset(pstSt, 0, sizeof(*pstSt));
  pstSt->bAllowDesktopTakeover = bf_remote__is_takeover_allowed();
  if (NULL != g_stRemoteMgr.stHooks.pfGetHostMeta)
    g_stRemoteMgr.stHooks.pfGetHostMeta(pstSt->acHostDevID, sizeof(pstSt->acHostDevID),
                                        pstSt->acHostOs, sizeof(pstSt->acHostOs), aacAddrs,
                                        &u32AddrCnt);
  pstSt->bSidecarAvailable =
      bf_remote__sidecar_resolve_bin(acPath, sizeof(acPath), acVer, sizeof(acVer));
  bf_str_copy(pstSt->acSidecarVersion, sizeof(pstSt->acSidecarVersion),
              ('\0' != acVer[0]) ? acVer : g_stRemoteMgr.acSidecarVer);
  bf_str_copy(pstSt->acSidecarState, sizeof(pstSt->acSidecarState),
              (DM_TRUE == bf_remote__sidecar_is_running()) ? "running"
                                                           : g_stRemoteMgr.acSidecarState);
  pstSt->stSession = g_stRemoteMgr.stSess;
  pstSt->stCaps = g_stRemoteMgr.stCaps;
  if ((DM_TRUE == bIncludeDisplays) && (g_stRemoteMgr.u32DisplayCount > 0u))
  {
    pstSt->u32DisplayCount = g_stRemoteMgr.u32DisplayCount;
    memcpy(pstSt->astDisplays, g_stRemoteMgr.astDisplays,
           sizeof(bf_remote_display_st) * g_stRemoteMgr.u32DisplayCount);
  }
  bf_str_copy(pstSt->acCuaBorderState, sizeof(pstSt->acCuaBorderState), "none");
  if (NULL != g_stRemoteMgr.stHooks.pfGetCuaStatus)
    g_stRemoteMgr.stHooks.pfGetCuaStatus(&pstSt->bCuaLeaseHeld, &pstSt->bCuaTakeoverPaused,
                                         pstSt->acCuaBorderState, sizeof(pstSt->acCuaBorderState),
                                         &pstSt->u32CuaPreemptCount);
}

static void bf_remote__lock_cua_exclusive(void)
{
  g_stRemoteMgr.bCuaLockedByRemote = DM_TRUE;
  /* R-5: 先驱动 CUA 人工抢占状态机，再置暂停标志避免短路跳过抢占计数 */
  if (NULL != g_stRemoteMgr.stHooks.pfOnCuaHumanInput)
    g_stRemoteMgr.stHooks.pfOnCuaHumanInput(bf_remote__now_ms(), "afar_remote_exclusive");
  if (NULL != g_stRemoteMgr.stHooks.pfSetCuaTakeoverPaused)
    g_stRemoteMgr.stHooks.pfSetCuaTakeoverPaused(DM_TRUE);
}

static void bf_remote__finish_open_reply(dm_io bf_remote_ipc_pend_st *pstP,
                                         dm_in const dm_json_val_t *pstRoot)
{
  bf_remote_open_res_st *pstR = &pstP->stOpenRes;
  bf_remote_session_view_st *pstS = &g_stRemoteMgr.stSess;

  pstR->u16VideoPort = (uint16)dm_json_u64(pstRoot, "/video_port", 0u);
  pstR->u16InputPort = (uint16)dm_json_u64(pstRoot, "/input_port", 0u);
  pstR->u16AudioPort = (uint16)dm_json_u64(pstRoot, "/audio_port", 0u);
  pstR->bAudioDown = dm_json_bool(pstRoot, "/audio_down", pstS->bAudioDown);
  pstR->bAudioUpAvail = dm_json_bool(pstRoot, "/audio_up_available", DM_FALSE);
  bf_str_copy(pstR->acAudioErr, sizeof(pstR->acAudioErr), dm_json_str(pstRoot, "/audio_err", ""));
  pstR->u32DisplayID = (uint32)dm_json_u64(pstRoot, "/display_id", 1u);
  pstR->u16Width = (uint16)dm_json_u64(pstRoot, "/width", pstS->u16Width);
  pstR->u16Height = (uint16)dm_json_u64(pstRoot, "/height", pstS->u16Height);
  pstR->u16Fps = (uint16)dm_json_u64(pstRoot, "/fps", pstS->u16Fps);
  pstR->bChroma444 = dm_json_bool(pstRoot, "/chroma444", pstR->bChroma444);
  pstR->bNoCursor = dm_json_bool(pstRoot, "/no_cursor", pstR->bNoCursor);
  bf_remote__parse_caps(pstRoot, &g_stRemoteMgr.stCaps);
  pstR->stCaps = g_stRemoteMgr.stCaps;
  bf_remote__parse_displays_arr(pstRoot, pstR->astDisplays, BF_REMOTE_DISPLAY_MAX,
                                &pstR->u32DisplayCount);
  g_stRemoteMgr.u32DisplayCount = pstR->u32DisplayCount;
  if (pstR->u32DisplayCount > 0u)
    memcpy(g_stRemoteMgr.astDisplays, pstR->astDisplays,
           sizeof(bf_remote_display_st) * pstR->u32DisplayCount);
  pstS->eState = BF_REMOTE_ST_WAIT_HANDSHAKE;
  pstS->u32DisplayID = pstR->u32DisplayID;
  pstS->u16Width = pstR->u16Width;
  pstS->u16Height = pstR->u16Height;
  pstS->u16Fps = pstR->u16Fps;
  pstS->bChroma444 = pstR->bChroma444;
  pstS->bNoCursor = pstR->bNoCursor;
  pstS->u16VideoPort = pstR->u16VideoPort;
  pstS->u16InputPort = pstR->u16InputPort;
  pstS->u16AudioPort = pstR->u16AudioPort;
  pstS->bAudioDown = pstR->bAudioDown;
  pstR->eViewProfile = pstS->eViewProfile;
  pstR->bClipboardSync = pstS->bClipboardSync;
  memset(&pstR->stRelay, 0, sizeof(pstR->stRelay));
  if ((NULL != g_stRemoteMgr.stHooks.pfHasSyncPeer) &&
      (DM_TRUE == g_stRemoteMgr.stHooks.pfHasSyncPeer(pstS->acViewerDevID)))
  {
    pstR->eTransportMode = BF_REMOTE_TR_HYBRID;
    pstR->stRelay.bAvailable = DM_TRUE;
    bf_str_copy(pstR->stRelay.acKind, sizeof(pstR->stRelay.acKind), "sync_chan4");
    bf_str_copy(pstR->stRelay.acPeerID, sizeof(pstR->stRelay.acPeerID),
                ('\0' != pstR->acHostDevID[0]) ? pstR->acHostDevID : pstS->acViewerDevID);
    pstR->stRelay.u32MaxKbps = BF_REMOTE_RELAY_BW_LIMIT_KBPS;
    (void)bf_svc_remote_relay_start(pstS->acViewerDevID, pstR->u16VideoPort, pstR->u16InputPort,
                                    pstR->u16AudioPort, BF_REMOTE_RELAY_BW_LIMIT_KBPS);
  }
  else
  {
    pstR->eTransportMode = BF_REMOTE_TR_DIRECT_UDP;
  }
  pstS->eTransportMode = pstR->eTransportMode;
  pstS->stRelay = pstR->stRelay;
  if (BF_REMOTE_IN_HUMAN_EXCLUSIVE == pstS->eInputMode)
    bf_remote__lock_cua_exclusive();
  bf_str_copy(pstR->acCuaBorderState, sizeof(pstR->acCuaBorderState), "none");
  if (NULL != g_stRemoteMgr.stHooks.pfGetCuaStatus)
  {
    bool_t bL = DM_FALSE;
    bool_t bP = DM_FALSE;
    uint32 u32C = 0u;
    g_stRemoteMgr.stHooks.pfGetCuaStatus(&bL, &bP, pstR->acCuaBorderState,
                                         sizeof(pstR->acCuaBorderState), &u32C);
  }
  bf_remote__emit_state_event("wait_handshake", "session_opened");
  if (NULL != pstP->pfOpen)
    pstP->pfOpen(DM_OK, pstR, pstP->pvUser);
  dm_crypto_zero(pstR->acMasterKeyB64, sizeof(pstR->acMasterKeyB64));
}

void bf_remote__mgr_on_ipc_reply(dm_in uint64 u64ReqID, dm_in const dm_json_val_t *pstRoot)
{
  bf_remote_ipc_pend_st stP;
  bf_remote_session_view_st *pstS = &g_stRemoteMgr.stSess;
  bf_remote_view_profile_et eNewProf = BF_REMOTE_PROFILE_FULL;
  bool_t bHasProf = DM_FALSE;
  int iErrCode = (int)dm_json_int(pstRoot, "/error_code", DM_IO);

  if ((BF_REMOTE_IPC_PEND_NONE == g_stRemoteMgr.stPend.u8Kind) ||
      (g_stRemoteMgr.stPend.u64ReqID != u64ReqID))
    return;
  if (DM_TRUE != dm_json_bool(pstRoot, "/ok", DM_FALSE))
  {
    bf_remote__complete_pend_err((DM_OK != iErrCode) ? iErrCode : DM_IO);
    return;
  }
  stP = g_stRemoteMgr.stPend;
  bHasProf = bf_svc_remote_take_pending_view_profile(&eNewProf);
  bf_remote__reset_pend();

  if (BF_REMOTE_IPC_PEND_OPEN == stP.u8Kind)
    bf_remote__finish_open_reply(&stP, pstRoot);
  else if (BF_REMOTE_IPC_PEND_CLOSE == stP.u8Kind)
  {
    bf_remote__clear_session("closed", "user_close");
    if (NULL != stP.pfClose)
      stP.pfClose(DM_OK, stP.acCloseSid, stP.i64CloseDurationMs, stP.pvUser);
  }
  else if (BF_REMOTE_IPC_PEND_DISPLAY == stP.u8Kind)
  {
    pstS->u32DisplayID = (uint32)dm_json_u64(pstRoot, "/display_id", pstS->u32DisplayID);
    pstS->u16Width = (uint16)dm_json_u64(pstRoot, "/width", pstS->u16Width);
    pstS->u16Height = (uint16)dm_json_u64(pstRoot, "/height", pstS->u16Height);
    pstS->u16Fps = (uint16)dm_json_u64(pstRoot, "/fps", pstS->u16Fps);
    pstS->bChroma444 = dm_json_bool(pstRoot, "/chroma444", stP.stPendingDisplay.bChroma444);
    pstS->bNoCursor = dm_json_bool(pstRoot, "/no_cursor", stP.stPendingDisplay.bNoCursor);
    if (DM_TRUE == bHasProf)
      pstS->eViewProfile = eNewProf;
    pstS->u32DisplayRevision++;
    if (NULL != stP.pfView)
      stP.pfView(DM_OK, pstS, stP.pvUser);
  }
  else if (BF_REMOTE_IPC_PEND_POLICY == stP.u8Kind)
  {
    pstS->eInputMode = stP.stPendingPolicy.eInputMode;
    pstS->bAudioDown = dm_json_bool(pstRoot, "/audio_down", stP.stPendingPolicy.bAudioDown);
    pstS->bAudioUp = dm_json_bool(pstRoot, "/audio_up", stP.stPendingPolicy.bAudioUp);
    if (DM_TRUE == stP.stPendingPolicy.bHasClipboardSync)
      pstS->bClipboardSync = stP.stPendingPolicy.bClipboardSync;
    if (DM_TRUE == stP.bPendingTakeoverLock)
      bf_remote__lock_cua_exclusive();
    else
      bf_remote__release_cua_lock_if_owned();
    bf_remote__emit_state_event("input_policy_changed",
                                bf_svc_remote_input_mode_str(pstS->eInputMode));
    if (NULL != stP.pfView)
      stP.pfView(DM_OK, pstS, stP.pvUser);
  }
  else if ((BF_REMOTE_IPC_PEND_STATUS == stP.u8Kind) ||
           (BF_REMOTE_IPC_PEND_REQ_PERMS == stP.u8Kind))
  {
    bf_remote_status_st stSt;
    if (NULL != dm_json_obj_get(pstRoot, "displays"))
      bf_remote__parse_displays_arr(pstRoot, g_stRemoteMgr.astDisplays, BF_REMOTE_DISPLAY_MAX,
                                    &g_stRemoteMgr.u32DisplayCount);
    bf_remote__parse_caps(pstRoot, &g_stRemoteMgr.stCaps);
    bf_remote__fill_status(DM_TRUE, &stSt);
    if (NULL != stP.pfStatus)
      stP.pfStatus(DM_OK, &stSt, stP.pvUser);
  }
}

void bf_remote__mgr_on_sidecar_ev(dm_in const char *pcEv, dm_in const dm_json_val_t *pstRoot)
{
  const char *pcSid = dm_json_str(pstRoot, "/sid_hex", "");
  int64 i64Now = bf_remote__now_ms();

  if (0 == strcmp(pcEv, "diag_log"))
  {
    const char *pcMsg = dm_json_str(pstRoot, "/msg", "");
    if ('\0' != pcMsg[0])
      bf_remote__record_stderr(pcMsg, strlen(pcMsg));
    return;
  }
  if ((DM_TRUE != g_stRemoteMgr.stSess.bActive) ||
      (('\0' != pcSid[0]) && (0 != strcmp(pcSid, g_stRemoteMgr.stSess.acSessionHex))))
    return;
  if (0 == strcmp(pcEv, "handshake_ok"))
  {
    g_stRemoteMgr.stSess.eState = BF_REMOTE_ST_STREAMING;
    g_stRemoteMgr.i64TicketExpiresAtMs = 0;
    g_stRemoteMgr.i64LastStreamActivityMs = i64Now;
    bf_remote__emit_state_event("streaming", "handshake_ok");
  }
  else if (0 == strcmp(pcEv, "input_active"))
  {
    g_stRemoteMgr.stSess.i64LastInputAtMs = dm_json_int(pstRoot, "/ts_ms", i64Now);
    g_stRemoteMgr.i64LastStreamActivityMs = i64Now;
    if ((BF_REMOTE_IN_VIEW_ONLY != g_stRemoteMgr.stSess.eInputMode) &&
        (NULL != g_stRemoteMgr.stHooks.pfOnCuaHumanInput))
      g_stRemoteMgr.stHooks.pfOnCuaHumanInput(i64Now, "afar_remote");
  }
  else if (0 == strcmp(pcEv, "stats"))
  {
    const dm_json_val_t *pstDiag = dm_json_obj_get(pstRoot, "input_diag");
    g_stRemoteMgr.stSess.u32RttMs = (uint32)dm_json_u64(pstRoot, "/rtt_ms", 0u);
    g_stRemoteMgr.stSess.u32LossPermille = (uint32)dm_json_u64(pstRoot, "/loss_permille", 0u);
    if ((NULL != pstDiag) && (DM_JSON_OBJ == dm_json_val_type(pstDiag)))
    {
      bf_remote_input_diag_st *pstD = &g_stRemoteMgr.stSess.stInputDiag;
      pstD->u64UdpRx = dm_json_u64(pstDiag, "/udp_rx", pstD->u64UdpRx);
      pstD->u64DispatchEv = dm_json_u64(pstDiag, "/dispatch_ev", pstD->u64DispatchEv);
      pstD->u64InjectFail = dm_json_u64(pstDiag, "/inject_fail", pstD->u64InjectFail);
      pstD->u64MouseEv = dm_json_u64(pstDiag, "/mouse_ev", pstD->u64MouseEv);
      pstD->u64KeyEv = dm_json_u64(pstDiag, "/key_ev", pstD->u64KeyEv);
      pstD->u64TouchEv = dm_json_u64(pstDiag, "/touch_ev", pstD->u64TouchEv);
    }
    g_stRemoteMgr.i64LastStreamActivityMs = i64Now;
  }
  else if (0 == strcmp(pcEv, "closed"))
    bf_remote__clear_session("closed", dm_json_str(pstRoot, "/reason", "sidecar_closed"));
}
