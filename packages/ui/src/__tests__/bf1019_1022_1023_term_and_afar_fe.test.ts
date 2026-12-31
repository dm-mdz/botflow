import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { RemoteDeskBridge, type DevRemoteSessionOpenReq } from '@botflow/core/transport';
import type { RpcTransportRequest } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { terminalSessionsStore } from '../bindings/terminal_sessions.svelte';
import AfarRemoteHost from '../components/workbench/workbench/AfarRemoteHost.svelte';
import BrowserTab from '../components/workbench/workbench/BrowserTab.svelte';
import TakeoverSurface from '../components/workbench/workbench/TakeoverSurface.svelte';
import TerminalTab from '../components/workbench/workbench/TerminalTab.svelte';
import { computeAfarViewportRect, resolveAfarOverlayPhase } from '../components/workbench/workbench/afar_stage_helpers';
import {
  attachFullscreenBodyPortal,
  drawDataUrlToCanvas,
  parseTakeoverToolStateEvent,
} from '../components/workbench/workbench/takeover_surface_helpers';
import { isMobileWebViewPlatform, mountTerminalView } from '../components/workbench/workbench/term_xterm';
import { createTerminalWriteQueue } from '../components/workbench/workbench/terminal_tab_helpers';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const decoder = new TextDecoder();
function decodeReq(req: RpcTransportRequest): { method: string; params: Record<string, unknown> } {
  try {
    const parsed = JSON.parse(decoder.decode(req.bodyBytes)) as { method?: string; params?: Record<string, unknown> };
    return { method: parsed.method ?? req.method, params: parsed.params ?? {} };
  } catch {
    return { method: req.method, params: {} };
  }
}

const REMOTE_NODE = {
  deviceId: 'dev_mac_primary',
  name: 'Mac Mini Primary',
  osLabel: 'macOS',
  roleTier: ROLE_TIER.WORKSTATION,
  deviceFormFactor: 'desktop' as const,
  botCap: 'harness_ready' as const,
  isLocal: false,
  isPrimary: true,
  remoteControlAllowed: true,
  rttMs: 4,
  online: true,
  lastSeenMs: Date.now(),
  harnessCaps: {},
};

const DISPLAYS = [
  { display_id: 1, name: 'Main', width: 2560, height: 1440, is_primary: true, origin_x: 0, origin_y: 0, dpi: 144, refresh_hz: 60, rotation: 0 as const },
];

describe('BF-1019 / BF-1023 / BF-1022 FE: Terminal FIFO+IME+Renderer, Mobile Browser ACL, TakeoverSurface & Afar Stage1/2', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    remoteDeskStore.reset();
    terminalSessionsStore.clearProject(1);
    terminalSessionsStore.clearProject(null);
    mockHostBridge(null);
    clusterStore.nodes = [{ ...REMOTE_NODE }];
    clusterStore.status = {
      ...clusterStore.status,
      localDeviceId: 'dev_mobile_ctrl',
      primaryDeviceId: 'dev_mac_primary',
    };
  });

  afterEach(() => {
    cleanup();
    remoteDeskStore.reset();
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('BF-1023(1): per-term FIFO write queue serializes in-flight RPCs & coalesces bursts with 0 char scrambling', async () => {
    const sent: Array<{ termId: number; data: string }> = [];
    const resolvers: Array<() => void> = [];
    let activeCount = 0;
    let maxConcurrent = 0;

    const queue = createTerminalWriteQueue(
      (termId, data) =>
        new Promise<void>((resolve) => {
          activeCount += 1;
          maxConcurrent = Math.max(maxConcurrent, activeCount);
          sent.push({ termId, data });
          resolvers.push(() => {
            activeCount -= 1;
            resolve();
          });
        }),
      { batchDelayMs: 0 },
    );

    for (const ch of ['e', 'c', 'h', 'o', ' ', 'O', 'K', '\r']) {
      queue.enqueue(7, ch);
    }

    // First char fires immediately; rest buffer in strict FIFO while 1st RPC is in flight
    expect(sent).toEqual([{ termId: 7, data: 'e' }]);
    expect(maxConcurrent).toBe(1);

    resolvers.shift()?.();
    await new Promise((r) => setTimeout(r, 10));

    // All buffered chars flush together in exact order in the 2nd RPC
    expect(sent).toEqual([
      { termId: 7, data: 'e' },
      { termId: 7, data: 'cho OK\r' },
    ]);
    expect(maxConcurrent).toBe(1);
    expect(sent.map((x) => x.data).join('')).toBe('echo OK\r');

    resolvers.shift()?.();
    queue.disposeAll();
  });

  it('BF-1023(2) & BF-1019: mobile WebViews force canvas-dom (skip WebGL) and configure/recover iOS WKWebView IME textarea', async () => {
    for (const plat of ['android', 'ios', 'ipad', 'harmonyos'] as const) {
      mockHostBridge({ isControlOnly: true, hostPlatform: plat });
      expect(isMobileWebViewPlatform()).toBe(true);
    }

    const webglFactory = vi.fn(() => ({
      activate: vi.fn(),
      onContextLoss: vi.fn(() => ({ dispose: vi.fn() })),
      dispose: vi.fn(),
    }));

    const dataListeners = new Set<(d: string) => void>();
    const fakeTerm = {
      cols: 80,
      rows: 24,
      options: { theme: {} },
      loadAddon: vi.fn(),
      attachCustomKeyEventHandler: vi.fn(),
      open: vi.fn((el: HTMLElement) => {
        const ta = document.createElement('textarea');
        ta.className = 'xterm-helper-textarea';
        el.appendChild(ta);
      }),
      focus: vi.fn(),
      write: vi.fn(),
      clear: vi.fn(),
      reset: vi.fn(),
      onData: vi.fn((cb: (d: string) => void) => {
        dataListeners.add(cb);
        return { dispose: () => dataListeners.delete(cb) };
      }),
      dispose: vi.fn(),
    };

    const host = document.createElement('div');
    document.body.appendChild(host);
    const mounted = mountTerminalView(host, {
      forceRealXterm: true,
      createTerminal: () => fakeTerm as never,
      createFitAddon: () => ({ fit: vi.fn(), activate: vi.fn(), dispose: vi.fn() }) as never,
      createWebglAddon: webglFactory as never,
    });

    // Mobile WebView MUST skip WebGL and force canvas-dom
    expect(webglFactory).not.toHaveBeenCalled();
    expect(mounted.rendererMode).toBe('canvas-dom');

    const ta = host.querySelector<HTMLTextAreaElement>('textarea.xterm-helper-textarea')!;
    expect(ta.getAttribute('autocorrect')).toBe('off');
    expect(ta.getAttribute('autocapitalize')).toBe('none');
    expect(ta.getAttribute('autocomplete')).toBe('off');
    expect(ta.getAttribute('spellcheck')).toBe('false');
    expect(ta.getAttribute('enterkeyhint')).toBe('send');

    const received: string[] = [];
    mounted.xterm.onData((d) => received.push(d));

    // Case 1: iOS WKWebView compositionend dropped by xterm -> recovered ONCE intact (after BF-1043 32ms macrotask guard)
    ta.dispatchEvent(new CompositionEvent('compositionstart'));
    ta.value = 'echo BF_APPLE_TERM_OK_506';
    ta.dispatchEvent(new CompositionEvent('compositionend', { data: 'echo BF_APPLE_TERM_OK_506' }));
    await new Promise((r) => setTimeout(r, 45));
    expect(received).toEqual(['echo BF_APPLE_TERM_OK_506']);

    // Case 2: When xterm already emits onData during composition, ZERO duplicate emission
    ta.dispatchEvent(new CompositionEvent('compositionstart'));
    for (const cb of dataListeners) cb('pwd');
    ta.dispatchEvent(new CompositionEvent('compositionend', { data: 'pwd' }));
    await new Promise((r) => setTimeout(r, 45));
    expect(received).toEqual(['echo BF_APPLE_TERM_OK_506', 'pwd']);

    // Case 3: iOS soft-KB Return key via insertLineBreak recovers '\r'
    const lbEv = new Event('input');
    Object.defineProperty(lbEv, 'inputType', { value: 'insertLineBreak' });
    ta.dispatchEvent(lbEv);
    await new Promise((r) => setTimeout(r, 45));
    expect(received).toEqual(['echo BF_APPLE_TERM_OK_506', 'pwd', '\r']);

    mounted.dispose();
    host.remove();
  });

  it('BF-1023(2): TerminalTab renders history hydration and live TOPIC_TERM_STREAM + TOPIC_TOOL_STATE stdout on Android', async () => {
    mockHostBridge({ isControlOnly: true, hostPlatform: 'android' });
    connStore.status = 'connected';
    mockRpcTransport(async (req) => {
      const { method } = decodeReq(req);
      if (method === 'tool.term.history') return { ok: true, result: { raw_ring: 'PROMPT% ' } };
      return { ok: true, result: { ok: true } };
    });

    const view = render(TerminalTab, { termId: 42, projId: 1, targetDeviceId: 'dev_mac_primary' });
    await waitFor(() => {
      expect(screen.getByTestId('term-viewport').getAttribute('data-renderer')).toBe('canvas-dom');
      expect(screen.getByTestId('term-viewport').textContent).toContain('PROMPT%');
    });

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TERM_STREAM,
      payload: { term_id: 42, data: 'BF_ANDROID_STDOUT_OK\r\n' },
    });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: { kind: 'term.output', term_id: 42, output: 'LIVE_TOOL_STATE_OK\r\n' },
    });
    await waitFor(() => {
      const txt = screen.getByTestId('term-viewport').textContent ?? '';
      expect(txt).toContain('BF_ANDROID_STDOUT_OK');
      expect(txt).toContain('LIVE_TOOL_STATE_OK');
    });
    view.unmount();
  });

  it('BF-1023(3): BrowserTab skips desktop-only tool.browser.acl.list on controlOnly mobile hosts', async () => {
    mockHostBridge({ isControlOnly: true, hostPlatform: 'android' });
    const rpcMethods: string[] = [];
    mockRpcTransport(async (req) => {
      rpcMethods.push(decodeReq(req).method);
      return { ok: true, result: {} };
    });

    const view = render(BrowserTab, { projId: 1 });
    await new Promise((r) => setTimeout(r, 25));
    expect(rpcMethods).not.toContain('tool.browser.acl.list');
    view.unmount();
  });

  it('BF-1022 FE TakeoverSurface: parses dev_local/raw_b64 frames, coalesces 450KB/s canvas decodes, detaches blocking H264, portals fullscreen to body & stops without DM_PERM on controlOnly', async () => {
    // 1) Parser accepts dev_local for primary target + raw base64 fallback, rejects unrelated device
    expect(
      parseTakeoverToolStateEvent(
        { target_device_id: 'dev_local', frame_b64: 'AAAA', width: 1280, height: 720, frame_seq: 9 },
        'dev_mac_primary',
        0,
        0,
        0,
        { isPrimaryTarget: true },
      ),
    ).toMatchObject({ kind: 'frame', dataUrl: 'data:image/jpeg;base64,AAAA', frameSeq: 9 });
    expect(
      parseTakeoverToolStateEvent(
        { target_device_id: 'dev_other_host', frame_data_url: 'data:image/jpeg;base64,BB==' },
        'dev_mac_primary',
        0,
        0,
        0,
        { isPrimaryTarget: true },
      ),
    ).toEqual({ kind: 'ignore' });

    // 2) Coalescing canvas painter keeps strictly 1 Image decode in flight during high-rate bursts
    const createdImgs: Array<{ src: string; naturalWidth: number; naturalHeight: number; onload?: () => void; onerror?: () => void }> = [];
    const OrigImage = globalThis.Image;
    class FakeImage {
      src = '';
      naturalWidth = 1280;
      naturalHeight = 720;
      onload?: () => void;
      onerror?: () => void;
      constructor() {
        createdImgs.push(this);
      }
    }
    vi.stubGlobal('Image', FakeImage);
    const drawImage = vi.fn();
    const fakeCanvas = document.createElement('canvas');
    vi.spyOn(fakeCanvas, 'getContext').mockReturnValue({ drawImage } as unknown as CanvasRenderingContext2D);
    try {
      drawDataUrlToCanvas(() => fakeCanvas, 'data:image/jpeg;base64,F1', 1280, 720);
      drawDataUrlToCanvas(() => fakeCanvas, 'data:image/jpeg;base64,F2', 1280, 720);
      drawDataUrlToCanvas(() => fakeCanvas, 'data:image/jpeg;base64,F3', 1280, 720);
      expect(createdImgs).toHaveLength(1);
      expect(createdImgs[0]?.src).toBe('data:image/jpeg;base64,F1');

      createdImgs[0]?.onload?.();
      expect(drawImage).toHaveBeenCalledTimes(1);
      expect(createdImgs).toHaveLength(2);
      // Superseded F2 skipped; latest F3 painted next
      expect(createdImgs[1]?.src).toBe('data:image/jpeg;base64,F3');
      createdImgs[1]?.onload?.();
      expect(drawImage).toHaveBeenCalledTimes(2);
    } finally {
      vi.stubGlobal('Image', OrigImage);
    }

    // 3) Live component: H264 detaches when JPEG frames arrive, fullscreen portals to document.body, EmergencyStop skips policy set on controlOnly
    const calls: Array<{ method: string; params: Record<string, unknown> }> = [];
    const attachMock = vi.fn().mockResolvedValue({ ok: true });
    const detachMock = vi.fn().mockResolvedValue(undefined);
    mockHostBridge({
      isControlOnly: true,
      hostPlatform: 'android',
      nativeH264: { attach: attachMock, updateBounds: vi.fn().mockResolvedValue(undefined), detach: detachMock },
    });
    mockRpcTransport(async (req) => {
      const dec = decodeReq(req);
      calls.push(dec);
      if (dec.method === 'dev.remote_control.policy' && dec.params.action === 'get') {
        return { ok: true, result: { allow_desktop_takeover: true } };
      }
      if (dec.method === 'dev.remote_control.policy' && dec.params.action !== 'get') {
        return { ok: false, error: { code: -100008, name: 'DM_PERM', message: 'DM_PERM' } };
      }
      return { ok: true, result: { ok: true } };
    });

    const onClose = vi.fn();
    const wrapper = document.createElement('div');
    wrapper.style.transform = 'translateY(0)';
    document.body.appendChild(wrapper);
    const view = render(TakeoverSurface, { target: wrapper, props: { projId: 1, targetDeviceId: 'dev_mac_primary', onClose } });
    await waitFor(() => expect(attachMock).toHaveBeenCalledTimes(1));

    // Live TOPIC_TOOL_STATE JPEG frame detaches empty H264 overlay so 2D canvas stays visible
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: {
        kind: 'cua_frame',
        target_device_id: 'dev_mac_primary',
        frame_data_url: 'data:image/jpeg;base64,AA==',
        width: 1280,
        height: 720,
        frame_seq: 1,
      },
    });
    await waitFor(() => {
      expect(detachMock).toHaveBeenCalled();
      expect(screen.getByTestId('takeover-canvas').getAttribute('data-native-h264')).toBe('false');
      expect(screen.getByTestId('takeover-phase-badge').textContent?.trim()).toBe('桌面直播中');
    });

    // Fullscreen portals directly to document.body (escaping transformed ancestor) and restores on exit
    const surfaceEl = screen.getByTestId('takeover-surface');
    expect(surfaceEl.parentElement).toBe(wrapper);
    await fireEvent.click(screen.getByTestId('takeover-fullscreen-btn'));
    await waitFor(() => {
      expect(surfaceEl.getAttribute('data-fullscreen')).toBe('true');
      expect(surfaceEl.parentElement).toBe(document.body);
    });
    await fireEvent.keyDown(window, { key: 'Escape' });
    await waitFor(() => {
      expect(surfaceEl.getAttribute('data-fullscreen')).toBe('false');
      expect(surfaceEl.parentElement).toBe(wrapper);
    });

    // Emergency stop on controlOnly calls stream_stop & closes WITHOUT dev.remote_control.policy non-get (set/disconnect_all)
    await fireEvent.click(screen.getByTestId('takeover-emergency-stop-btn'));
    await waitFor(() => expect(onClose).toHaveBeenCalledTimes(1));
    expect(screen.queryByTestId('takeover-stop-error')).toBeNull();
    expect(calls.some((c) => c.method === 'tool.cu.action' && c.params.action === 'stream_stop')).toBe(true);
    expect(calls.some((c) => c.method === 'dev.remote_control.policy' && c.params.action !== 'get')).toBe(false);

    // BE contract sync: remoteDeskStore.disconnectAllRemoteControl on controlOnly closes active 6437 session & NEVER calls 6412 disconnect_all
    remoteDeskStore.state = {
      ...remoteDeskStore.state,
      transport: 'afar_hevc',
      targetDeviceId: 'dev_mac_primary',
      afarSessionId: 'sess_mob_disc_1',
    };
    const discRes = await remoteDeskStore.disconnectAllRemoteControl('dev_mac_primary');
    expect(discRes.ok).toBe(true);
    expect(discRes.disconnected).toBe(1);
    expect(calls.some((c) => c.method === 'dev.remote.session.close' && c.params.session_id === 'sess_mob_disc_1')).toBe(true);
    expect(calls.some((c) => c.method === 'dev.remote_control.policy' && c.params.action === 'disconnect_all')).toBe(false);

    // Portal helper sanity check
    const orphan = document.createElement('div');
    wrapper.appendChild(orphan);
    const restore = attachFullscreenBodyPortal(orphan);
    expect(orphan.parentElement).toBe(document.body);
    restore();
    expect(orphan.parentElement).toBe(wrapper);

    view.unmount();
    wrapper.remove();
  });

  it('BF-1022 FE Afar Stage-1/2: forwards viewProfile in ticket, clears connecting overlay on live metrics, and passes full viewport bounds on fullscreen switch', async () => {
    // 1) Bridge forwards viewProfile='mini', clipboardSync & transportMode to native openSession ticket
    const nativeOpenSpy = vi.fn().mockResolvedValue({ ok: true });
    const bridge = new RemoteDeskBridge({
      isControlOnly: () => true,
      getNativeHandle: () => ({
        openSession: nativeOpenSpy,
        updateBounds: vi.fn().mockResolvedValue(undefined),
        setPresentationMode: vi.fn().mockResolvedValue({ ok: true }),
        setInputMode: vi.fn().mockResolvedValue({ ok: true }),
        setAudio: vi.fn().mockResolvedValue({ ok: true }),
        sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
        closeSession: vi.fn().mockResolvedValue({ ok: true }),
      }),
      invokeRpc: async () =>
        ({
          ok: true,
          session_id: '0123456789abcdef',
          host_device_id: 'dev_mac_primary',
          host_os: 'darwin',
          protocol: 'af_direct_proto_v6',
          cipher: 'chacha20-poly1305',
          hkdf: 'hkdf-sha256',
          master_key_b64: 'AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=',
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
          view_profile: 'mini',
          clipboard_sync: false,
          transport_mode: 'direct_udp',
          displays: DISPLAYS,
        }) as never,
    });
    const req: DevRemoteSessionOpenReq = {
      target_device_id: 'dev_mac_primary',
      viewer_device_id: 'dev_mobile_ctrl',
      viewer_name: 'Phone',
      viewer_form_factor: 'phone',
      display_id: 1,
      max_width: 1280,
      max_height: 720,
      fps: 30,
      chroma444: false,
      no_cursor: false,
      audio_down: true,
      audio_up: false,
      input_mode: 'human_exclusive',
      force_takeover: false,
      view_profile: 'mini',
      clipboard_sync: false,
    };
    await bridge.openSessionAndAttach(req, { x: 16, y: 120, width: 360, height: 320 });
    expect(nativeOpenSpy.mock.calls[0]?.[0]).toMatchObject({
      viewProfile: 'mini',
      clipboardSync: false,
      transportMode: 'direct_udp',
    });

    // 2) computeAfarViewportRect ignores stale mini element bounds when switching to fullscreen
    const fakeMiniEl = {
      getBoundingClientRect: () => ({ left: 16, top: 120, width: 360, height: 320, right: 376, bottom: 440, x: 16, y: 120, toJSON: () => {} }),
    } as unknown as HTMLElement;
    const fullRect = computeAfarViewportRect(fakeMiniEl, 'fullscreen', { ignoreElementRect: true });
    expect(fullRect).toEqual({
      x: 0,
      y: 0,
      width: Math.max(320, Math.round(window.innerWidth || 1280)),
      height: Math.max(240, Math.round(window.innerHeight || 800)),
    });

    // 3) resolveAfarOverlayPhase clears 'connecting' when native decodeFps > 0 even if afarState is still wait_handshake
    expect(
      resolveAfarOverlayPhase({
        transport: 'afar_hevc',
        afarState: 'wait_handshake',
        errorCode: null,
        metrics: { decodeFps: 30, connectedAddr: '192.168.50.7' },
      }),
    ).toBe('none');

    // 4) Live AfarRemoteHost clears overlay on native metrics & sends fullscreen bounds on toggle
    const metricsSink: {
      cb: ((m: { connectedAddr: string; decodeFps: number; rttMs: number; packetLossPct: number; audioActive: boolean }) => void) | null;
    } = { cb: null };
    const updateBoundsSpy = vi.fn().mockResolvedValue(undefined);
    const setPresSpy = vi.fn().mockResolvedValue({ ok: true });
    mockHostBridge({
      isControlOnly: true,
      hostPlatform: 'android',
      nativeRemoteDesk: {
        openSession: vi.fn().mockResolvedValue({ ok: true }),
        updateBounds: updateBoundsSpy,
        setPresentationMode: setPresSpy,
        setInputMode: vi.fn().mockResolvedValue({ ok: true }),
        setAudio: vi.fn().mockResolvedValue({ ok: true }),
        sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
        closeSession: vi.fn().mockResolvedValue({ ok: true }),
        onMetrics: vi.fn((cb: NonNullable<typeof metricsSink.cb>) => {
          metricsSink.cb = cb;
          return () => { metricsSink.cb = null; };
        }),
      },
    });
    mockRpcTransport(async (rpcReq) => {
      const { method, params } = decodeReq(rpcReq);
      if (method === 'dev.remote.status') return { ok: true, result: { ok: true, allow_desktop_takeover: true, displays: DISPLAYS } };
      if (method === 'dev.remote_control.policy') return { ok: true, result: { ok: true, allow_desktop_takeover: true } };
      if (method === 'dev.remote.session.open') {
        return {
          ok: true,
          result: {
            ok: true, session_id: 'fedcba9876543210', host_device_id: 'dev_mac_primary', host_os: 'darwin',
            protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256',
            master_key_b64: 'BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB=', ticket_expires_at_ms: Date.now() + 60_000,
            host_addrs: ['192.168.50.7'], video_port: 51200, input_port: 51201, audio_port: 51202,
            audio_down: true, audio_up_available: false, display_id: 1, width: 1280, height: 720, fps: 30,
            chroma444: false, no_cursor: false, input_mode: 'human_exclusive', view_profile: 'mini',
            clipboard_sync: false, transport_mode: 'direct_udp', displays: DISPLAYS,
          },
        };
      }
      if (method === 'dev.remote.display.set') return { ok: true, result: { ok: true, session_id: params.session_id, display_id: 1, fps: params.fps } };
      if (method === 'dev.remote.input.policy') return { ok: true, result: { ok: true, session_id: params.session_id, input_mode: params.input_mode } };
      return { ok: true, result: { ok: true } };
    });

    const view = render(AfarRemoteHost);
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev_mac_primary',
      hostDeviceName: 'Mac Mini Primary',
      viewerDeviceId: 'dev_mobile_ctrl',
      viewerName: 'Phone',
      viewerFormFactor: 'phone',
      presentation: 'mini_centered',
    });
    await tick();

    // Initially wait_handshake -> connecting overlay visible
    expect(screen.getByTestId('afar-state-overlay').getAttribute('data-phase')).toBe('connecting');

    // Native metrics arrive -> overlay disappears & frame becomes transparent cutout for Z1 SurfaceView
    metricsSink.cb?.({ connectedAddr: '192.168.50.7', decodeFps: 30, rttMs: 9, packetLossPct: 0, audioActive: true });
    await tick();
    expect(screen.queryByTestId('afar-state-overlay')).toBeNull();
    expect(screen.getByTestId('afar-remote-host').querySelector('.afar-stage-frame')?.getAttribute('data-afar-live')).toBe('true');

    // Tap Stage-1 '全屏' -> transitions to fullscreen & passes full-viewport bounds to native updateBounds
    updateBoundsSpy.mockClear();
    await fireEvent.click(screen.getByTestId('afar-hud-presentation-toggle'));
    await waitFor(() => {
      expect(screen.getByTestId('afar-remote-host').getAttribute('data-presentation')).toBe('fullscreen');
    });
    expect(setPresSpy).toHaveBeenCalledWith('fullscreen');
    expect(updateBoundsSpy).toHaveBeenCalledWith(expect.objectContaining({ x: 0, y: 0 }));

    // afar_stage.css keeps transparent Z1 cutout when live
    const afarCss = fs.readFileSync(path.resolve(__dirname, '../components/workbench/workbench/afar_stage.css'), 'utf8');
    expect(afarCss).toContain(".afar-stage-frame[data-afar-live='true']");
    expect(afarCss).toContain('background: transparent;');
    view.unmount();
  });

  it('QA R2 P0-3 FE: remoteDeskStore tears down native surface via closeSession on fatalError and dismissViewerUnavailable', async () => {
    const fatalSink: { cb: ((err: { code: string; message: string }) => void) | null } = { cb: null };
    const closeSessionSpy = vi.fn().mockResolvedValue({ ok: true });
    mockHostBridge({
      isControlOnly: true,
      hostPlatform: 'android',
      nativeRemoteDesk: {
        openSession: vi.fn().mockResolvedValue({ ok: true }),
        updateBounds: vi.fn().mockResolvedValue(undefined),
        setPresentationMode: vi.fn().mockResolvedValue({ ok: true }),
        setInputMode: vi.fn().mockResolvedValue({ ok: true }),
        setAudio: vi.fn().mockResolvedValue({ ok: true }),
        sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
        closeSession: closeSessionSpy,
        onMetrics: vi.fn(() => () => {}),
        onFatalError: vi.fn((cb: NonNullable<typeof fatalSink.cb>) => {
          fatalSink.cb = cb;
          return () => { fatalSink.cb = null; };
        }),
      },
    });
    mockRpcTransport(async (rpcReq) => {
      const { method } = decodeReq(rpcReq);
      if (method === 'dev.remote.status') return { ok: true, result: { ok: true, allow_desktop_takeover: true, displays: DISPLAYS } };
      if (method === 'dev.remote_control.policy') return { ok: true, result: { ok: true, allow_desktop_takeover: true } };
      return {
        ok: true,
        result: {
          ok: true, session_id: '0011223344556677', host_device_id: 'dev_mac_primary', host_os: 'darwin',
          protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256',
          master_key_b64: 'CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC=', ticket_expires_at_ms: Date.now() + 60_000,
          host_addrs: ['192.168.50.7'], video_port: 51200, input_port: 51201, audio_port: 51202,
          audio_down: true, audio_up_available: false, display_id: 1, width: 1280, height: 720, fps: 30,
          chroma444: false, no_cursor: false, input_mode: 'human_exclusive', view_profile: 'mini',
          clipboard_sync: false, transport_mode: 'direct_udp', displays: DISPLAYS,
        },
      };
    });

    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev_mac_primary',
      hostDeviceName: 'Mac Mini Primary',
      viewerDeviceId: 'dev_mobile_ctrl',
      viewerName: 'Phone',
      viewerFormFactor: 'phone',
      presentation: 'mini_centered',
    });

    // 1) Native fatal error MUST invoke closeSession('fatal_error') so transparent WebView/Z1 surface tears down cleanly
    fatalSink.cb?.({ code: 'AFV6_HANDSHAKE_TIMEOUT', message: 'timeout' });
    expect(closeSessionSpy).toHaveBeenCalledWith('fatal_error');
    expect(remoteDeskStore.state.errorCode).toBe('AFV6_HANDSHAKE_TIMEOUT');

    // 2) dismissViewerUnavailable MUST invoke closeSession('viewer_unavailable') and reset state
    closeSessionSpy.mockClear();
    remoteDeskStore.state = { ...remoteDeskStore.state, errorCode: 'BF_AFAR_VIEWER_UNAVAILABLE' };
    remoteDeskStore.dismissViewerUnavailable();
    expect(closeSessionSpy).toHaveBeenCalledWith('viewer_unavailable');
    expect(remoteDeskStore.state.errorCode).toBeNull();
    expect(remoteDeskStore.state.transport).toBe('idle');
  });

  it('QA R2 P1-1: unmounting TakeoverSurface while fullscreen leaves ZERO zombie DOM nodes in document.body', async () => {
    mockRpcTransport(async (req) => {
      const dec = decodeReq(req);
      if (dec.method === 'dev.remote_control.policy') return { ok: true, result: { allow_desktop_takeover: true } };
      return { ok: true, result: { ok: true } };
    });

    // Case A: Direct Svelte unmount while fullscreen === true
    const hostA = document.createElement('div');
    document.body.appendChild(hostA);
    const viewA = render(TakeoverSurface, { target: hostA, props: { projId: 1, targetDeviceId: 'dev_mac_primary' } });
    await fireEvent.click(screen.getByTestId('takeover-fullscreen-btn'));
    await waitFor(() => expect(screen.getByTestId('takeover-surface').parentElement).toBe(document.body));
    viewA.unmount();
    expect(document.body.querySelector('[data-testid="takeover-surface"]')).toBeNull();
    hostA.remove();

    // Case B: Parent container detached BEFORE Svelte unmount while fullscreen === true (stale anchor.isConnected === false)
    const hostB = document.createElement('div');
    document.body.appendChild(hostB);
    const viewB = render(TakeoverSurface, { target: hostB, props: { projId: 1, targetDeviceId: 'dev_mac_primary' } });
    await fireEvent.click(screen.getByTestId('takeover-fullscreen-btn'));
    await waitFor(() => expect(screen.getByTestId('takeover-surface').parentElement).toBe(document.body));
    hostB.remove();
    viewB.unmount();
    expect(document.body.querySelector('[data-testid="takeover-surface"]')).toBeNull();
  });

  it('QA R2 P2: terminal write queue disposeTerm isolates sibling sessions and disposeAll cancels pending timers cleanly', async () => {
    const writes: Array<{ termId: number; data: string }> = [];
    const queue = createTerminalWriteQueue(
      async (termId, data) => { writes.push({ termId, data }); },
      { batchDelayMs: 30 },
    );
    queue.enqueue(1, 'drop_me');
    queue.enqueue(2, 'keep_me');
    queue.disposeTerm(1);
    await new Promise((r) => setTimeout(r, 45));
    expect(writes).toEqual([{ termId: 2, data: 'keep_me' }]);

    queue.enqueue(2, 'cancel_on_dispose_all');
    queue.disposeAll();
    await new Promise((r) => setTimeout(r, 45));
    expect(writes).toEqual([{ termId: 2, data: 'keep_me' }]);
  });
});
