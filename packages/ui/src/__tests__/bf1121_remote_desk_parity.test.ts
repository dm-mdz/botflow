import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { tick } from 'svelte';
import type { RpcTransportRequest } from '../rpc/client';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { ROLE_TIER } from '@botflow/core/protocol';
import AfarRemoteHost from '../components/workbench/workbench/AfarRemoteHost.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const decoder = new TextDecoder();
function decodeParams(req: RpcTransportRequest): Record<string, unknown> {
  try {
    return (JSON.parse(decoder.decode(req.bodyBytes)) as { params?: Record<string, unknown> }).params ?? {};
  } catch {
    return {};
  }
}

const DISPLAYS = [
  { display_id: 1, name: 'Studio 5K', width: 2560, height: 1440, is_primary: true, refresh_hz: 60 },
];

describe('BF-1121 Wave 1 FE-W1-B: Zero-Strip Bridge, Kill Double-HUD, Escape Pass-Through, Audio/Mic/Shortcuts & BF-1122', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    remoteDeskStore.reset();
    mockHostBridge(null);
    delete (window as unknown as Record<string, unknown>).__BF_TABLET_BOOT__;
    clusterStore.nodes = [
      {
        deviceId: 'dev-mac-1', name: 'Mac Mini Studio', osLabel: 'macOS', online: true, isPrimary: true,
        isLocal: false, rttMs: 4, deviceFormFactor: 'desktop', roleTier: ROLE_TIER.WORKSTATION,
        harnessCaps: {}, remoteControlAllowed: true,
      },
    ];
    clusterStore.status = { ...clusterStore.status, localDeviceId: 'dev-iphone', primaryDeviceId: 'dev-mac-1' };
  });

  afterEach(() => {
    cleanup();
    remoteDeskStore.reset();
    mockHostBridge(null);
    delete (window as unknown as Record<string, unknown>).__BF_TABLET_BOOT__;
    vi.restoreAllMocks();
  });

  it('kills Double-HUD on modal-native iOS/iPadOS, opens directly at full resolution (no_cursor=true), and surfaces ax_trusted=false banner', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    const openNative = vi.fn().mockResolvedValue({
      ok: true, sessionId: 'sess_ios_1121', modalPresentation: true, presentation: 'fullscreen', viewProfile: 'full', connectedAddr: '192.168.50.7',
    });
    mockHostBridge({
      hostPlatform: 'ios',
      formFactor: 'phone',
      isControlOnly: true,
      remoteDeskModalPresentation: true,
      nativeRemoteDesk: {
        openSession: openNative,
        updateBounds: vi.fn().mockResolvedValue(undefined),
        setInputMode: vi.fn().mockResolvedValue({ ok: true }),
        setAudio: vi.fn().mockResolvedValue({ ok: true }),
        sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
        closeSession: vi.fn().mockResolvedValue({ ok: true }),
      },
    } as never);
    mockRpcTransport(async (req) => {
      const params = decodeParams(req);
      rpcCalls.push({ method: req.method, params });
      if (req.method === 'dev.remote.status') {
        return {
          ok: true,
          result: {
            ok: true, host_device_id: 'dev-mac-1', host_os: 'darwin', allow_desktop_takeover: true, displays: DISPLAYS,
            capabilities: { ax_trusted: params.request_permissions ? true : false, screen_capture: true, native_touch: false, virtual_display: true, audio_up_available: true, host_os: 'darwin' },
          },
        };
      }
      if (req.method === 'dev.remote_control.policy') return { ok: true, result: { ok: true, allow_desktop_takeover: true } };
      if (req.method === 'dev.remote.session.open') {
        return {
          ok: true,
          result: {
            ok: true, session_id: 'sess_ios_1121', host_device_id: 'dev-mac-1', host_os: 'darwin',
            protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256',
            master_key_b64: 'KEY_IOS_1121', ticket_expires_at_ms: Date.now() + 30_000,
            host_addrs: ['192.168.50.7'], video_port: 51200, input_port: 51201, audio_port: 51202,
            audio_down: true, audio_up_available: true, display_id: 1, width: 2560, height: 1440, fps: 60,
            chroma444: false, no_cursor: true, input_mode: 'human_exclusive', displays: DISPLAYS,
            view_profile: 'full', clipboard_sync: false, transport_mode: 'direct_udp',
            capabilities: { ax_trusted: false, screen_capture: true, screen_locked: false, native_touch: false, virtual_display: true, audio_up_available: true, host_os: 'darwin' },
            perm_ax: false, perm_hint: 'macos_accessibility_required',
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    render(AfarRemoteHost);
    const res = await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac-1', hostDeviceName: 'Mac Mini Studio', viewerDeviceId: 'dev-iphone', viewerName: 'iPhone',
    });
    expect(res).toEqual({ ok: true, sessionId: 'sess_ios_1121' });
    await tick();

    // Opened directly at full-res (NOT blurry 720p@30fps mini)
    const openCall = rpcCalls.find((c) => c.method === 'dev.remote.session.open');
    expect(openCall?.params).toMatchObject({ view_profile: 'full', max_width: 2560, max_height: 1440, fps: 60, no_cursor: true });
    expect(openNative.mock.calls[0]?.[0]).toMatchObject({ hostOs: 'darwin', hostName: 'Mac Mini Studio', nativeTouch: false, audioUpAvailable: true });

    // ZERO duplicate HTML backdrop or AfarStageHud mounted behind AFStreamViewController!
    expect(screen.queryByTestId('afar-remote-host')).toBeNull();
    expect(screen.queryByTestId('afar-stage-hud')).toBeNull();

    // capabilities.ax_trusted=false surfaces immediate actionable banner + 6440 request_permissions trigger
    const permBanner = screen.getByTestId('afar-perm-banner');
    expect(permBanner.textContent).toMatch(/辅助功能|Accessibility/);
    await fireEvent.click(screen.getByTestId('afar-perm-request-btn'));
    await waitFor(() => expect(rpcCalls.some((c) => c.method === 'dev.remote.status' && c.params.request_permissions === true && c.params.permission === 'accessibility')).toBe(true));
    await waitFor(() => expect(screen.queryByTestId('afar-perm-banner')).toBeNull());

    // QA R2 P1-4: iOS native Mic toggle ('bf-remote-desk-audio-set') invokes remoteDeskStore.setAudioUp -> RPC 6439!
    window.dispatchEvent(new CustomEvent('bf-remote-desk-audio-set', {
      detail: { audioDown: true, audioUp: true, source: 'native_hud', sessionId: 'sess_ios_1121' },
    }));
    await waitFor(() => expect(rpcCalls.some((c) => c.method === 'dev.remote.input.policy' && c.params.audio_up === true && c.params.session_id === 'sess_ios_1121')).toBe(true));
    expect(remoteDeskStore.audioUp).toBe(true);

    window.dispatchEvent(new CustomEvent('bf-remote-desk-audio-set', {
      detail: { audioDown: true, audioUp: false, source: 'native_hud', sessionId: 'sess_ios_1121' },
    }));
    await waitFor(() => expect(rpcCalls.some((c) => c.method === 'dev.remote.input.policy' && c.params.audio_up === false && c.params.session_id === 'sess_ios_1121')).toBe(true));
    expect(remoteDeskStore.audioUp).toBe(false);
  });

  it('keeps Escape pass-through on Afar (never disconnects) while closing CDP, fixes speaker icons + mic toggle, and wires Android/OHOS keyboard & Mac/Win shortcuts', async () => {
    const setSoftKeyboard = vi.fn().mockResolvedValue({ ok: true });
    const pushKey = vi.fn().mockResolvedValue({ ok: true });
    const setAudio = vi.fn().mockResolvedValue({ ok: true });
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];

    mockHostBridge({
      hostPlatform: 'android',
      formFactor: 'phone',
      isControlOnly: true,
      nativeRemoteDesk: {
        openSession: vi.fn().mockResolvedValue({ ok: true }),
        updateBounds: vi.fn().mockResolvedValue(undefined),
        setPresentationMode: vi.fn().mockResolvedValue({ ok: true }),
        setInputMode: vi.fn().mockResolvedValue({ ok: true }),
        setAudio,
        sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
        closeSession: vi.fn().mockResolvedValue({ ok: true }),
        setSoftKeyboard,
        pushKey,
      },
    });
    mockRpcTransport(async (req) => {
      const params = decodeParams(req);
      rpcCalls.push({ method: req.method, params });
      if (req.method === 'dev.remote.status') return { ok: true, result: { ok: true, host_device_id: 'dev-mac-1', host_os: 'darwin', allow_desktop_takeover: true, displays: DISPLAYS } };
      if (req.method === 'dev.remote_control.policy') return { ok: true, result: { ok: true, allow_desktop_takeover: true } };
      if (req.method === 'dev.remote.session.open') {
        return {
          ok: true,
          result: {
            ok: true, session_id: 'sess_and_1121', host_device_id: 'dev-mac-1', host_os: 'darwin',
            protocol: 'af_direct_proto_v6', cipher: 'chacha20-poly1305', hkdf: 'hkdf-sha256',
            master_key_b64: 'KEY_AND_1121', ticket_expires_at_ms: Date.now() + 30_000,
            host_addrs: ['192.168.50.7'], video_port: 51200, input_port: 51201, audio_port: 51202,
            audio_down: true, audio_up_available: true, display_id: 1, width: 1920, height: 1080, fps: 60,
            chroma444: false, no_cursor: true, input_mode: 'human_exclusive', displays: DISPLAYS,
            view_profile: 'full', clipboard_sync: false, transport_mode: 'direct_udp',
          },
        };
      }
      return { ok: true, result: { ok: true, session_id: 'sess_and_1121', input_mode: 'human_exclusive', audio_down: true, audio_up: true } };
    });

    const view = render(AfarRemoteHost);
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac-1', hostDeviceName: 'Mac Mini Studio', viewerDeviceId: 'dev-vivo', viewerName: 'vivo', presentation: 'fullscreen',
    });
    await tick();

    // Escape NEVER disconnects or steps down Afar!
    await fireEvent.keyDown(window, { key: 'Escape' });
    await tick();
    expect(screen.getByTestId('afar-remote-host').getAttribute('data-presentation')).toBe('fullscreen');

    // Expand HUD pill -> speaker SVG (volume-2, NOT music/eye-off), mic toggle, keyboard & Mac ⌘ shortcuts!
    await fireEvent.click(screen.getByTestId('afar-hud-pill'));
    await tick();
    const audioBtn = screen.getByTestId('afar-hud-audio-toggle');
    expect(audioBtn.querySelector('[data-icon="volume-2"]')).toBeTruthy();
    expect(audioBtn.querySelector('[data-icon="music"]')).toBeNull();
    expect(audioBtn.querySelector('[data-icon="eye-off"]')).toBeNull();

    await fireEvent.click(screen.getByTestId('afar-hud-mic-toggle'));
    await waitFor(() => expect(rpcCalls.some((c) => c.method === 'dev.remote.input.policy' && c.params.audio_up === true)).toBe(true));

    await fireEvent.click(screen.getByTestId('afar-hud-kb-btn'));
    expect(setSoftKeyboard).toHaveBeenCalledWith(true);

    await fireEvent.click(screen.getByTestId('afar-hud-shortcuts-btn'));
    await tick();
    expect(screen.getByTestId('afar-key-copy').textContent).toBe('⌘C');
    await fireEvent.click(screen.getByTestId('afar-key-copy'));
    expect(pushKey).toHaveBeenCalledWith('Meta+C');

    // Switch to CDP mode -> Escape DOES close CDP cleanly
    view.unmount();
    remoteDeskStore.reset();
    remoteDeskStore.beginCdpTakeover({ projId: 1, tabId: 't1', todoId: 'td1', peerId: 'dev-mac-1', hostDeviceName: 'Mac', reason: 'CAPTCHA' });
    render(AfarRemoteHost);
    await tick();
    expect(screen.getByTestId('afar-remote-host')).toBeTruthy();
    await fireEvent.keyDown(window, { key: 'Escape' });
    await waitFor(() => expect(screen.queryByTestId('afar-remote-host')).toBeNull());
  });

  it('verifies bf_mobile_host_shim.js zero-strip ticket forwarding, openSession return preservation, 7+ events & new bridge ops + BF-1122 CSS wrap', async () => {
    const repoRoot = path.resolve(__dirname, '../../../..');
    const shimSrc = fs.readFileSync(path.join(repoRoot, 'clients/mobile_shells/bridge/bf_mobile_host_shim.js'), 'utf8');
    const sentMsgs: Array<{ method: string; params: Record<string, unknown> }> = [];
    const ctx: Record<string, unknown> = {
      __BF_MOBILE_BOOT__: { hostPlatform: 'ios', formFactor: 'phone' },
      atob: (s: string) => Buffer.from(s, 'base64').toString('binary'),
      Buffer,
      console,
      webkit: {
        messageHandlers: {
          bfTabletBridge: {
            postMessage(raw: string) {
              const msg = JSON.parse(raw) as { id: string; method: string; params: Record<string, unknown> };
              sentMsgs.push({ method: msg.method, params: msg.params });
              const resp = msg.method === 'remote_desk.open_session'
                ? { ok: true, modalPresentation: true, presentation: 'fullscreen', viewProfile: 'full', connectedAddr: '192.168.50.7' }
                : { ok: true };
              (ctx.__bfHostResolve as (id: string, ok: boolean, data: unknown, err: unknown) => void)(msg.id, true, resp, null);
            },
          },
        },
      },
    };
    ctx.window = ctx;
    ctx.globalThis = ctx;
    vm.runInNewContext(shimSrc, ctx);

    const rd = (ctx.bfHost as { nativeRemoteDesk: Record<string, (...a: unknown[]) => unknown> }).nativeRemoteDesk;
    const openRes = await rd.openSession({
      sessionId: '0123456789abcdef', protocol: 'af_direct_proto_v6', masterKeyB64: 'K',
      ticketExpiresAtMs: 1899999999000, ticketTtlMs: 25000, hostAddrs: ['192.168.50.7'],
      videoPort: 51200, inputPort: 51201, audioPort: 51202, width: 2560, height: 1440, fps: 60,
      audioDown: true, audioUp: false, audioUpAvailable: true, inputMode: 'human_exclusive',
      hostOs: 'darwin', hostDeviceId: 'dev-mac-1', hostName: 'Mac Mini Studio',
      displayId: 2, displays: DISPLAYS, chroma444: true, noCursor: true,
      nativeTouch: false, supportsVirtualDisplay: true, hybridRelay: true,
      capabilities: { ax_trusted: true, screen_capture: true, native_touch: false, virtual_display: true },
      locale: 'en', useChineseUI: false, viewProfile: 'full', presentation: 'fullscreen',
    }, { x: 0, y: 0, width: 390, height: 844 });

    expect(openRes).toMatchObject({ ok: true, modalPresentation: true, presentation: 'fullscreen', viewProfile: 'full', connectedAddr: '192.168.50.7' });
    const forwardedTicket = (sentMsgs[0]?.params.ticket ?? {}) as Record<string, unknown>;
    expect(forwardedTicket).toMatchObject({
      ticketTtlMs: 25000, hostOs: 'darwin', hostName: 'Mac Mini Studio', chroma444: true, noCursor: true,
      audioUpAvailable: true, nativeTouch: false, supportsVirtualDisplay: true, hybridRelay: true, locale: 'en', useChineseUI: false,
    });

    // Verify new native bridge ops & all 7+ event hooks
    await rd.setSoftKeyboard(true);
    await rd.pushKey('Meta+C');
    await rd.pushText('hello');
    await rd.pushClipboard('clip');
    await rd.setTouchMode('direct_mouse');
    await rd.setOrientationMode('landscape');
    expect(sentMsgs.map((m) => m.method)).toEqual([
      'remote_desk.open_session', 'remote_desk.set_soft_keyboard', 'remote_desk.push_key',
      'remote_desk.push_text', 'remote_desk.push_clipboard', 'remote_desk.set_touch_mode', 'remote_desk.set_orientation_mode',
    ]);

    const got: string[] = [];
    rd.onReady(() => got.push('ready'));
    rd.onState(() => got.push('state'));
    rd.onPresentationRequested(() => got.push('pres'));
    rd.onDisplaySetRequested(() => got.push('disp'));
    rd.onExitRequested(() => got.push('exit'));
    rd.onSecInput(() => got.push('sec'));
    (ctx.__bfHostRemoteDeskReady as (p: unknown) => void)({ backend: 'vt' });
    (ctx.__bfHostRemoteDeskState as (p: unknown) => void)({ state: 'streaming' });
    (ctx.__bfHostRemoteDeskPresentation as (p: unknown) => void)({ mode: 'fullscreen' });
    (ctx.__bfHostRemoteDeskDisplaySet as (p: unknown) => void)({ displayId: 1, fps: 60 });
    (ctx.__bfHostRemoteDeskExit as (p: unknown) => void)({ reason: 'user_close' });
    (ctx.__bfHostRemoteDeskSecInput as (p: unknown) => void)({ active: true });
    expect(got).toEqual(['ready', 'state', 'pres', 'disp', 'exit', 'sec']);

    // BF-1122: home_task_board.css .bf-htb-acts flex-wrap: wrap
    const htbCss = fs.readFileSync(path.resolve(__dirname, '../shells/wide/home/home_task_board.css'), 'utf8');
    expect(htbCss).toMatch(/\.bf-htb-acts\s*\{[^}]*flex-wrap:\s*wrap/s);
  });
});
