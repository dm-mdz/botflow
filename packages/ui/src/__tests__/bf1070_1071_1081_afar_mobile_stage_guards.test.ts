// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import { BF_AFAR_VIEWER_UNAVAILABLE, remoteDeskStore, type NativeRemoteDeskMetrics } from '../bindings/remote_desk.svelte';
import { secondClock } from '../bindings/second_clock.svelte';
import AfarRemoteHost from '../components/workbench/workbench/AfarRemoteHost.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const CJK_RE = /[\u4e00-\u9fff]/;

const DISPLAYS = [
  {
    display_id: 1,
    name: 'Main 4K',
    width: 2560,
    height: 1440,
    is_primary: true,
    origin_x: 0,
    origin_y: 0,
    dpi: 144,
    refresh_hz: 60,
    rotation: 0 as const,
  },
];

function createAfarTestRig(opts?: {
  setPresentationModeImpl?: (mode: 'mini_centered' | 'fullscreen') => Promise<{ ok: boolean; error?: string; errorCode?: string }>;
  closeSessionImpl?: (reason: string) => Promise<{ ok: boolean }>;
  sendReleaseAllImpl?: () => Promise<{ ok: boolean }>;
  closeRpcThrows?: boolean;
  closeRpcHangs?: boolean;
}) {
  let emitMetrics: ((m: NativeRemoteDeskMetrics) => void) | null = null;
  const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
  const decoder = new TextDecoder();
  const nativeMock = {
    openSession: vi.fn().mockResolvedValue({ ok: true }),
    updateBounds: vi.fn().mockResolvedValue(undefined),
    setPresentationMode: vi.fn(opts?.setPresentationModeImpl ?? (async () => ({ ok: true }))),
    setInputMode: vi.fn().mockResolvedValue({ ok: true }),
    setAudio: vi.fn().mockResolvedValue({ ok: true }),
    sendReleaseAll: vi.fn(opts?.sendReleaseAllImpl ?? (async () => ({ ok: true }))),
    closeSession: vi.fn(opts?.closeSessionImpl ?? (async () => ({ ok: true }))),
    onMetrics: vi.fn((cb: (m: NativeRemoteDeskMetrics) => void) => {
      emitMetrics = cb;
      return () => { emitMetrics = null; };
    }),
  };
  mockHostBridge({ nativeRemoteDesk: nativeMock });
  mockRpcTransport(async (req) => {
    const body = req.bodyBytes.length > 0 ? (JSON.parse(decoder.decode(req.bodyBytes)) as { params?: Record<string, unknown> }) : {};
    rpcCalls.push({ method: req.method, params: body.params ?? {} });
    if (req.method === 'dev.remote.status') {
      return { ok: true, result: { ok: true, host_device_id: 'dev-mac', allow_desktop_takeover: true, displays: DISPLAYS } };
    }
    if (req.method === 'dev.remote_control.policy') {
      return { ok: true, result: { ok: true, allow_desktop_takeover: true } };
    }
    if (req.method === 'dev.remote.session.open') {
      return {
        ok: true,
        result: {
          ok: true,
          session_id: 'sess_wave2_c4',
          host_device_id: 'dev-mac',
          host_os: 'darwin',
          protocol: 'af_direct_proto_v6',
          cipher: 'chacha20-poly1305',
          hkdf: 'hkdf-sha256',
          master_key_b64: 'KEY_OK',
          ticket_expires_at_ms: Date.now() + 60_000,
          host_addrs: ['192.168.50.7'],
          video_port: 51200,
          input_port: 51201,
          audio_port: 51202,
          audio_down: true,
          audio_up_available: false,
          display_id: 1,
          width: 1280,
          height: 720,
          fps: 30,
          chroma444: false,
          no_cursor: false,
          input_mode: 'human_exclusive',
          displays: DISPLAYS,
          view_profile: 'mini',
          clipboard_sync: true,
          transport_mode: 'direct_udp',
        },
      };
    }
    if (req.method === 'dev.remote.session.close' && opts?.closeRpcHangs) {
      return new Promise<never>(() => {});
    }
    if (req.method === 'dev.remote.session.close' && opts?.closeRpcThrows) {
      throw new Error('NETWORK_OFFLINE');
    }
    return { ok: true, result: { ok: true, session_id: 'sess_wave2_c4', closed: true } };
  });
  return {
    nativeMock,
    rpcCalls,
    emitLiveFrame() {
      emitMetrics?.({
        decodeFps: 60,
        rttMs: 7,
        packetLossPct: 0,
        connectedAddr: '192.168.50.7:51200',
        audioActive: true,
      });
    },
  };
}

describe('Wave2-C4 (BF-1070 / BF-1071 / BF-1081 / QA R2 P2): Afar Stage-1/2 Mobile Guards & HUD Alignment', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    remoteDeskStore.reset();
    mockHostBridge(null);
    delete document.documentElement.dataset.afarNativeVideo;
    delete document.documentElement.dataset.afarNativeLive;
  });

  afterEach(() => {
    cleanup();
    prefsStore.setLang('zh-CN');
    remoteDeskStore.reset();
    mockHostBridge(null);
    mockRpcTransport(null);
    delete document.documentElement.dataset.afarNativeVideo;
    delete document.documentElement.dataset.afarNativeLive;
    vi.restoreAllMocks();
  });

  it('QA R2 P2 & QA R1 P0-2 (R1230-005340): onNativeClosed resets to idle without reconnect banner for user/user_close/USER_CLOSE/user_closed/empty reasons, and preserves reconnect banner while closing server session for fatal reasons', async () => {
    const rig = createAfarTestRig();
    const view = render(AfarRemoteHost);

    for (const userReason of ['user', 'user_close', 'USER_CLOSE', 'user_closed', '']) {
      rig.rpcCalls.length = 0;
      await remoteDeskStore.openAfarRemoteDesk({
        targetDeviceId: 'dev-mac',
        hostDeviceName: 'Mac Mini',
        viewerDeviceId: 'dev-ohos',
        viewerName: 'OHOS',
        viewerFormFactor: 'phone',
        presentation: 'mini_centered',
      });
      await tick();
      window.dispatchEvent(
        new CustomEvent('bf-remote-desk-closed', {
          detail: userReason ? { reason: userReason } : {},
        }),
      );
      await waitFor(() => {
        expect(remoteDeskStore.state.transport).toBe('idle');
        expect(screen.queryByTestId('afar-state-overlay')).toBeNull();
        expect(rig.rpcCalls.some((c) => c.method === 'dev.remote.session.close')).toBe(true);
      });
    }

    for (const fatalReason of ['network_lost', 'host_closed', 'auth_failed']) {
      rig.rpcCalls.length = 0;
      await remoteDeskStore.openAfarRemoteDesk({
        targetDeviceId: 'dev-mac',
        hostDeviceName: 'Mac Mini',
        viewerDeviceId: 'dev-android',
        viewerName: 'Android',
        viewerFormFactor: 'phone',
        presentation: 'mini_centered',
      });
      await tick();
      window.dispatchEvent(
        new CustomEvent('bf-remote-desk-closed', {
          detail: { reason: fatalReason, sessionId: 'sess_wave2_c4' },
        }),
      );
      await waitFor(() => {
        expect(
          rig.rpcCalls.some((c) => c.method === 'dev.remote.session.close' && c.params.reason === fatalReason),
        ).toBe(true);
      });
      await tick();
      expect(remoteDeskStore.state.transport).not.toBe('idle');
      expect(remoteDeskStore.state.afarSessionId).toBeNull();
      const overlay = screen.getByTestId('afar-state-overlay');
      expect(overlay.getAttribute('data-phase')).toBe('reconnecting');
      expect(overlay.getAttribute('data-error-code')).toBe(fatalReason);
      expect(screen.getByTestId('afar-overlay-reconnect-btn')).toBeTruthy();
      expect(screen.getByTestId('afar-overlay-close-btn')).toBeTruthy();

      // User can still Close cleanly from the preserved reconnect overlay
      await fireEvent.click(screen.getByTestId('afar-overlay-close-btn'));
      await waitFor(() => expect(remoteDeskStore.state.transport).toBe('idle'));
    }

    view.unmount();
  });

  it('QA R1 P0-2 (R1230-005340): iOS/Android/OHOS native Exit ("user_close" & "USER_CLOSE") fires RPC 6432 + silent idle reset (0 reconnect banner), while "network_lost" preserves reconnect banner', async () => {
    const rig = createAfarTestRig();
    const view = render(AfarRemoteHost);

    for (const nativeExitReason of ['user_close', 'USER_CLOSE']) {
      rig.rpcCalls.length = 0;
      await remoteDeskStore.openAfarRemoteDesk({
        targetDeviceId: 'dev-mac',
        hostDeviceName: 'Mac Mini',
        viewerDeviceId: 'dev-ios',
        viewerName: 'iPhone',
        viewerFormFactor: 'phone',
        presentation: 'fullscreen',
      });
      rig.emitLiveFrame();
      await tick();

      window.dispatchEvent(
        new CustomEvent('bf-remote-desk-closed', {
          detail: { reason: nativeExitReason, sessionId: 'sess_wave2_c4' },
        }),
      );
      await waitFor(() => {
        expect(remoteDeskStore.state.transport).toBe('idle');
        expect(screen.queryByTestId('afar-state-overlay')).toBeNull();
        expect(screen.queryByTestId('afar-remote-host')).toBeNull();
        expect(rig.rpcCalls.some((c) => c.method === 'dev.remote.session.close')).toBe(true);
      });
    }

    rig.rpcCalls.length = 0;
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac',
      hostDeviceName: 'Mac Mini',
      viewerDeviceId: 'dev-ios',
      viewerName: 'iPhone',
      viewerFormFactor: 'phone',
      presentation: 'fullscreen',
    });
    rig.emitLiveFrame();
    await tick();

    window.dispatchEvent(
      new CustomEvent('bf-remote-desk-closed', {
        detail: { reason: 'network_lost', sessionId: 'sess_wave2_c4' },
      }),
    );
    await waitFor(() => {
      expect(
        rig.rpcCalls.some((c) => c.method === 'dev.remote.session.close' && c.params.reason === 'network_lost'),
      ).toBe(true);
      expect(screen.getByTestId('afar-state-overlay').getAttribute('data-phase')).toBe('reconnecting');
      expect(screen.getByTestId('afar-state-overlay').getAttribute('data-error-code')).toBe('network_lost');
    });

    view.unmount();
  });

  it('BF-1081: Stage-1 Fullscreen CTA is disabled with ZH/EN tooltip while connecting & switchPresentationMode returns SESSION_CONNECTING instead of false BF_AFAR_VIEWER_UNAVAILABLE', async () => {
    const rig = createAfarTestRig({
      setPresentationModeImpl: async () => ({ ok: false }),
    });

    // Phase 1: Stage-1 escalating_afar (no afarSessionId yet)
    remoteDeskStore.state = {
      ...remoteDeskStore.state,
      targetDeviceId: 'dev-mac',
      hostDeviceName: 'Mac Mini',
      transport: 'escalating_afar',
      presentation: 'mini_centered',
      afarState: 'starting',
      afarSessionId: null,
    };

    const view = render(AfarRemoteHost);
    await tick();

    const fsBtn = screen.getByTestId('afar-hud-presentation-toggle') as HTMLButtonElement;
    expect(fsBtn.disabled).toBe(true);
    expect(fsBtn.getAttribute('data-connecting')).toBe('true');
    expect(fsBtn.getAttribute('title')).toContain('正在连接');

    prefsStore.setLang('en-US');
    await tick();
    expect(fsBtn.getAttribute('title')).not.toMatch(CJK_RE);
    expect(fsBtn.getAttribute('title')?.toLowerCase()).toContain('connecting');
    expect(fsBtn.getAttribute('aria-label')).not.toMatch(CJK_RE);

    // Direct call to switchPresentationMode before afarSessionId exists -> clean SESSION_CONNECTING (0 BF_AFAR_VIEWER_UNAVAILABLE!)
    const preSessionRes = await remoteDeskStore.switchPresentationMode('fullscreen');
    expect(preSessionRes.ok).toBe(false);
    expect(preSessionRes.error).toBe('SESSION_CONNECTING');
    expect(remoteDeskStore.state.errorCode).not.toBe(BF_AFAR_VIEWER_UNAVAILABLE);
    expect(screen.queryByTestId('afar-viewer-unavailable-overlay')).toBeNull();

    // Phase 2: Session opened (wait_handshake) but native setPresentationMode transiently fails -> STILL SESSION_CONNECTING, NEVER false BF_AFAR_VIEWER_UNAVAILABLE!
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac',
      hostDeviceName: 'Mac Mini',
      viewerDeviceId: 'dev-android',
      viewerName: 'Android',
      viewerFormFactor: 'phone',
      presentation: 'mini_centered',
    });
    await tick();
    const waitHandshakeRes = await remoteDeskStore.switchPresentationMode('fullscreen');
    expect(waitHandshakeRes.ok).toBe(false);
    expect(waitHandshakeRes.error).toBe('SESSION_CONNECTING');
    expect(remoteDeskStore.state.errorCode).not.toBe(BF_AFAR_VIEWER_UNAVAILABLE);
    expect(screen.queryByTestId('afar-viewer-unavailable-overlay')).toBeNull();

    // Phase 3: Genuine missing native handle after streaming -> still fails closed with BF_AFAR_VIEWER_UNAVAILABLE
    rig.emitLiveFrame();
    await tick();
    mockHostBridge({});
    const missingHandleRes = await remoteDeskStore.switchPresentationMode('fullscreen');
    expect(missingHandleRes.ok).toBe(false);
    expect(missingHandleRes.error).toBe(BF_AFAR_VIEWER_UNAVAILABLE);
    expect(remoteDeskStore.state.errorCode).toBe(BF_AFAR_VIEWER_UNAVAILABLE);

    view.unmount();
  });

  it('Stage-1/2 DE-01 HUD alignment + ZH/EN parity + Back/Close never traps even when native bridge & RPC throw', async () => {
    const rig = createAfarTestRig({
      closeSessionImpl: async () => { throw new Error('NATIVE_BRIDGE_GONE'); },
      closeRpcThrows: true,
    });

    const view = render(AfarRemoteHost);
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac',
      hostDeviceName: 'Mac Mini',
      viewerDeviceId: 'dev-ohos',
      viewerName: 'OHOS',
      viewerFormFactor: 'phone',
      presentation: 'mini_centered',
    });
    rig.emitLiveFrame();
    await tick();

    // Stage-1 header visible; Stage-2 DE-01 pill hidden
    expect(screen.getByTestId('afar-stage-hud').getAttribute('data-mode')).toBe('mini_centered');
    expect(screen.queryByTestId('afar-hud-pill')).toBeNull();
    expect(document.documentElement.dataset.afarNativeVideo).toBe('mini');

    // Switch to Stage-2 fullscreen -> Stage-1 bar hidden, DE-01 pill & capsule mounted, EN parity clean
    await fireEvent.click(screen.getByTestId('afar-hud-presentation-toggle'));
    await waitFor(() => {
      expect(screen.getByTestId('afar-stage-hud').getAttribute('data-mode')).toBe('fullscreen');
    });
    expect(document.documentElement.dataset.afarNativeVideo).toBe('fullscreen');
    expect(screen.getByTestId('afar-remote-host').querySelector('.afar-mini-head')).toBeNull();
    expect(screen.getByTestId('afar-hud-pill')).toBeTruthy();

    prefsStore.setLang('en-US');
    await fireEvent.click(screen.getByTestId('afar-hud-pill'));
    await tick();
    expect(screen.getByTestId('afar-hud-expanded').textContent ?? '').not.toMatch(CJK_RE);
    const disconnectBtn = screen.getByTestId('afar-hud-disconnect-btn') as HTMLButtonElement;
    expect(disconnectBtn.disabled).toBe(false);

    // Clicking Disconnect/Close succeeds and resets to idle EVEN WHEN native closeSession & RPC throw!
    await fireEvent.click(disconnectBtn);
    await waitFor(() => {
      expect(remoteDeskStore.state.transport).toBe('idle');
      expect(screen.queryByTestId('afar-remote-host')).toBeNull();
    });
    expect(document.documentElement.dataset.afarNativeVideo).toBeUndefined();

    // Reopen in Stage-1 and verify Android/OHOS bf:phone-back never traps even if native/RPC fail
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac',
      hostDeviceName: 'Mac Mini',
      viewerDeviceId: 'dev-android',
      viewerName: 'Android',
      viewerFormFactor: 'phone',
      presentation: 'mini_centered',
    });
    await tick();
    const backDetail = { source: 'android_back', handled: false, layer: '' };
    window.dispatchEvent(new CustomEvent('bf:phone-back', { cancelable: true, detail: backDetail }));
    expect(backDetail.handled).toBe(true);
    await waitFor(() => {
      expect(remoteDeskStore.state.transport).toBe('idle');
      expect(screen.queryByTestId('afar-remote-host')).toBeNull();
    });

    view.unmount();
  });

  it('BF-1151: emergencyDisconnect() and closeStandaloneAfar() reset transport to idle synchronously at 0ms even when sendReleaseAll/closeSession/RPC 6437 hang forever', async () => {
    const never = () => new Promise<{ ok: boolean }>(() => {});
    const rig = createAfarTestRig({
      sendReleaseAllImpl: never,
      closeSessionImpl: never,
      closeRpcHangs: true,
    });
    const view = render(AfarRemoteHost);

    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac',
      hostDeviceName: 'Mac Mini',
      viewerDeviceId: 'dev-ohos',
      viewerName: 'OHOS',
      viewerFormFactor: 'phone',
      presentation: 'mini_centered',
    });
    rig.emitLiveFrame();
    await tick();
    expect(remoteDeskStore.state.transport).toBe('afar_hevc');

    // Synchronous 0ms reset BEFORE any await settles
    vi.useFakeTimers();
    try {
      const p1 = remoteDeskStore.emergencyDisconnect('dev-ohos');
      expect(remoteDeskStore.state.transport).toBe('idle');
      expect(remoteDeskStore.state.afarSessionId).toBeNull();
      await tick();
      expect(screen.queryByTestId('afar-remote-host')).toBeNull();
      await vi.advanceTimersByTimeAsync(2005);
      await p1;
    } finally {
      vi.useRealTimers();
    }

    // Reopen and verify closeStandaloneAfar() also resets synchronously at 0ms & settles within bounded 2s timeout
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac',
      hostDeviceName: 'Mac Mini',
      viewerDeviceId: 'dev-ohos',
      viewerName: 'OHOS',
      viewerFormFactor: 'phone',
      presentation: 'mini_centered',
    });
    await tick();
    expect(remoteDeskStore.state.transport).toBe('afar_hevc');

    vi.useFakeTimers();
    try {
      const p2 = remoteDeskStore.closeStandaloneAfar('dev-ohos', 'user_close');
      expect(remoteDeskStore.state.transport).toBe('idle');
      expect(remoteDeskStore.state.afarSessionId).toBeNull();
      await tick();
      expect(screen.queryByTestId('afar-remote-host')).toBeNull();
      await vi.advanceTimersByTimeAsync(2005);
      await p2;
    } finally {
      vi.useRealTimers();
    }

    view.unmount();
  });

  it('BF-1151 Reopen: sessionEpoch blocks late openAfarRemoteDesk / native callbacks from resurrecting Stage-1 after close, and native onState("streaming") clears spinner immediately on HarmonyOS overlay host', async () => {
    const hooks: {
      emitState: ((p: { state?: string; reason?: string }) => void) | null;
      resolveNativeOpen: ((v: { ok: boolean }) => void) | null;
    } = { emitState: null, resolveNativeOpen: null };
    const closeRpcCalls: string[] = [];
    const nativeMock = {
      openSession: vi.fn(() => new Promise<{ ok: boolean }>((r) => { hooks.resolveNativeOpen = r; })),
      updateBounds: vi.fn().mockResolvedValue(undefined),
      setPresentationMode: vi.fn().mockResolvedValue({ ok: true }),
      setInputMode: vi.fn().mockResolvedValue({ ok: true }),
      setAudio: vi.fn().mockResolvedValue({ ok: true }),
      sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
      closeSession: vi.fn().mockResolvedValue({ ok: true }),
      onMetrics: vi.fn(() => () => {}),
      onState: vi.fn((cb: (p: { state?: string; reason?: string }) => void) => {
        hooks.emitState = cb;
        return () => { hooks.emitState = null; };
      }),
    };
    mockHostBridge({ hostPlatform: 'harmonyos', nativeRemoteDesk: nativeMock });
    const decoder = new TextDecoder();
    mockRpcTransport(async (req) => {
      const body = req.bodyBytes.length > 0 ? (JSON.parse(decoder.decode(req.bodyBytes)) as { params?: Record<string, unknown> }) : {};
      if (req.method === 'dev.remote.status') {
        return { ok: true, result: { ok: true, host_device_id: 'dev-mac', allow_desktop_takeover: true, displays: DISPLAYS } };
      }
      if (req.method === 'dev.remote.session.open') {
        return {
          ok: true,
          result: {
            ok: true, session_id: 'sess_bf1151_race', host_device_id: 'dev-mac', host_os: 'darwin',
            protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256', master_key_b64: 'KEY_OK',
            ticket_expires_at_ms: Date.now() + 60_000, host_addrs: ['192.168.50.7'],
            video_port: 51200, input_port: 51201, audio_port: 51202, audio_down: true, audio_up_available: false,
            display_id: 1, width: 1280, height: 720, fps: 30, chroma444: false, no_cursor: false,
            input_mode: 'human_exclusive', displays: DISPLAYS, view_profile: 'mini', clipboard_sync: true, transport_mode: 'direct_udp',
          },
        };
      }
      if (req.method === 'dev.remote.session.close') {
        closeRpcCalls.push(String(body.params?.reason ?? ''));
      }
      return { ok: true, result: { ok: true, closed: true } };
    });

    const view = render(AfarRemoteHost);
    // 1) Start opening, then press Back / close BEFORE native openSession resolves -> late resolution MUST NOT resurrect Stage-1!
    const openPending = remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac', hostDeviceName: 'Mac Mini', viewerDeviceId: 'dev-ohos',
      viewerName: 'OHOS', viewerFormFactor: 'phone', presentation: 'mini_centered',
    });
    await waitFor(() => expect(hooks.resolveNativeOpen).not.toBeNull());
    await remoteDeskStore.closeStandaloneAfar('dev-ohos', 'user_close');
    expect(remoteDeskStore.state.transport).toBe('idle');
    hooks.resolveNativeOpen!({ ok: true });
    const raceRes = await openPending;
    expect(raceRes.ok).toBe(false);
    expect(remoteDeskStore.state.transport).toBe('idle');
    expect(screen.queryByTestId('afar-remote-host')).toBeNull();
    expect(closeRpcCalls).toContain('stale_generation_abort');

    // 2) Clean open on HarmonyOS overlay host: native onState('streaming') immediately clears spinner & sets data-afar-overlay-host='1'
    nativeMock.openSession.mockResolvedValue({ ok: true });
    const okRes = await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac', hostDeviceName: 'Mac Mini', viewerDeviceId: 'dev-ohos',
      viewerName: 'OHOS', viewerFormFactor: 'phone', presentation: 'mini_centered',
    });
    expect(okRes.ok).toBe(true);
    await tick();
    expect(document.documentElement.dataset.afarOverlayHost).toBe('1');
    expect(screen.getByTestId('afar-state-overlay').getAttribute('data-phase')).toBe('connecting');

    hooks.emitState?.({ state: 'streaming', reason: 'first_frame' });
    await waitFor(() => {
      expect(remoteDeskStore.state.afarState).toBe('streaming');
      expect(screen.queryByTestId('afar-state-overlay')).toBeNull();
      expect(document.documentElement.dataset.afarNativeLive).toBe('1');
    });

    await remoteDeskStore.closeStandaloneAfar('dev-ohos', 'user_close');
    await tick();
    expect(document.documentElement.dataset.afarOverlayHost).toBeUndefined();
    expect(screen.queryByTestId('afar-remote-host')).toBeNull();
    view.unmount();
  });

  it('BF-1197: zero secondClock $effect spin loop (0 subscribers during normal Afar), deduplicated updateBounds, early streaming + no wait_handshake downgrade, Back during escalating_afar, and opaque HarmonyOS overlay CSS', async () => {
    const hooks: {
      emitState: ((p: { state?: string; reason?: string }) => void) | null;
      emitReady: ((p: { state?: string }) => void) | null;
      emitExit: ((p: { reason?: string }) => void) | null;
      emitMetrics: ((m: NativeRemoteDeskMetrics) => void) | null;
      resolveOpen: ((v: { ok: boolean; state?: string }) => void) | null;
    } = { emitState: null, emitReady: null, emitExit: null, emitMetrics: null, resolveOpen: null };

    const nativeMock = {
      openSession: vi.fn((): Promise<{ ok: boolean; state?: string }> => {
        // Emit streaming synchronously BEFORE openSession promise resolves (HarmonyOS fast first-frame race!)
        hooks.emitState?.({ state: 'streaming', reason: 'first_frame' });
        return Promise.resolve({ ok: true, state: 'streaming' });
      }),
      updateBounds: vi.fn().mockResolvedValue(undefined),
      setPresentationMode: vi.fn().mockResolvedValue({ ok: true }),
      setInputMode: vi.fn().mockResolvedValue({ ok: true }),
      setAudio: vi.fn().mockResolvedValue({ ok: true }),
      sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
      closeSession: vi.fn().mockResolvedValue({ ok: true }),
      onMetrics: vi.fn((cb: (m: NativeRemoteDeskMetrics) => void) => { hooks.emitMetrics = cb; return () => { hooks.emitMetrics = null; }; }),
      onReady: vi.fn((cb: (p: { state?: string }) => void) => { hooks.emitReady = cb; return () => { hooks.emitReady = null; }; }),
      onState: vi.fn((cb: (p: { state?: string; reason?: string }) => void) => { hooks.emitState = cb; return () => { hooks.emitState = null; }; }),
      onExitRequested: vi.fn((cb: (p: { reason?: string }) => void) => { hooks.emitExit = cb; return () => { hooks.emitExit = null; }; }),
    };
    mockHostBridge({ hostPlatform: 'harmonyos', nativeRemoteDesk: nativeMock });
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.remote.status') return { ok: true, result: { ok: true, host_device_id: 'dev-win', allow_desktop_takeover: true, displays: DISPLAYS } };
      if (req.method === 'dev.remote.session.open') {
        return {
          ok: true,
          result: {
            ok: true, session_id: 'sess_bf1197_ohos', host_device_id: 'dev-win', host_os: 'windows',
            protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256', master_key_b64: 'KEY_OK',
            ticket_expires_at_ms: Date.now() + 60_000, host_addrs: ['192.168.50.9'],
            video_port: 51200, input_port: 51201, audio_port: 51202, audio_down: true, audio_up_available: false,
            display_id: 1, width: 1280, height: 720, fps: 30, chroma444: false, no_cursor: false,
            input_mode: 'human_exclusive', displays: DISPLAYS, view_profile: 'mini', clipboard_sync: true, transport_mode: 'direct_udp',
          },
        };
      }
      return { ok: true, result: { ok: true, closed: true } };
    });

    const subsBefore = secondClock.subscriberCount;
    const view = render(AfarRemoteHost);

    // 1) Early streaming latched before openSession resolves -> immediately live (no stuck connecting overlay!)
    const res = await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-win', hostDeviceName: 'WORKPC', viewerDeviceId: 'dev-ohos',
      viewerName: 'OHOS', viewerFormFactor: 'phone', presentation: 'mini_centered',
    });
    expect(res.ok).toBe(true);
    await tick();
    expect(remoteDeskStore.state.afarState).toBe('streaming');
    expect(screen.queryByTestId('afar-state-overlay')).toBeNull();

    // 2) ZERO secondClock subscription during normal Afar streaming (fixes 93% render CPU feedback loop!)
    expect(secondClock.subscriberCount).toBe(subsBefore);

    // 3) Stale wait_handshake / duplicate streaming pushes NEVER downgrade streaming & NEVER re-fire updateBounds!
    const boundsCallsAfterOpen = nativeMock.updateBounds.mock.calls.length;
    hooks.emitReady?.({ state: 'wait_handshake' });
    hooks.emitState?.({ state: 'streaming' });
    hooks.emitState?.({ state: 'streaming' });
    hooks.emitMetrics?.({ connectedAddr: '192.168.50.9', decodeFps: 60, rttMs: 4, packetLossPct: 0, audioActive: true });
    await tick();
    expect(remoteDeskStore.state.afarState).toBe('streaming');
    expect(screen.queryByTestId('afar-state-overlay')).toBeNull();
    expect(nativeMock.updateBounds.mock.calls.length).toBe(boundsCallsAfterOpen);

    // 4) Fullscreen button is immediately enabled and switches to fullscreen cleanly
    const fsBtn = screen.getByTestId('afar-hud-presentation-toggle') as HTMLButtonElement;
    expect(fsBtn.disabled).toBe(false);
    await fireEvent.click(fsBtn);
    await waitFor(() => expect(remoteDeskStore.state.presentation).toBe('fullscreen'));
    expect(nativeMock.setPresentationMode).toHaveBeenCalledWith('fullscreen');

    // 5) Close cleanly -> 0 ghost header, 0 secondClock leak
    await remoteDeskStore.closeStandaloneAfar('dev-ohos', 'user_close');
    await tick();
    expect(screen.queryByTestId('afar-remote-host')).toBeNull();
    expect(secondClock.subscriberCount).toBe(subsBefore);

    // 6) Negative/boundary: Native onExitRequested('user_close') during escalating_afar (in-flight openSession) closes synchronously & blocks resurrection
    nativeMock.openSession.mockImplementationOnce(() => new Promise((r) => { hooks.resolveOpen = r; }));
    const pending = remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-win', hostDeviceName: 'WORKPC', viewerDeviceId: 'dev-ohos',
      viewerName: 'OHOS', viewerFormFactor: 'phone', presentation: 'mini_centered',
    });
    await waitFor(() => expect(hooks.resolveOpen).not.toBeNull());
    expect(hooks.emitExit).not.toBeNull();
    hooks.emitExit!({ reason: 'user_close' });
    expect(remoteDeskStore.state.transport).toBe('idle');
    hooks.resolveOpen!({ ok: true, state: 'streaming' });
    const aborted = await pending;
    expect(aborted.ok).toBe(false);
    await tick();
    expect(remoteDeskStore.state.transport).toBe('idle');
    expect(screen.queryByTestId('afar-remote-host')).toBeNull();

    // 7) CSS guard: HarmonyOS overlay host keeps opaque mini frame (0 transparent ghost cutout)
    const stageCss = fs.readFileSync(path.resolve(__dirname, '../components/workbench/workbench/afar_stage.css'), 'utf8');
    expect(stageCss).toMatch(/html\[data-afar-overlay-host='1'\]\s+\.afar-stage-backdrop\.is-mini\.is-afar-live\s+\.afar-stage-frame\s*\{[^}]*background:\s*var\(--ph-portal-hole\);[^}]*box-shadow:\s*none;/s);

    view.unmount();
  });
});
