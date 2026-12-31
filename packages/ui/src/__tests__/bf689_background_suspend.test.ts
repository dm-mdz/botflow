import { cleanup, render } from '@testing-library/svelte';
import { flushSync } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { createAppCoreCoordinator, mountAppLifecycle } from '../app/app_lifecycle';
import { clientDiagRing } from '../lib/client_diag_ring';
import { VoiceSessionController } from '../components/chat/voice_session_controller';
import { rpcClient } from '../rpc/client';
import { WS_KEEPALIVE_IDLE_MS, WS_PING_PROBE_TIMEOUT_MS } from '../rpc/ws_keepalive';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { minuteClock } from '../bindings/minute_clock.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { startReconnectReconcile } from '../bindings/reconnect_reconcile';
import { routerStore } from '../bindings/router.svelte';
import { secondClock } from '../bindings/second_clock.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { StreamDeltaBatcher } from '../bindings/stream_batcher';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import ChatPane from '../components/chat/ChatPane.svelte';
import { mockRpcTransport } from './test_harness';

class FakeWebSocket {
  static OPEN = 1; static CONNECTING = 0; static CLOSING = 2; static CLOSED = 3;
  static instances: FakeWebSocket[] = [];
  readyState = FakeWebSocket.OPEN;
  sent: string[] = [];
  closed = false;
  onopen: (() => void) | null = null;
  onmessage: ((ev: { data: string }) => void) | null = null;
  onclose: ((ev: { code?: number; reason?: string }) => void) | null = null;
  onerror: (() => void) | null = null;
  constructor(_url: string) { FakeWebSocket.instances.push(this); }
  send(data: string): void { this.sent.push(data); }
  close(): void { this.closed = true; this.readyState = FakeWebSocket.CLOSED; }
  parsedSent(): Array<{ id: number; method: string }> {
    return this.sent.map((raw) => JSON.parse(raw) as { id: number; method: string });
  }
}

function authSocket(sock: FakeWebSocket): void {
  sock.onopen?.();
  const hello = sock.parsedSent().find((f) => f.method === 'dm.hello');
  expect(hello).toBeDefined();
  sock.onmessage?.({ data: JSON.stringify({ id: hello!.id, ok: true }) });
}

function setDocHidden(hidden: boolean): () => void {
  const prev = Object.getOwnPropertyDescriptor(Document.prototype, 'hidden');
  Object.defineProperty(document, 'hidden', { configurable: true, get: () => hidden });
  return () => {
    if (prev) Object.defineProperty(Document.prototype, 'hidden', prev);
    else delete (document as unknown as Record<string, unknown>).hidden;
  };
}

function makeFakeAudioEnv() {
  const stopTrack = vi.fn();
  const closeCtx = vi.fn(async () => undefined);
  const track = { kind: 'audio', stop: stopTrack, addEventListener: vi.fn(), removeEventListener: vi.fn() };
  const stream = { getTracks: () => [track], getAudioTracks: () => [track] } as unknown as MediaStream;
  const node = { connect: vi.fn(), disconnect: vi.fn(), gain: { value: 0 }, onaudioprocess: null, fftSize: 256, getFloatTimeDomainData: vi.fn() };
  class FakeAudioCtx {
    state = 'running'; sampleRate = 16000; destination = {};
    resume = vi.fn(async () => undefined); close = closeCtx;
    createMediaStreamSource = () => node; createScriptProcessor = () => node;
    createAnalyser = () => node; createGain = () => node;
  }
  return { stopTrack, closeCtx, stream, FakeAudioCtx };
}

describe('BF-689 Track A: iPad/Desktop background suspend, zero-drain & mic release', () => {
  const origWs = globalThis.WebSocket; const origHost = window.bfHost;
  const origMedia = navigator.mediaDevices; const origAudioCtx = (globalThis as Record<string, unknown>).AudioContext;

  afterEach(() => {
    cleanup(); rpcClient.disconnectPush();
    streamStore.setDocumentHidden(false); streamStore.resetForHostSwitch();
    minuteClock.stop(); controlPrimaryRedirector.stop(); controlPrimaryRedirector.reset();
    document.documentElement.classList.remove('bf-window-hidden', 'bf-doc-hidden');
    vi.useRealTimers(); vi.restoreAllMocks(); mockRpcTransport(null); clientDiagRing.reset();
    FakeWebSocket.instances = [];
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = origWs;
    window.bfHost = origHost;
    delete (window as unknown as Record<string, unknown>).__BF_TABLET_BOOT__;
    Object.defineProperty(navigator, 'mediaDevices', { configurable: true, value: origMedia });
    (globalThis as Record<string, unknown>).AudioContext = origAudioCtx;
  });

  it('PAD-01..03: tablet background silently suspends WS, clears timers/polls/batcher/self-heal for 120s, and resumes cleanly once', async () => {
    vi.useFakeTimers();
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeWebSocket as unknown as typeof WebSocket;
    window.bfHost = { isControlOnly: true, hostPlatform: 'ipad', windowChromeStyle: 'linux' };

    const fsMod = await import(/* @vite-ignore */ ['node', 'fs'].join(':'));
    const pathMod = await import(/* @vite-ignore */ ['node', 'path'].join(':'));
    const cwd = (globalThis as unknown as { process: { cwd: () => string } }).process.cwd();
    const shimSrc = fsMod.readFileSync(pathMod.resolve(cwd, '../../clients/mobile_shells/bridge/bf_mobile_host_shim.js'), 'utf8');
    (window as unknown as Record<string, unknown>).__BF_TABLET_BOOT__ = {
      hostPlatform: 'ipad', apiBaseUrl: 'http://192.168.1.10:5665',
      wsUrl: 'ws://192.168.1.10:5665/ws', authToken: 'tok_bf689',
    };
    new Function(shimSrc)(); delete (window.bfHost as Record<string, unknown>).nativeHttpRequest;
    const win = window as unknown as Record<string, () => void>;

    workspaceStore.projects = [normalizeProject({ id: 1, name: 'BF', work_dir: '/repo', manager_bot_id: 101 })];
    workspaceStore.bots = [normalizeBot({ id: 101, name: 'Bot', proj_id: 1, dm_conv_id: 68901 })];
    chatStore.conversations = [{ id: 68901, projId: 1, title: 'DM', isGroup: false, dissolved: false, memberBotIds: [101] }];
    presenceStore.ingestTopicBot({ bot_id: 101, presence_seq: 1, state: 'THINKING', active_conv_id: 68901 });
    clusterStore.status = {
      ...clusterStore.status, role: 'FOLLOWER_SYNCED', localDeviceId: 'dev_ipad', primaryDeviceId: 'dev_mac',
    };
    routerStore.activePane = 'chat';
    routerStore.projId = 1;
    routerStore.convId = 68901;

    const rpcCalls: string[] = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push(req.method);
      if (req.method === 'chat.snapshot') return { ok: true, result: { projects: [], bots: [], presences: [] } };
      if (req.method === 'chat.stream.resume') return { ok: true, result: { active: false, active_streams: [] } };
      return { ok: true, result: { items: [], tasks: [] } };
    });

    const coordinator = createAppCoreCoordinator({ onSyncedProject: () => {} });
    const unmountLife = mountAppLifecycle({
      coordinator, needsInitialPair: false, getAppEl: () => undefined, getActiveProjId: () => 1,
      onToggleSidebar: () => {}, onOpenWorkbenchTab: () => {},
      onApplyResponsiveWidth: () => {}, onWindowHiddenChange: () => {},
    });
    const stopReconcile = startReconnectReconcile();
    const unsubSec = secondClock.subscribe();
    minuteClock.start();
    const connStates: string[] = [];
    const unsubConn = rpcClient.onConnState((st) => connStates.push(st));
    const batchFlushes: number[] = [];
    const batcher = new StreamDeltaBatcher((cid) => batchFlushes.push(cid));

    const s1 = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!;
    authSocket(s1);
    const healSpy = vi.spyOn(streamStore, 'requestVisibleBusySelfHealResume').mockReturnValue(true);
    render(ChatPane, { projId: 1, convId: 68901, paneVisible: true });
    flushSync();

    // Arm keepalive probeTimer before backgrounding; reset counters before entering background.
    rpcClient.nudgeOnForeground({ forceProbe: true });
    expect(s1.parsedSent().filter((f) => f.method === 'dm.ping')).toHaveLength(1);
    rpcCalls.length = 0;
    healSpy.mockClear();

    const wsBeforeBg = FakeWebSocket.instances.length;
    const secBeforeBg = secondClock.nowMs; const minBeforeBg = minuteClock.nowMs;
    win.__bfTabletDidEnterBackground(); batcher.setDocumentHidden(true); flushSync();

    expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(true);
    expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(true);
    expect(s1.closed).toBe(true);
    expect(connStates.at(-1)).not.toBe('offline');
    const bgEvs = clientDiagRing.snapshot().filter((e) => e.ev === 'WS_BG_SUSPEND');
    expect(bgEvs).toHaveLength(1);
    expect(bgEvs[0]?.fields).toMatchObject({ reason: 'bg_suspend', control_only: 1 });
    clientDiagRing.record('CLI_WS', 6, 'WS_BG_SUSPEND', { reason: 'bg_suspend', control_only: 1 }, { coalesceKey: 'ws_bg_suspend' });
    expect(clientDiagRing.getStats().suppressed).toBeGreaterThanOrEqual(1);

    // Background hazards + 120s timer advancement must produce ZERO WS/RPC/batcher/self-heal/clock wakeups.
    batcher.enqueue(68901, 'text', 'queued-in-bg', { turn_id: 1, msg_id: 1 });
    window.dispatchEvent(new Event('online'));
    coordinator.scheduleSyncAppliedRefresh();
    vi.advanceTimersByTime(120_000);
    await Promise.resolve();

    expect(FakeWebSocket.instances.length).toBe(wsBeforeBg);
    expect(rpcCalls).toEqual([]);
    expect(healSpy).not.toHaveBeenCalled();
    expect(batchFlushes).toEqual([]);
    expect(secondClock.nowMs).toBe(secBeforeBg);
    expect(minuteClock.nowMs).toBe(minBeforeBg);
    expect(clientDiagRing.snapshot().filter((e) => e.ev === 'WS_PING_TIMEOUT')).toHaveLength(0);

    // Foreground resume via shim restores DOM classes, flushes batcher once, and opens exactly 1 WS.
    win.__bfTabletDidBecomeActive();
    batcher.setDocumentHidden(false);
    expect(FakeWebSocket.instances.length).toBe(wsBeforeBg + 1);
    authSocket(FakeWebSocket.instances[wsBeforeBg]!);
    vi.advanceTimersByTime(600);
    await Promise.resolve();

    expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(false);
    expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(false);
    expect(batchFlushes).toEqual([68901]);
    expect(rpcCalls.length).toBeGreaterThan(0);

    unsubConn(); unsubSec(); minuteClock.stop(); stopReconcile(); unmountLife();
  });

  it('PAD-04 (BF-867): VoiceSessionController (desktop_mic & remote_pcm) stops & cancels cleanly within <100ms on bf-tablet-background / pagehide / visibilitychange', async () => {
    const rpcLog: string[] = [];
    let sessionSeq = 6890;
    mockRpcTransport(async (req) => {
      rpcLog.push(req.method);
      if (req.method === 'voice.session.start') return { ok: true, result: { ok: true, session_id: ++sessionSeq } };
      if (req.method === 'voice.session.cancel') return { ok: true, result: { ok: true, cancelled: true } };
      return { ok: true, result: { ok: true } };
    });

    // 1) Desktop mode -> pagehide triggers immediate cancel (5726)
    window.bfHost = { isControlOnly: false, hostPlatform: 'desktop' };
    const deskCtrl = new VoiceSessionController({});
    await deskCtrl.start({ convId: 0, language: 'zh', cancelOnBackground: true });
    expect(deskCtrl.isRecording).toBe(true);
    window.dispatchEvent(new Event('pagehide'));
    expect(deskCtrl.isRecording).toBe(false);
    deskCtrl.destroy();

    // 2) Tablet/mobile mode -> bf-tablet-background triggers immediate nativeMicStop + 5726
    const nativeStop = vi.fn(async () => ({ ok: true }));
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      nativeMicStart: vi.fn(async () => ({ ok: true })),
      nativeMicStop: nativeStop,
    };
    const tabCtrl = new VoiceSessionController({});
    await tabCtrl.start({ convId: 0, language: 'zh', cancelOnBackground: true });
    expect(tabCtrl.isRecording).toBe(true);
    const t0 = performance.now();
    window.dispatchEvent(new CustomEvent('bf-tablet-background'));
    expect(performance.now() - t0).toBeLessThan(100);
    expect(tabCtrl.isRecording).toBe(false);
    expect(nativeStop).toHaveBeenCalledTimes(1);
    tabCtrl.destroy();

    // 3) Tablet/mobile mode -> document visibilitychange(hidden) triggers immediate stop
    const visCtrl = new VoiceSessionController({});
    await visCtrl.start({ convId: 0, language: 'zh', cancelOnBackground: true });
    expect(visCtrl.isRecording).toBe(true);
    const restoreHidden = setDocHidden(true);
    document.dispatchEvent(new Event('visibilitychange'));
    restoreHidden();
    expect(visCtrl.isRecording).toBe(false);
    expect(nativeStop).toHaveBeenCalledTimes(2);
    expect(rpcLog.filter((m) => m === 'voice.session.cancel').length).toBeGreaterThanOrEqual(3);
    visCtrl.destroy();
  });

  it('Desktop (!isControlOnlyHost) keeps local WS open when hidden while pausing keepalive timers', () => {
    vi.useFakeTimers();
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeWebSocket as unknown as typeof WebSocket;
    window.bfHost = { isControlOnly: false, hostPlatform: 'desktop', windowChromeStyle: 'mac' };

    rpcClient.connectPush();
    const s1 = FakeWebSocket.instances[0]!;
    authSocket(s1);
    rpcClient.nudgeOnForeground({ forceProbe: true });
    expect(s1.parsedSent().filter((f) => f.method === 'dm.ping')).toHaveLength(1);

    rpcClient.setDocumentHidden(true);
    expect(s1.closed).toBe(false);
    vi.advanceTimersByTime(WS_KEEPALIVE_IDLE_MS + WS_PING_PROBE_TIMEOUT_MS + 10_000);
    expect(s1.closed).toBe(false);
    expect(clientDiagRing.snapshot().filter((e) => e.ev === 'WS_PING_TIMEOUT')).toHaveLength(0);
    expect(clientDiagRing.snapshot().filter((e) => e.ev === 'WS_BG_SUSPEND')).toHaveLength(0);
  });

  it('BF-689 RC4c: x3 overlapping powerHidden + document.hidden never clears hidden classes or resumes RPC/stream/redirector/bootstrap prematurely', async () => {
    let powerCb: ((hidden: boolean) => void) | null = null;
    window.bfHost = {
      isControlOnly: false,
      hostPlatform: 'desktop',
      windowChromeStyle: 'linux',
      onPowerVisibility: (cb: (hidden: boolean) => void) => {
        powerCb = cb;
        return () => { powerCb = null; };
      },
    };
    const rpcHiddenSpy = vi.spyOn(rpcClient, 'setDocumentHidden');
    const streamHiddenSpy = vi.spyOn(streamStore, 'setDocumentHidden');
    const resumeSpy = vi.spyOn(controlPrimaryRedirector, 'onForegroundResume').mockImplementation(() => undefined);
    const coordinator = createAppCoreCoordinator({ onSyncedProject: () => undefined });
    const bootSpy = vi.spyOn(coordinator, 'bootstrapCoreData').mockResolvedValue();

    let restoreDoc = setDocHidden(false);
    const hiddenEvents: boolean[] = [];
    const unmountLife = mountAppLifecycle({
      coordinator,
      needsInitialPair: true,
      getAppEl: () => undefined,
      getActiveProjId: () => 0,
      onToggleSidebar: () => undefined,
      onOpenWorkbenchTab: () => undefined,
      onApplyResponsiveWidth: () => undefined,
      onWindowHiddenChange: (h) => hiddenEvents.push(h),
    });
    expect(powerCb).not.toBeNull();

    try {
      for (let iter = 0; iter < 3; iter += 1) {
        // Case A: Minimized (document.hidden=true) + suspend/lock (powerHidden=true) -> resume (powerHidden=false) MUST stay hidden until visibilitychange!
        restoreDoc();
        restoreDoc = setDocHidden(true);
        document.dispatchEvent(new Event('visibilitychange'));
        powerCb!(true);
        rpcHiddenSpy.mockClear();
        streamHiddenSpy.mockClear();
        resumeSpy.mockClear();
        bootSpy.mockClear();

        powerCb!(false);
        expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(true);
        expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(true);
        expect(rpcHiddenSpy).toHaveBeenLastCalledWith(true);
        expect(streamHiddenSpy).toHaveBeenLastCalledWith(true);
        expect(resumeSpy).not.toHaveBeenCalled();
        expect(bootSpy).not.toHaveBeenCalled();
        expect(hiddenEvents.at(-1)).toBe(true);

        // Now user un-minimizes window -> visibilitychange clears document.hidden=false -> resumes!
        restoreDoc();
        restoreDoc = setDocHidden(false);
        document.dispatchEvent(new Event('visibilitychange'));
        expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(false);
        expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(false);
        expect(rpcHiddenSpy).toHaveBeenLastCalledWith(false);
        expect(streamHiddenSpy).toHaveBeenLastCalledWith(false);
        expect(resumeSpy).toHaveBeenCalledTimes(1);
        expect(hiddenEvents.at(-1)).toBe(false);

        // Case B: Visible (document.hidden=false) + screen locked (powerHidden=true) -> focus & visibilitychange MUST stay hidden until powerHidden=false!
        powerCb!(true);
        rpcHiddenSpy.mockClear();
        streamHiddenSpy.mockClear();
        resumeSpy.mockClear();

        window.dispatchEvent(new Event('focus'));
        document.dispatchEvent(new Event('visibilitychange'));
        expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(true);
        expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(true);
        expect(rpcHiddenSpy).toHaveBeenLastCalledWith(true);
        expect(streamHiddenSpy).toHaveBeenLastCalledWith(true);
        expect(resumeSpy).not.toHaveBeenCalled();
        expect(hiddenEvents.at(-1)).toBe(true);

        // Unlock clears powerHidden=false -> resumes!
        powerCb!(false);
        expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(false);
        expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(false);
        expect(rpcHiddenSpy).toHaveBeenLastCalledWith(false);
        expect(streamHiddenSpy).toHaveBeenLastCalledWith(false);
        expect(resumeSpy).toHaveBeenCalledTimes(1);
        expect(hiddenEvents.at(-1)).toBe(false);
      }
    } finally {
      restoreDoc();
      unmountLife();
      coordinator.dispose();
    }
  });
});
