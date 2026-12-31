/**
 * @file    bf_rpc_dispatch_remote_desk.c
 * @brief   BF-652 Afar_C 远程桌面控制面 RPC 分发器（6436..6440 dev.remote.*）。
 */

#define DM_LOG_MOD "api.rpc.remote"

#include "bf_rpc_priv.h"
#include "svc/remote/bf_svc_remote.h"

#include <dm/crypto.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

_Static_assert(BF_REMOTE_TOPIC_TOOL_STATE == BF_TOPIC_TOOL_STATE,
               "BF_REMOTE_TOPIC_TOOL_STATE must equal BF_TOPIC_TOOL_STATE (11u)");

typedef struct bf__rdesk_cb_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  char acSessionHex[BF_REMOTE_SID_HEX_CAP];
} bf__rdesk_cb_ctx_st;

static void bf__rdesk_append_caps(dm_io bf_jbuf_st *pstB, dm_in const bf_remote_caps_st *pstC)
{
  if ((NULL == pstC) || (DM_TRUE != pstC->bHasCaps))
  {
    bf__jbuf_append(pstB, ",\"capabilities\":null");
    return;
  }
  bf__jbuf_append(pstB, ",\"capabilities\":{");
  bf__jbuf_kv_bool(pstB, DM_FALSE, "ax_trusted", pstC->bAxTrusted);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "screen_capture", pstC->bScreenCapture);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "screen_locked", pstC->bScreenLocked);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "native_touch", pstC->bNativeTouch);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "virtual_display", pstC->bVirtualDisplay);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "audio_up_available", pstC->bAudioUpAvail);
  bf__jbuf_kv_str(pstB, DM_TRUE, "host_os", pstC->acHostOs);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "elevated", pstC->bElevated);
  bf__jbuf_append(pstB, "}");
  bf__jbuf_kv_bool(pstB, DM_TRUE, "perm_ax", pstC->bAxTrusted);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "perm_sc", pstC->bScreenCapture);
  bf__jbuf_kv_str(pstB, DM_TRUE, "perm_hint", pstC->acPermHint);
}

static void bf__rdesk_append_displays(dm_io bf_jbuf_st *pstB,
                                      dm_in const bf_remote_display_st *pastD,
                                      dm_in uint32 u32Count)
{
  uint32 u32I = 0u;
  char acScale[24];

  bf__jbuf_append(pstB, "[");
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    const bf_remote_display_st *pstD = &pastD[u32I];
    (void)snprintf(acScale, sizeof(acScale), "%.2f", pstD->dScale);
    if (u32I > 0u)
      bf__jbuf_append(pstB, ",");
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_u64(pstB, DM_FALSE, "display_id", pstD->u32DisplayID);
    bf__jbuf_kv_str(pstB, DM_TRUE, "name", pstD->acName);
    bf__jbuf_kv_u64(pstB, DM_TRUE, "width", pstD->u16Width);
    bf__jbuf_kv_u64(pstB, DM_TRUE, "height", pstD->u16Height);
    bf__jbuf_kv_raw(pstB, DM_TRUE, "scale", acScale);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "is_primary", pstD->bIsPrimary);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "is_virtual", pstD->bIsVirtual);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "origin_x", (int64)pstD->i32OriginX);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "origin_y", (int64)pstD->i32OriginY);
    bf__jbuf_kv_u64(pstB, DM_TRUE, "dpi", pstD->u16Dpi);
    bf__jbuf_kv_u64(pstB, DM_TRUE, "refresh_hz", pstD->u16RefreshHz);
    bf__jbuf_kv_u64(pstB, DM_TRUE, "rotation", pstD->u16Rotation);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "]");
}

static void bf__rdesk_append_relay(dm_io bf_jbuf_st *pstB,
                                   dm_in const bf_remote_relay_meta_st *pstR)
{
  if ((NULL == pstR) || (DM_TRUE != pstR->bAvailable))
  {
    bf__jbuf_append(pstB, ",\"relay\":null");
    return;
  }
  bf__jbuf_append(pstB, ",\"relay\":{");
  bf__jbuf_kv_str(pstB, DM_FALSE, "kind", pstR->acKind);
  bf__jbuf_kv_str(pstB, DM_TRUE, "peer_id", pstR->acPeerID);
  bf__jbuf_kv_u64(pstB, DM_TRUE, "max_kbps", pstR->u32MaxKbps);
  bf__jbuf_append(pstB, "}");
}

static void bf__rdesk_fail_ctx(dm_io bf__rdesk_cb_ctx_st *pstC, dm_in int iRc,
                               dm_in const char *pcMsg)
{
  bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, (DM_OK != iRc) ? iRc : DM_IO, pcMsg);
  dm_free_tag(pstC);
}

static void bf__rdesk_on_open_done(dm_in int iRc, dm_in const bf_remote_open_res_st *pstRes,
                                   dm_io void *pvUser)
{
  bf__rdesk_cb_ctx_st *pstC = (bf__rdesk_cb_ctx_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;

  if (NULL == pstC)
    return;
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    char acStderr[BF_REMOTE_STDERR_LINE_CAP];
    if (DM_TRUE == bf_svc_remote_last_stderr(acStderr, sizeof(acStderr)))
      DM_LOG_WARN("remote open failed rc=%d last_stderr=%s", iRc, acStderr);
    bf__rdesk_fail_ctx(pstC, iRc, "remote session open failed");
    return;
  }
  bf__jbuf_init(&stB, 1024u);
  bf__jbuf_append(&stB, "{\"ok\":true,\"protocol\":\"af_direct_proto_v6\","
                        "\"cipher\":\"chacha20-poly1305\",\"hkdf\":\"hkdf-sha256\"");
  bf__jbuf_kv_str(&stB, DM_TRUE, "session_id", pstRes->acSessionHex);
  bf__jbuf_kv_str(&stB, DM_TRUE, "host_device_id", pstRes->acHostDevID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "host_os", pstRes->acHostOs);
  bf__jbuf_kv_str(&stB, DM_TRUE, "master_key_b64", pstRes->acMasterKeyB64);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "ticket_expires_at_ms", pstRes->i64TicketExpiresAtMs);
  bf__jbuf_append(&stB, ",\"host_addrs\":[");
  for (u32I = 0u; u32I < pstRes->u32HostAddrCount; u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append(&stB, ",");
    (void)bf_jbuf_append_json_str(&stB, pstRes->aacHostAddrs[u32I]);
  }
  bf__jbuf_append(&stB, "]");
  bf__jbuf_kv_u64(&stB, DM_TRUE, "video_port", pstRes->u16VideoPort);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "input_port", pstRes->u16InputPort);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "audio_port", pstRes->u16AudioPort);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "audio_down", pstRes->bAudioDown);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "audio_up_available", pstRes->bAudioUpAvail);
  bf__jbuf_kv_str(&stB, DM_TRUE, "audio_err", pstRes->acAudioErr);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "display_id", pstRes->u32DisplayID);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "width", pstRes->u16Width);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "height", pstRes->u16Height);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "fps", pstRes->u16Fps);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "chroma444", pstRes->bChroma444);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "no_cursor", pstRes->bNoCursor);
  bf__jbuf_kv_str(&stB, DM_TRUE, "input_mode", bf_svc_remote_input_mode_str(pstRes->eInputMode));
  bf__jbuf_kv_str(&stB, DM_TRUE, "view_profile",
                  bf_svc_remote_view_profile_str(pstRes->eViewProfile));
  bf__jbuf_kv_bool(&stB, DM_TRUE, "clipboard_sync", pstRes->bClipboardSync);
  bf__jbuf_kv_str(&stB, DM_TRUE, "transport_mode",
                  bf_svc_remote_transport_mode_str(pstRes->eTransportMode));
  bf__rdesk_append_relay(&stB, &pstRes->stRelay);
  bf__jbuf_append(&stB, ",\"displays\":");
  bf__rdesk_append_displays(&stB, pstRes->astDisplays, pstRes->u32DisplayCount);
  bf__rdesk_append_caps(&stB, &pstRes->stCaps);
  bf__jbuf_kv_str(&stB, DM_TRUE, "cua_border_state", pstRes->acCuaBorderState);
  bf__jbuf_append(&stB, "}");
  if ((DM_TRUE != stB.bOom) && (NULL != pstC->pfDone))
    pstC->pfDone(DM_OK, (NULL != stB.pcBuf) ? stB.pcBuf : "{}", stB.uLen, pstC->pvUser);
  if ((NULL != stB.pcBuf) && (stB.uCap > 0u))
    dm_crypto_zero(stB.pcBuf, stB.uCap);
  if (DM_TRUE == stB.bOom)
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, DM_ALLOC, "oom");
  bf__jbuf_fini(&stB);
  dm_free_tag(pstC);
}

static void bf__rdesk_on_close_done(dm_in int iRc, dm_in const char *pcResolvedSid,
                                    dm_in int64 i64DurMs, dm_io void *pvUser)
{
  bf__rdesk_cb_ctx_st *pstC = (bf__rdesk_cb_ctx_st *)pvUser;
  const char *pcSidOut = NULL;
  bf_jbuf_st stB;
  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    bf__rdesk_fail_ctx(pstC, iRc, "remote session close failed");
    return;
  }
  pcSidOut =
      ((NULL != pcResolvedSid) && ('\0' != pcResolvedSid[0])) ? pcResolvedSid : pstC->acSessionHex;
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{\"ok\":true,\"closed\":true");
  bf__jbuf_kv_str(&stB, DM_TRUE, "session_id", pcSidOut);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "duration_ms", i64DurMs);
  bf__jbuf_append(&stB, ",\"cua_takeover_paused\":false}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  dm_free_tag(pstC);
}

static void bf__rdesk_on_display_done(dm_in int iRc, dm_in const bf_remote_session_view_st *pstV,
                                      dm_io void *pvUser)
{
  bf__rdesk_cb_ctx_st *pstC = (bf__rdesk_cb_ctx_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstC)
    return;
  if ((DM_OK != iRc) || (NULL == pstV))
  {
    bf__rdesk_fail_ctx(pstC, iRc, "remote display set failed");
    return;
  }
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{\"ok\":true");
  bf__jbuf_kv_str(&stB, DM_TRUE, "session_id", pstV->acSessionHex);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "display_id", pstV->u32DisplayID);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "width", pstV->u16Width);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "height", pstV->u16Height);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "fps", pstV->u16Fps);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "chroma444", pstV->bChroma444);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "no_cursor", pstV->bNoCursor);
  bf__jbuf_kv_str(&stB, DM_TRUE, "view_profile",
                  bf_svc_remote_view_profile_str(pstV->eViewProfile));
  bf__jbuf_kv_u64(&stB, DM_TRUE, "revision", pstV->u32DisplayRevision);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  dm_free_tag(pstC);
}

static void bf__rdesk_on_policy_done(dm_in int iRc, dm_in const bf_remote_session_view_st *pstV,
                                     dm_io void *pvUser)
{
  bf__rdesk_cb_ctx_st *pstC = (bf__rdesk_cb_ctx_st *)pvUser;
  bf_jbuf_st stB;
  bool_t bLease = DM_FALSE, bPaused = DM_FALSE;
  uint32 u32Preempt = 0u;
  char acBorder[24] = "none";
  if (NULL == pstC)
    return;
  if ((DM_OK != iRc) || (NULL == pstV))
  {
    bf__rdesk_fail_ctx(pstC, iRc, "remote input policy set failed");
    return;
  }
  bf_svc_remote_get_cua_status(&bLease, &bPaused, acBorder, sizeof(acBorder), &u32Preempt);
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{\"ok\":true");
  bf__jbuf_kv_str(&stB, DM_TRUE, "session_id", pstV->acSessionHex);
  bf__jbuf_kv_str(&stB, DM_TRUE, "input_mode", bf_svc_remote_input_mode_str(pstV->eInputMode));
  bf__jbuf_kv_bool(&stB, DM_TRUE, "audio_down", pstV->bAudioDown);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "audio_up", pstV->bAudioUp);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "clipboard_sync", pstV->bClipboardSync);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "cua_takeover_paused", bPaused);
  bf__jbuf_kv_str(&stB, DM_TRUE, "cua_border_state", acBorder);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  dm_free_tag(pstC);
}

static void bf__rdesk_on_status_done(dm_in int iRc, dm_in const bf_remote_status_st *pstSt,
                                     dm_io void *pvUser)
{
  bf__rdesk_cb_ctx_st *pstC = (bf__rdesk_cb_ctx_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstC)
    return;
  if ((DM_OK != iRc) || (NULL == pstSt))
  {
    bf__rdesk_fail_ctx(pstC, iRc, "remote status failed");
    return;
  }
  bf__jbuf_init(&stB, 1024u);
  bf__jbuf_append(&stB, "{\"ok\":true");
  bf__jbuf_kv_str(&stB, DM_TRUE, "host_device_id", pstSt->acHostDevID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "host_os", pstSt->acHostOs);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "allow_desktop_takeover", pstSt->bAllowDesktopTakeover);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "sidecar_available", pstSt->bSidecarAvailable);
  bf__jbuf_kv_str(&stB, DM_TRUE, "sidecar_version", pstSt->acSidecarVersion);
  bf__jbuf_kv_str(&stB, DM_TRUE, "sidecar_state", pstSt->acSidecarState);
  if (DM_TRUE == pstSt->stSession.bActive)
  {
    const bf_remote_session_view_st *pstV = &pstSt->stSession;
    bf__jbuf_append(&stB, ",\"active_session\":{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "session_id", pstV->acSessionHex);
    bf__jbuf_kv_str(&stB, DM_TRUE, "state", bf_svc_remote_state_str(pstV->eState));
    bf__jbuf_kv_str(&stB, DM_TRUE, "viewer_device_id", pstV->acViewerDevID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "viewer_name", pstV->acViewerName);
    bf__jbuf_kv_str(&stB, DM_TRUE, "viewer_form_factor", pstV->acViewerForm);
    bf__jbuf_kv_str(&stB, DM_TRUE, "input_mode", bf_svc_remote_input_mode_str(pstV->eInputMode));
    bf__jbuf_kv_str(&stB, DM_TRUE, "view_profile",
                    bf_svc_remote_view_profile_str(pstV->eViewProfile));
    bf__jbuf_kv_bool(&stB, DM_TRUE, "clipboard_sync", pstV->bClipboardSync);
    bf__jbuf_kv_str(&stB, DM_TRUE, "transport_mode",
                    bf_svc_remote_transport_mode_str(pstV->eTransportMode));
    bf__rdesk_append_relay(&stB, &pstV->stRelay);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "display_id", pstV->u32DisplayID);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "width", pstV->u16Width);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "height", pstV->u16Height);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "fps", pstV->u16Fps);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "chroma444", pstV->bChroma444);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "no_cursor", pstV->bNoCursor);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "video_port", pstV->u16VideoPort);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "input_port", pstV->u16InputPort);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "audio_port", pstV->u16AudioPort);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "audio_down", pstV->bAudioDown);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "audio_up", pstV->bAudioUp);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "started_at_ms", pstV->i64StartedAtMs);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "last_input_at_ms", pstV->i64LastInputAtMs);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "rtt_ms", pstV->u32RttMs);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "loss_permille", pstV->u32LossPermille);
    bf__jbuf_append(&stB, ",\"input_diag\":{");
    bf__jbuf_kv_u64(&stB, DM_FALSE, "udp_rx", pstV->stInputDiag.u64UdpRx);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "dispatch_ev", pstV->stInputDiag.u64DispatchEv);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "inject_fail", pstV->stInputDiag.u64InjectFail);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "mouse_ev", pstV->stInputDiag.u64MouseEv);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "key_ev", pstV->stInputDiag.u64KeyEv);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "touch_ev", pstV->stInputDiag.u64TouchEv);
    bf__jbuf_append(&stB, "}}");
  }
  else
    bf__jbuf_append(&stB, ",\"active_session\":null");
  bf__jbuf_append(&stB, ",\"displays\":");
  bf__rdesk_append_displays(&stB, pstSt->astDisplays, pstSt->u32DisplayCount);
  bf__rdesk_append_caps(&stB, &pstSt->stCaps);
  bf__jbuf_append(&stB, ",\"cua\":{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "lease_held", pstSt->bCuaLeaseHeld);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "takeover_paused", pstSt->bCuaTakeoverPaused);
  bf__jbuf_kv_str(&stB, DM_TRUE, "border_state", pstSt->acCuaBorderState);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "preempt_count", pstSt->u32CuaPreemptCount);
  bf__jbuf_append(&stB, "}}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  dm_free_tag(pstC);
}

static void bf__rdesk_parse_scale(dm_in const dm_json_val_t *pstRoot,
                                  dm_io bf_remote_open_req_st *pstReq)
{
  const dm_json_val_t *pstSc = dm_json_obj_get(pstRoot, "scale");
  double dSc = 0.0;
  int64 i64Sc = 0;

  if (NULL == pstSc)
    return;
  if ((DM_TRUE == dm_json_val_double(pstSc, &dSc)) && (dSc >= 0.1) && (dSc <= 8.0))
    pstReq->dScale = dSc;
  else if ((DM_TRUE == dm_json_val_int(pstSc, &i64Sc)) && (i64Sc >= 1) && (i64Sc <= 8))
    pstReq->dScale = (double)i64Sc;
  else if (DM_JSON_STR == dm_json_val_type(pstSc))
    bf_str_copy(pstReq->acScale, sizeof(pstReq->acScale), dm_json_str(pstRoot, "/scale", ""));
}

static int bf__rdesk_handle_local(dm_in uint32 u32Role, dm_in bool_t bIsOpen,
                                  dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                  dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__rdesk_cb_ctx_st *pstC =
      (bf__rdesk_cb_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  int iRc = DM_UNSUPPORTED;

  if (NULL == pstC)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  if (DM_TRUE == bIsOpen)
  {
    bf_remote_open_req_st stReq;
    const char *pcProf = dm_json_str(pstRoot, "/view_profile", "full");
    bool_t bProfileOk = DM_FALSE;
    memset(&stReq, 0, sizeof(stReq));
    stReq.u32CallerRole = u32Role;
    bf_str_copy(stReq.acViewerDevID, sizeof(stReq.acViewerDevID),
                dm_json_str(pstRoot, "/viewer_device_id", ""));
    bf_str_copy(stReq.acViewerName, sizeof(stReq.acViewerName),
                dm_json_str(pstRoot, "/viewer_name", ""));
    bf_str_copy(stReq.acViewerForm, sizeof(stReq.acViewerForm),
                dm_json_str(pstRoot, "/viewer_form_factor", "desktop"));
    bProfileOk = bf_svc_remote_view_profile_parse(pcProf, &stReq.eViewProfile);
    stReq.u32DisplayID = (uint32)dm_json_u64(pstRoot, "/display_id", 0u);
    stReq.u16MaxWidth = (uint16)dm_json_u64(
        pstRoot, "/max_width", (BF_REMOTE_PROFILE_MINI == stReq.eViewProfile) ? 1280u : 1920u);
    stReq.u16MaxHeight = (uint16)dm_json_u64(
        pstRoot, "/max_height", (BF_REMOTE_PROFILE_MINI == stReq.eViewProfile) ? 720u : 1080u);
    stReq.u16Fps = (uint16)dm_json_u64(pstRoot, "/fps",
                                       (BF_REMOTE_PROFILE_MINI == stReq.eViewProfile) ? 30u : 60u);
    stReq.bChroma444 = dm_json_bool(pstRoot, "/chroma444", DM_FALSE);
    stReq.bNoCursor = dm_json_bool(pstRoot, "/no_cursor", DM_TRUE);
    stReq.bAudioDown =
        dm_json_bool(pstRoot, "/audio_down",
                     (BF_REMOTE_PROFILE_MINI == stReq.eViewProfile) ? DM_FALSE : DM_TRUE);
    stReq.bAudioUp = dm_json_bool(pstRoot, "/audio_up", DM_FALSE);
    stReq.bClipboardSync = dm_json_bool(pstRoot, "/clipboard_sync", DM_FALSE);
    stReq.bForceTakeover = dm_json_bool(pstRoot, "/force_takeover", DM_FALSE);
    stReq.bVirtualDisplay = dm_json_bool(pstRoot, "/virtual_display", DM_FALSE);
    stReq.u32ScreenW = (uint32)dm_json_u64(pstRoot, "/screen_w", 0u);
    stReq.u32ScreenH = (uint32)dm_json_u64(pstRoot, "/screen_h", 0u);
    bf__rdesk_parse_scale(pstRoot, &stReq);
    iRc = ((DM_TRUE == bProfileOk) &&
           (DM_TRUE == bf_svc_remote_input_mode_parse(
                           dm_json_str(pstRoot, "/input_mode", "shared_yield"), &stReq.eInputMode)))
              ? bf_svc_remote_open_async(&stReq, bf__rdesk_on_open_done, pstC)
              : DM_INVALID;
  }
  else if (BF_RPC_DEV_REMOTE_SESSION_CLOSE == u32LinkID)
  {
    const char *pcSid = dm_json_str(pstRoot, "/session_id", "");
    bf_str_copy(pstC->acSessionHex, sizeof(pstC->acSessionHex), pcSid);
    iRc = bf_svc_remote_close_async(u32Role, pcSid, dm_json_str(pstRoot, "/viewer_device_id", ""),
                                    dm_json_str(pstRoot, "/reason", "user_close"),
                                    bf__rdesk_on_close_done, pstC);
  }
  else if (BF_RPC_DEV_REMOTE_DISPLAY_SET == u32LinkID)
  {
    bf_remote_display_req_st stD;
    const char *pcProf = dm_json_str(pstRoot, "/view_profile", NULL);
    bool_t bProfileOk = DM_TRUE;
    memset(&stD, 0, sizeof(stD));
    bf_str_copy(stD.acSessionHex, sizeof(stD.acSessionHex),
                dm_json_str(pstRoot, "/session_id", ""));
    if (NULL != pcProf)
    {
      stD.bHasViewProfile = DM_TRUE;
      bProfileOk = bf_svc_remote_view_profile_parse(pcProf, &stD.eViewProfile);
    }
    stD.u32DisplayID = (uint32)dm_json_u64(pstRoot, "/display_id", 1u);
    stD.u16MaxWidth = (uint16)dm_json_u64(
        pstRoot, "/max_width",
        ((DM_TRUE == stD.bHasViewProfile) && (BF_REMOTE_PROFILE_MINI == stD.eViewProfile)) ? 1280u
                                                                                           : 1920u);
    stD.u16MaxHeight = (uint16)dm_json_u64(
        pstRoot, "/max_height",
        ((DM_TRUE == stD.bHasViewProfile) && (BF_REMOTE_PROFILE_MINI == stD.eViewProfile)) ? 720u
                                                                                           : 1080u);
    stD.u16Fps = (uint16)dm_json_u64(
        pstRoot, "/fps",
        ((DM_TRUE == stD.bHasViewProfile) && (BF_REMOTE_PROFILE_MINI == stD.eViewProfile)) ? 30u
                                                                                           : 60u);
    stD.bChroma444 = dm_json_bool(pstRoot, "/chroma444", DM_FALSE);
    if (NULL != dm_json_obj_get(pstRoot, "no_cursor"))
    {
      stD.bHasNoCursor = DM_TRUE;
      stD.bNoCursor = dm_json_bool(pstRoot, "/no_cursor", DM_TRUE);
    }
    stD.bForceIdr = dm_json_bool(pstRoot, "/force_idr", DM_FALSE);
    iRc = (DM_TRUE == bProfileOk)
              ? bf_svc_remote_display_set_async(&stD, bf__rdesk_on_display_done, pstC)
              : DM_INVALID;
  }
  else if (BF_RPC_DEV_REMOTE_INPUT_POLICY == u32LinkID)
  {
    bf_remote_input_policy_req_st stP;
    bool_t bClipT = dm_json_bool(pstRoot, "/clipboard_sync", DM_TRUE);
    bool_t bClipF = dm_json_bool(pstRoot, "/clipboard_sync", DM_FALSE);
    memset(&stP, 0, sizeof(stP));
    bf_str_copy(stP.acSessionHex, sizeof(stP.acSessionHex),
                dm_json_str(pstRoot, "/session_id", ""));
    stP.bAudioDown = dm_json_bool(pstRoot, "/audio_down", DM_TRUE);
    stP.bAudioUp = dm_json_bool(pstRoot, "/audio_up", DM_FALSE);
    stP.bReleaseModifiers = dm_json_bool(pstRoot, "/release_modifiers", DM_FALSE);
    if (bClipT == bClipF)
    {
      stP.bHasClipboardSync = DM_TRUE;
      stP.bClipboardSync = bClipF;
    }
    iRc = (DM_TRUE == bf_svc_remote_input_mode_parse(
                          dm_json_str(pstRoot, "/input_mode", "shared_yield"), &stP.eInputMode))
              ? bf_svc_remote_input_policy_set_async(&stP, bf__rdesk_on_policy_done, pstC)
              : DM_INVALID;
  }
  else if (BF_RPC_DEV_REMOTE_STATUS == u32LinkID)
  {
    if (DM_TRUE == dm_json_bool(pstRoot, "/request_permissions", DM_FALSE))
    {
      if (0u == (u32Role & (DM_ROLE_UI | DM_ROLE_SHELL | DM_ROLE_CLI)))
        iRc = DM_PERM;
      else
        iRc = bf_svc_remote_request_permissions_async(
            dm_json_str(pstRoot, "/permission", "accessibility"), bf__rdesk_on_status_done, pstC);
    }
    else
      iRc = bf_svc_remote_status_get_async(dm_json_bool(pstRoot, "/include_displays", DM_TRUE),
                                           bf__rdesk_on_status_done, pstC);
  }
  if (DM_OK != iRc)
    bf__rdesk_fail_ctx(pstC, iRc, "remote desk rpc failed");
  return iRc;
}

int bf__rpc_dispatch_remote_desk(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                                 dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcSrc = ((NULL != pcReqJson) && (uReqLen > 0u)) ? pcReqJson : "{}";
  size_t uSrcLen = ((NULL != pcReqJson) && (uReqLen > 0u)) ? uReqLen : 2u;
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  bool_t bIsOpen = (BF_RPC_DEV_REMOTE_SESSION_OPEN == u32LinkID) ? DM_TRUE : DM_FALSE;
  int iRc = DM_OK;

  if (DM_TRUE == bIsOpen)
  {
    if (0u == (u8Flags & (uint8)DM_FRAME_F_SENSITIVE))
    {
      bf__rpc_emit_err(pfDone, pvUser, BF_SEC_E_SENSITIVE_REQUIRED, "0x04 sensitive flag required");
      return BF_SEC_E_SENSITIVE_REQUIRED;
    }
    pstDoc = dm_json_read_sensitive(pcSrc, uSrcLen, 4096u, &iErr);
  }
  else
    pstDoc = dm_json_read(pcSrc, uSrcLen, 4096u, &iErr);
  if (NULL == pstDoc)
  {
    int iOut = (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
    bf__rpc_emit_err(pfDone, pvUser, iOut, "invalid json");
    return iOut;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  if (DM_TRUE != bf__rpc_try_proxy_remote_desk(u32Role, u8Flags, u32LinkID, pcSrc, uSrcLen, pstRoot,
                                               pfDone, pvUser, &iRc))
    iRc = bf__rdesk_handle_local(u32Role, bIsOpen, u32LinkID, pstRoot, pfDone, pvUser);
  dm_json_doc_free(pstDoc);
  return iRc;
}
