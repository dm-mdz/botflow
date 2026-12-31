import { describe, expect, it, vi } from 'vitest';
import {
  BF_AFAR_VIEWER_UNAVAILABLE,
  calibrateRemoteTicketTiming,
  DM_FRAME_F_SENSITIVE,
  extractRemoteDeskCapabilities,
  normalizeBareHostAddrs,
  RemoteDeskBridge,
  resolveDefaultRemoteOpenParams,
  resolveRemotePermBanner,
  type DevRemoteSessionOpenReq,
  type RemoteDeskRpcCallDescriptor,
} from '../index';

const BASE_OPEN_REQ: DevRemoteSessionOpenReq = {
  target_device_id: 'mac-mini-01',
  viewer_device_id: 'win-desk-01',
  viewer_name: 'PowerPC',
  viewer_form_factor: 'desktop',
  display_id: 1,
  max_width: 1280,
  max_height: 720,
  fps: 30,
  chroma444: false,
  no_cursor: false,
  audio_down: false,
  audio_up: false,
  input_mode: 'shared_yield',
  force_takeover: false,
  view_profile: 'mini',
  clipboard_sync: false,
};

describe('BF-823 W1-Core: Afar_C 6436..6440 Types, Bare-IP Normalization & Bridge', () => {
  it('normalizes bare IPv4/IPv6 host_addrs, strips :port, deprioritizes loopback, and preserves loopback-only lists', () => {
    expect(
      normalizeBareHostAddrs(['127.0.0.1:41688', '192.168.50.7:41688', '192.168.50.7', '[2001:db8::9]:41688', '']),
    ).toEqual(['192.168.50.7', '2001:db8::9']);
    expect(normalizeBareHostAddrs(['127.0.0.1:41688', '[::1]:41688'])).toEqual(['127.0.0.1', '::1']);
    expect(normalizeBareHostAddrs([])).toEqual([]);
  });

  it('forwards additive 6436 view_profile/clipboard_sync, preserves multi-monitor displays[], normalizes host_addrs & wipes master_key_b64', async () => {
    const calls: RemoteDeskRpcCallDescriptor[] = [];
    const openNative = vi.fn().mockResolvedValue({ ok: true });
    const bridge = new RemoteDeskBridge({
      isControlOnly: () => false,
      getNativeHandle: () => ({
        openSession: openNative,
        updateBounds: vi.fn().mockResolvedValue(undefined),
        setInputMode: vi.fn().mockResolvedValue({ ok: true }),
        setAudio: vi.fn().mockResolvedValue({ ok: true }),
        sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
        closeSession: vi.fn().mockResolvedValue({ ok: true }),
      }),
      invokeRpc: async (desc) => {
        calls.push(desc);
        return {
          ok: true,
          session_id: 'af6_sess_01',
          host_device_id: 'mac-mini-01',
          host_os: 'darwin',
          protocol: 'af_direct_proto_v6',
          cipher: 'chacha20-poly1305',
          hkdf: 'hkdf-sha256',
          master_key_b64: 'RAW_SECRET_KEY_MUST_BE_WIPED',
          ticket_expires_at_ms: Date.now() + 60_000,
          host_addrs: ['127.0.0.1:41688', '192.168.50.7:41688'],
          video_port: 51200,
          input_port: 51201,
          audio_port: 51202,
          audio_down: false,
          audio_up_available: true,
          display_id: 1,
          width: 1280,
          height: 720,
          fps: 30,
          chroma444: false,
          no_cursor: false,
          input_mode: 'shared_yield',
          view_profile: 'mini',
          clipboard_sync: false,
          transport_mode: 'hybrid',
          relay: { kind: 'sync_chan4', peer_id: 'mac-mini-01', max_kbps: 4000 },
          displays: [
            { display_id: 1, name: 'Studio', width: 2560, height: 1440, is_primary: true, scale: 2, origin_x: 0, origin_y: 0, dpi: 218, refresh_hz: 60, rotation: 0 },
            { display_id: 2, name: 'Side', width: 1080, height: 1920, is_primary: false, scale: 1, origin_x: 2560, origin_y: 0, dpi: 110, refresh_hz: 120, rotation: 90 },
          ],
        } as never;
      },
    });

    const { session, nativeResult } = await bridge.openSessionAndAttach(BASE_OPEN_REQ, { x: 100, y: 80, width: 960, height: 540 });
    expect(nativeResult.ok).toBe(true);
    expect(calls[0]?.linkId).toBe(6436);
    expect(calls[0]?.frameFlags).toBe(DM_FRAME_F_SENSITIVE);
    expect(calls[0]?.params.view_profile).toBe('mini');
    expect(calls[0]?.params.clipboard_sync).toBe(false);
    expect('master_key_b64' in session).toBe(false);
    expect(session.host_addrs).toEqual(['192.168.50.7']);
    expect(session.transport_mode).toBe('hybrid');
    expect(session.displays[1]).toMatchObject({ origin_x: 2560, origin_y: 0, dpi: 110, refresh_hz: 120, rotation: 90 });
    expect(openNative.mock.calls[0]?.[0]?.hostAddrs).toEqual(['192.168.50.7']);
  });

  it('switches mini_centered <-> fullscreen keeping identical session_id + force_idr via 6438 & 6439 (0 reconnects)', async () => {
    const calls: RemoteDeskRpcCallDescriptor[] = [];
    const setPres = vi.fn().mockResolvedValue({ ok: true });
    const updateBounds = vi.fn().mockResolvedValue(undefined);
    const bridge = new RemoteDeskBridge({
      isControlOnly: () => false,
      getNativeHandle: () => ({
        openSession: vi.fn().mockResolvedValue({ ok: true }),
        updateBounds,
        setInputMode: vi.fn().mockResolvedValue({ ok: true }),
        setAudio: vi.fn().mockResolvedValue({ ok: true }),
        sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
        closeSession: vi.fn().mockResolvedValue({ ok: true }),
        setPresentationMode: setPres,
      }),
      invokeRpc: async (desc) => {
        calls.push(desc);
        return { ok: true, session_id: String(desc.params.session_id ?? ''), revision: 2 } as never;
      },
    });

    const res = await bridge.switchPresentationMode({
      target_device_id: 'mac-mini-01',
      session_id: 'af6_sess_01',
      presentation: 'fullscreen',
      display_id: 1,
      max_width: 2560,
      max_height: 1440,
      clipboard_sync: true,
      rect: { x: 0, y: 0, width: 2560, height: 1440 },
    });
    expect(res.ok).toBe(true);
    expect(res.session_id).toBe('af6_sess_01');
    expect(res.view_profile).toBe('full');
    expect(setPres).toHaveBeenCalledWith('fullscreen');
    expect(updateBounds).toHaveBeenCalledWith({ x: 0, y: 0, width: 2560, height: 1440 });
    expect(calls.map((c) => c.linkId)).toEqual([6438, 6439]);
    expect(calls[0]?.params).toMatchObject({ session_id: 'af6_sess_01', view_profile: 'full', fps: 60, force_idr: true });
    expect(calls[1]?.params).toMatchObject({ session_id: 'af6_sess_01', input_mode: 'human_exclusive', audio_down: true, clipboard_sync: true });
  });

  it('fails closed with BF_AFAR_VIEWER_UNAVAILABLE (0 CUA fallback) when native viewer is absent & keeps 6412 policy rules', async () => {
    const invoke = vi.fn().mockResolvedValue({ ok: true, allow_desktop_takeover: true });
    const bridge = new RemoteDeskBridge({ isControlOnly: () => false, invokeRpc: invoke, getNativeHandle: () => undefined });

    const opened = await bridge.openSessionAndAttach(BASE_OPEN_REQ, { x: 0, y: 0, width: 640, height: 360 });
    expect(opened.nativeResult).toMatchObject({ ok: false, error: BF_AFAR_VIEWER_UNAVAILABLE, errorCode: BF_AFAR_VIEWER_UNAVAILABLE });
    expect(invoke).not.toHaveBeenCalled();

    const switched = await bridge.switchPresentationMode({
      target_device_id: 'mac-mini-01', session_id: 'af6_sess_01', presentation: 'fullscreen', display_id: 1, max_width: 1920, max_height: 1080,
    });
    expect(switched).toMatchObject({ ok: false, error: BF_AFAR_VIEWER_UNAVAILABLE, errorCode: BF_AFAR_VIEWER_UNAVAILABLE });

    // 6412 policy preserved: desktop can get & set; mobile is read-only
    await bridge.getRemoteControlPolicy('mac-mini-01');
    await bridge.setRemoteControlPolicy({ allow_desktop_takeover: true });
    expect(invoke.mock.calls.map((c) => c[0].linkId)).toEqual([6412, 6412]);
    const mobBridge = new RemoteDeskBridge({ isControlOnly: () => true, invokeRpc: invoke, getNativeHandle: () => undefined });
    await expect(mobBridge.setRemoteControlPolicy({ allow_desktop_takeover: false })).rejects.toThrow('MOBILE_POLICY_SET_FORBIDDEN');
  });

  it('BF-1114: calibrates ticketExpiresAtMs into client local clock and emits bounded ticketTtlMs (1000..60000ms) under +/- skew', async () => {
    const fixedNow = 1_760_000_000_000;
    const pos = calibrateRemoteTicketTiming(fixedNow + 240_000 + 20_000, {
      getHostClockOffsetMs: () => 240_000,
      nowMs: () => fixedNow,
    });
    expect(pos).toEqual({ ticketExpiresAtMs: fixedNow + 20_000, ticketTtlMs: 20_000 });

    const neg = calibrateRemoteTicketTiming(fixedNow - 240_000 + 45_000, {
      convertHostTsToLocalMs: (ts) => ts + 240_000,
      nowMs: () => fixedNow,
    });
    expect(neg).toEqual({ ticketExpiresAtMs: fixedNow + 45_000, ticketTtlMs: 45_000 });

    expect(calibrateRemoteTicketTiming(fixedNow + 100, { nowMs: () => fixedNow }).ticketTtlMs).toBe(1_000);
    expect(calibrateRemoteTicketTiming(fixedNow + 900_000, { nowMs: () => fixedNow }).ticketTtlMs).toBe(60_000);

    const openNative = vi.fn().mockResolvedValue({ ok: true });
    const bridge = new RemoteDeskBridge({
      isControlOnly: () => true,
      getHostClockOffsetMs: () => -300_000,
      nowMs: () => fixedNow,
      getNativeHandle: () => ({
        openSession: openNative,
        updateBounds: vi.fn().mockResolvedValue(undefined),
        setInputMode: vi.fn().mockResolvedValue({ ok: true }),
        setAudio: vi.fn().mockResolvedValue({ ok: true }),
        sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
        closeSession: vi.fn().mockResolvedValue({ ok: true }),
      }),
      invokeRpc: async () => ({
        ok: true, session_id: 'af6_skew', host_device_id: 'mac-mini-01', host_os: 'darwin',
        protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256',
        master_key_b64: 'K', ticket_expires_at_ms: (fixedNow - 300_000) + 28_000,
        host_addrs: ['192.168.50.7'], video_port: 51200, input_port: 51201, audio_port: 51202,
        audio_down: false, audio_up_available: false, display_id: 1, width: 1280, height: 720,
        fps: 30, chroma444: false, no_cursor: false, input_mode: 'shared_yield', displays: [],
      }) as never,
    });
    await bridge.openSessionAndAttach(BASE_OPEN_REQ, { x: 0, y: 0, width: 640, height: 360 });
    expect(openNative.mock.calls[0]?.[0]?.ticketExpiresAtMs).toBe(fixedNow + 28_000);
    expect(openNative.mock.calls[0]?.[0]?.ticketTtlMs).toBe(28_000);
  });

  it('BF-1121: zero-strip ticket propagation, 6436/6440 capabilities & permission actions, and full-res modal defaults', async () => {
    const calls: RemoteDeskRpcCallDescriptor[] = [];
    const openNative = vi.fn().mockResolvedValue({ ok: true, modalPresentation: true, presentation: 'fullscreen', viewProfile: 'full' });
    const bridge = new RemoteDeskBridge({
      isControlOnly: () => true,
      getNativeHandle: () => ({
        openSession: openNative,
        updateBounds: vi.fn().mockResolvedValue(undefined),
        setInputMode: vi.fn().mockResolvedValue({ ok: true }),
        setAudio: vi.fn().mockResolvedValue({ ok: true }),
        sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
        closeSession: vi.fn().mockResolvedValue({ ok: true }),
      }),
      invokeRpc: async (desc) => {
        calls.push(desc);
        if (desc.linkId === 6440) {
          return {
            ok: true, host_device_id: 'mac-mini-01', host_os: 'darwin', allow_desktop_takeover: true,
            perm_ax: false, perm_sc: true, perm_hint: 'macos_accessibility_required',
            capabilities: { ax_trusted: false, screen_capture: true, screen_locked: false, native_touch: false, virtual_display: true, audio_up_available: true, host_os: 'darwin' },
          } as never;
        }
        return {
          ok: true, session_id: 'af6_bf1121', host_device_id: 'mac-mini-01', host_os: 'darwin',
          protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256',
          master_key_b64: 'SECRET_BF1121', ticket_expires_at_ms: Date.now() + 30_000,
          host_addrs: ['192.168.50.7:41688'], video_port: 51200, input_port: 51201, audio_port: 51202,
          audio_down: true, audio_up_available: true, display_id: 2, width: 2560, height: 1440, fps: 60,
          chroma444: true, no_cursor: true, input_mode: 'human_exclusive', view_profile: 'full',
          clipboard_sync: true, transport_mode: 'hybrid',
          relay: { kind: 'sync_chan4', peer_id: 'mac-mini-01', max_kbps: 4000 },
          displays: [{ display_id: 2, name: 'Studio', width: 2560, height: 1440, is_primary: true, refresh_hz: 120, is_virtual: false }],
          capabilities: { ax_trusted: false, screen_capture: true, screen_locked: false, native_touch: false, virtual_display: true, audio_up_available: true, host_os: 'darwin' },
          perm_ax: false, perm_sc: true, perm_hint: 'macos_accessibility_required',
        } as never;
      },
    });

    const openDefaults = resolveDefaultRemoteOpenParams({
      isModalNativeHost: true,
      viewerFormFactor: 'phone',
      displays: [{ display_id: 2, name: 'Studio', width: 2560, height: 1440, is_primary: true, refresh_hz: 120 }],
    });
    expect(openDefaults).toEqual({
      presentation: 'fullscreen', viewProfile: 'full', displayId: 2, maxWidth: 2560, maxHeight: 1440, fps: 120, noCursor: true,
    });

    const { session, nativeResult } = await bridge.openSessionAndAttach(
      { ...BASE_OPEN_REQ, view_profile: 'full', no_cursor: true },
      { x: 0, y: 0, width: 390, height: 844 },
      { hostName: 'Mac Mini Studio', presentation: 'fullscreen', skipClipboardSync: false, locale: 'en' },
    );
    expect(nativeResult).toMatchObject({ ok: true, modalPresentation: true, presentation: 'fullscreen', viewProfile: 'full' });
    const sentTicket = openNative.mock.calls[0]?.[0];
    expect(sentTicket).toMatchObject({
      hostOs: 'darwin', hostDeviceId: 'mac-mini-01', hostName: 'Mac Mini Studio', deviceName: 'Mac Mini Studio',
      displayId: 2, chroma444: true, noCursor: true, audioUpAvailable: true, audioUp: false,
      nativeTouch: false, supportsVirtualDisplay: true, hybridRelay: true, locale: 'en', useChineseUI: false,
      presentation: 'fullscreen', viewProfile: 'full',
      capabilities: expect.objectContaining({ ax_trusted: false, native_touch: false, virtual_display: true }),
    });
    expect(typeof sentTicket.ticketTtlMs).toBe('number');
    expect(sentTicket.displays).toHaveLength(1);

    const caps = extractRemoteDeskCapabilities(session);
    expect(caps.axBlocked).toBe(true);
    expect(caps.isMacHost).toBe(true);
    expect(caps.nativeTouch).toBe(false);
    expect(resolveRemotePermBanner(caps)).toMatchObject({ visible: true, permission: 'accessibility' });

    const st = await bridge.getStatus({ target_device_id: 'mac-mini-01', include_displays: false, request_permissions: true, permission: 'accessibility' });
    expect(st.perm_ax).toBe(false);
    expect(calls[1]?.params).toMatchObject({ target_device_id: 'mac-mini-01', request_permissions: true, permission: 'accessibility' });
  });
});
