import { createHash } from 'node:crypto';
import { EventEmitter } from 'node:events';
import fs from 'node:fs'; import os from 'node:os'; import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { CoreChildLike } from '../common/core-supervisor.js';
import type { BrowserWindowLike, WebContentsViewLike } from '../common/index.js';
import { IPC_CHANNELS } from '../common/ipc-bridge.js';
import { bootstrapShell } from '../common/main.js';
import { exposeBfHost } from '../common/preload.js';
import {
  AFAR_VIEWER_UNAVAILABLE_CODE,
  RemoteDeskHost,
  resolveAfarViewerBinary,
  verifyAfarViewerBinary,
} from '../common/remote-desk-host.js';
import { macPlatformAdapter } from '../plat/mac/window_mac.js';

const tmpDirs: string[] = [];
const mkTmp = (p: string) => { const d = fs.mkdtempSync(path.join(os.tmpdir(), p)); tmpDirs.push(d); return d; };
afterEach(() => { while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true }); });

function seedSignedViewer(platform: NodeJS.Platform, corruptHash = false) {
  const root = mkTmp(`bf823-${platform}-`);
  const resourcesDir = platform === 'darwin' ? path.join(root, 'BotFlow.app', 'Contents', 'Resources') : path.join(root, 'resources');
  const binPath = platform === 'darwin'
    ? path.join(root, 'BotFlow.app', 'Contents', 'Helpers', 'afar-viewer')
    : platform === 'win32'
      ? path.join(resourcesDir, 'bin', 'afar-viewer.exe')
      : path.join(resourcesDir, 'bin', 'afar-viewer');
  fs.mkdirSync(path.dirname(binPath), { recursive: true });
  fs.mkdirSync(resourcesDir, { recursive: true });
  const content = Buffer.from(`fake-afar-viewer-${platform}`);
  fs.writeFileSync(binPath, content, { mode: 0o755 });
  const sha = createHash('sha256').update(content).digest('hex');
  const relKey = platform === 'darwin' ? 'Contents/Helpers/afar-viewer' : platform === 'win32' ? 'resources/bin/afar-viewer.exe' : 'resources/bin/afar-viewer';
  fs.writeFileSync(path.join(resourcesDir, 'release-manifest.json'), JSON.stringify({ files: { [relKey]: corruptHash ? '0'.repeat(64) : sha } }));
  return { root, resourcesDir, binPath, sha };
}

function makeViewerSpawner() {
  const spawns: Array<{ cmd: string; args: string[]; windowsHide: boolean; stdinWrites: string[]; killed: boolean; ev: EventEmitter; stdout: EventEmitter }> = [];
  const spawnFn = (cmd: string, args: string[], opts: { windowsHide: true }): CoreChildLike => {
    const ev = new EventEmitter(), stdout = new EventEmitter(), stdinWrites: string[] = [];
    const rec = { cmd, args: [...args], windowsHide: opts.windowsHide, stdinWrites, killed: false, ev, stdout };
    spawns.push(rec);
    return {
      pid: 8800 + spawns.length,
      stdin: { write: (d: string) => { stdinWrites.push(d); }, end: vi.fn() },
      stdout: { on: (e, cb) => stdout.on(e, cb), resume: vi.fn() },
      stderr: { on: vi.fn(), resume: vi.fn() },
      kill: () => { rec.killed = true; queueMicrotask(() => ev.emit('exit', 0, 'SIGTERM')); return true; },
      on: (e, cb) => ev.on(e, cb), once: (e, cb) => ev.once(e, cb),
    };
  };
  return { spawns, spawnFn };
}

describe('BF-823 W1-DeskShell: RemoteDeskHost 3-OS signed afar-viewer, SHA-256 fail-closed & stdin ticket delivery', () => {
  it('resolves & SHA-256 verifies afar-viewer across macOS, Windows, and Linux (resources/bin/afar-viewer)', () => {
    for (const plat of ['darwin', 'win32', 'linux'] as const) {
      const { resourcesDir, binPath, sha } = seedSignedViewer(plat);
      const res = resolveAfarViewerBinary(resourcesDir, plat);
      expect(res.binaryPath).toBe(binPath);
      const ver = verifyAfarViewerBinary(resourcesDir, plat);
      expect(ver).toMatchObject({ ok: true, binaryPath: binPath, sha256: sha });
    }
  });

  it('fails closed with BF_AFAR_VIEWER_UNAVAILABLE when binary is missing or SHA-256 mismatches (0 CUA fallback)', async () => {
    const emptyRes = mkTmp('bf823-missing-');
    const { spawns, spawnFn } = makeViewerSpawner();
    const missingHost = new RemoteDeskHost({ resourcesDir: emptyRes, platform: 'linux', spawnFn });
    expect(await missingHost.openSession({ master_key_b64: 'secret' }, { x: 0, y: 0, width: 1280, height: 720 }))
      .toMatchObject({ ok: false, code: AFAR_VIEWER_UNAVAILABLE_CODE });
    expect(spawns).toHaveLength(0);

    const bad = seedSignedViewer('win32', true);
    const badHost = new RemoteDeskHost({ resourcesDir: bad.resourcesDir, platform: 'win32', spawnFn });
    expect(await badHost.openSession({ master_key_b64: 'secret' }, { x: 0, y: 0, width: 1280, height: 720 }))
      .toMatchObject({ ok: false, code: AFAR_VIEWER_UNAVAILABLE_CODE });
    expect(spawns).toHaveLength(0);
  });

  it('launches identically for Primary & Follower roles, sends ticket strictly over stdin (0 argv leak), supports setPresentationMode & terminates cleanly', async () => {
    for (const role of ['primary', 'follower'] as const) {
      const { resourcesDir } = seedSignedViewer('win32');
      const { spawns, spawnFn } = makeViewerSpawner();
      const metrics: Record<string, unknown>[] = [];
      const fatals: Array<{ code: string; message: string }> = [];
      const host = new RemoteDeskHost({
        resourcesDir, platform: 'win32', role, spawnFn,
        onMetrics: (m) => metrics.push(m), onFatalError: (e) => fatals.push(e),
      });

      const secret = 'TOP_SECRET_MASTER_KEY_B64_XYZ';
      expect(await host.openSession({ session_id: 's1', master_key_b64: secret }, { x: 10, y: 20, width: 1280, height: 720 })).toEqual({ ok: true });
      expect(spawns).toHaveLength(1);
      const s = spawns[0]!;
      expect(s.windowsHide).toBe(true);
      expect(s.args).toContain('--botflow-embed');
      expect(s.args).toContain(role);
      expect(s.args.join(' ')).not.toContain(secret);
      expect(s.stdinWrites[0]).toContain(secret);

      expect(await host.setPresentationMode('fullscreen')).toEqual({ ok: true });
      expect(host.currentPresentationMode).toBe('fullscreen');
      expect(s.stdinWrites.some((l) => l.includes('"op":"presentation"') && l.includes('"fullscreen"'))).toBe(true);

      await host.updateBounds({ x: 0, y: 0, width: 1920, height: 1080 });
      expect(await host.setInputMode('shared_yield')).toEqual({ ok: true });
      expect(await host.setAudio({ audioDown: true, audioUp: false })).toEqual({ ok: true });
      expect(await host.sendReleaseAll()).toEqual({ ok: true });

      s.stdout.emit('data', '{"type":"metrics","metrics":{"fps":60,"rttMs":12}}\n');
      expect(metrics).toEqual([{ fps: 60, rttMs: 12, decodeFps: 60 }]);

      expect(await host.closeSession('user_close')).toEqual({ ok: true });
      expect(s.killed).toBe(true);
      expect(host.isActive).toBe(false);
      expect(fatals).toHaveLength(0);
    }
  });

  it('wires preload nativeRemoteDesk IPC (main-sender-only) and kills viewer on renderer crash or app shutdown (0 orphans)', async () => {
    const { resourcesDir } = seedSignedViewer(process.platform);
    const { spawns, spawnFn } = makeViewerSpawner();
    const handlers = new Map<string, (e: unknown, ...a: unknown[]) => unknown>();
    const mainBus = new EventEmitter();
    const wcEv = new EventEmitter();
    const win: BrowserWindowLike = {
      webContents: {
        send: (ch, ...a) => { mainBus.emit(ch, {}, ...a); }, setZoomFactor: vi.fn(), getZoomFactor: () => 1,
        getURL: () => 'file:///ui/index.html', loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn(),
        on: (e, fn) => { wcEv.on(e, fn); },
      },
      contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
      show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(), minimize: vi.fn(),
      maximize: vi.fn(), unmaximize: vi.fn(), isMaximized: () => false, isMinimized: () => false,
      isDestroyed: () => false, close: vi.fn(), destroy: vi.fn(), on: vi.fn(),
    };
    const childEv = new EventEmitter();
    const fakeCore: CoreChildLike = {
      pid: 9901, stdin: { write: vi.fn(), end: vi.fn() },
      kill: () => { queueMicrotask(() => childEv.emit('exit', 0, 'SIGTERM')); return true; },
      on: (e, cb) => childEv.on(e, cb), once: (e, cb) => childEv.once(e, cb),
    };
    const running = bootstrapShell({
      app: { requestSingleInstanceLock: () => true, on: vi.fn(), quit: vi.fn(), getPath: () => mkTmp('bf823-ud-') },
      ipcMain: { handle: (ch, fn) => { handlers.set(ch, fn); } },
      createWindow: () => win, createView: () => ({ setBounds: vi.fn(), setVisible: vi.fn(), webContents: win.webContents }) as WebContentsViewLike,
      createTray: () => ({ setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() }),
      buildMenu: () => ({ popup: vi.fn() }), showErrorBox: vi.fn(),
      openFileDialog: async () => [], openDirDialog: async () => null, openExternalPath: async () => undefined,
      resourcesDir, preloadPath: '/p/preload.js', uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: macPlatformAdapter, skipManifestCheck: true, spawnCoreFn: () => fakeCore, spawnViewerFn: spawnFn, argv: [], disableBrowserBridge: true,
    });
    expect(running).not.toBeNull();

    // Non-main sender rejected fail-closed
    expect(await handlers.get(IPC_CHANNELS.remoteDeskOpen)?.({ sender: { bad: true } }, { session_id: 'x' }, { x: 0, y: 0, width: 100, height: 100 })).toMatchObject({ ok: false, code: 'DM_PERM' });

    const api = exposeBfHost(
      { exposeInMainWorld: vi.fn() },
      {
        invoke: async (ch, ...a) => handlers.get(ch)?.({ sender: win.webContents }, ...a),
        on: (c, fn) => { mainBus.on(c, fn); },
        removeListener: (c, fn) => { mainBus.off(c, fn); },
      },
      { windowChromeStyle: 'mac', apiBaseUrl: 'http://127.0.0.1:41689', wsUrl: 'ws://127.0.0.1:41689/ws', authToken: 't', isMainWindow: true },
    );
    expect(await api.nativeRemoteDesk!.openSession({ session_id: 's-ipc', master_key_b64: 'k' }, { x: 0, y: 0, width: 1280, height: 720 })).toEqual({ ok: true });
    expect(await api.nativeRemoteDesk!.setPresentationMode('fullscreen')).toEqual({ ok: true });
    expect(spawns).toHaveLength(1);

    // Renderer crash immediately terminates viewer (0 orphans)
    wcEv.emit('render-process-gone');
    await new Promise((r) => setTimeout(r, 15));
    expect(spawns[0]!.killed).toBe(true);

    // Re-open & verify shutdown() also cleans up viewer
    expect(await api.nativeRemoteDesk!.openSession({ session_id: 's-quit', master_key_b64: 'k2' }, { x: 0, y: 0, width: 1280, height: 720 })).toEqual({ ok: true });
    await running!.shutdown();
    expect(spawns[1]!.killed).toBe(true);
  });

  it('dispatches ready/state/presentation_requested/display_set_requested/exit_requested NDJSON events and forwards bounds.visible & parentHandle', async () => {
    const { resourcesDir } = seedSignedViewer('darwin');
    const { spawns, spawnFn } = makeViewerSpawner();
    const readyEvs: Record<string, unknown>[] = [];
    const stateEvs: Record<string, unknown>[] = [];
    const presEvs: string[] = [];
    const dispEvs: Record<string, unknown>[] = [];
    const exitEvs: string[] = [];

    const host = new RemoteDeskHost({
      resourcesDir, platform: 'darwin', spawnFn,
      onReady: (info) => readyEvs.push(info),
      onState: (st) => stateEvs.push(st),
      onPresentationRequested: (m) => presEvs.push(m),
      onDisplaySetRequested: (r) => dispEvs.push(r),
      onExitRequested: (why) => exitEvs.push(why),
    });

    expect(await host.openSession(
      { session_id: 's-ev', master_key_b64: 'SECRET_KEY' },
      { x: 10, y: 20, width: 960, height: 600, visible: false },
      '0x1234abcd',
    )).toEqual({ ok: true });

    const s = spawns[0]!;
    const openObj = JSON.parse(s.stdinWrites[0]!);
    expect(openObj.parent_handle).toBe('0x1234abcd');
    expect(openObj.rect).toEqual({ x: 10, y: 20, width: 960, height: 600, visible: false });

    await host.updateBounds({ x: 30, y: 40, width: 800, height: 500, visible: true });
    const boundsObj = JSON.parse(s.stdinWrites[1]!);
    expect(boundsObj).toEqual({ op: 'bounds', rect: { x: 30, y: 40, width: 800, height: 500, visible: true } });

    s.stdout.emit('data', [
      '{"type":"ready","version":"0.6.4","backend":"videotoolbox","hevc444":true}',
      '{"type":"state","state":"connecting","presentation":"mini_centered","width":1280,"height":720}',
      '{"type":"presentation_requested","mode":"fullscreen"}',
      '{"type":"display_set_requested","display_id":2}',
      '{"type":"exit_requested","reason":"escape_hotkey"}',
      '',
    ].join('\n'));

    expect(readyEvs).toHaveLength(1);
    expect(readyEvs[0]).toMatchObject({ type: 'ready', version: '0.6.4', backend: 'videotoolbox' });
    expect(stateEvs).toHaveLength(1);
    expect(stateEvs[0]).toMatchObject({ type: 'state', state: 'connecting' });
    expect(presEvs).toEqual(['fullscreen']);
    expect(host.currentPresentationMode).toBe('fullscreen');
    expect(dispEvs).toEqual([{ type: 'display_set_requested', display_id: 2 }]);
    expect(exitEvs).toEqual(['escape_hotkey']);

    expect(await host.closeSession('done')).toEqual({ ok: true });
  });

  it('normalizes camelCase NativeRemoteDeskTicket -> snake_case open payload and snake_case viewer metrics -> camelCase NativeRemoteDeskMetrics', async () => {
    const { resourcesDir } = seedSignedViewer('darwin');
    const { spawns, spawnFn } = makeViewerSpawner();
    const metrics: Record<string, unknown>[] = [];
    const host = new RemoteDeskHost({
      resourcesDir, platform: 'darwin', spawnFn,
      onMetrics: (m) => metrics.push(m),
    });

    const camelTicket = {
      sessionId: '0123456789abcdef',
      protocol: 'af_direct_proto_v6',
      masterKeyB64: 'AQIDBAUGBwgJCgsMDQ4PEBESExQVFhcYGRobHB0eHyA=',
      ticketExpiresAtMs: 1899999999000,
      hostAddrs: ['192.168.50.3'],
      videoPort: 50001,
      inputPort: 50002,
      audioPort: 50003,
      width: 1920,
      height: 1080,
      fps: 60,
      noCursor: true,
      audioDown: true,
      audioUp: false,
      inputMode: 'view_only',
      transportMode: 'direct_udp',
      hostDeviceId: 'dev_host_1',
      hostOs: 'macos',
      deviceName: 'Mac-Mini',
    };
    expect(await host.openSession(camelTicket, { x: 10, y: 20, width: 800, height: 500 })).toEqual({ ok: true });
    const s = spawns[0]!;
    expect(s.args.join(' ')).not.toContain(camelTicket.masterKeyB64);
    const openObj = JSON.parse(s.stdinWrites[0]!);
    expect(openObj.ticket).toMatchObject({
      session_id: '0123456789abcdef',
      master_key_b64: 'AQIDBAUGBwgJCgsMDQ4PEBESExQVFhcYGRobHB0eHyA=',
      host_addrs: ['192.168.50.3'],
      video_port: 50001,
      input_port: 50002,
      audio_port: 50003,
      no_cursor: true,
      audio_down: true,
      audio_up: false,
      input_mode: 'view_only',
      transport_mode: 'direct_udp',
      host_device_id: 'dev_host_1',
      host_os: 'macos',
      device_name: 'Mac-Mini',
    });

    s.stdout.emit('data', '{"type":"metrics","metrics":{"fps":59,"rtt_ms":14,"loss_permille":25,"fec_recovered":3,"dropped_frames":1,"rx_pkts":420,"aead_err":0,"transport":"direct_udp"}}\n');
    expect(metrics).toHaveLength(1);
    expect(metrics[0]).toMatchObject({
      decodeFps: 59,
      rttMs: 14,
      packetLossPct: 2.5,
      fecRecovered: 3,
      droppedFrames: 1,
      rxPkts: 420,
      aeadErr: 0,
      transport: 'direct_udp',
    });

    // Preserves existing camelCase fields without overwriting
    s.stdout.emit('data', '{"type":"metrics","metrics":{"decodeFps":60,"rttMs":8,"packetLossPct":0.5,"connectedAddr":"192.168.50.3"}}\n');
    expect(metrics[1]).toMatchObject({ decodeFps: 60, rttMs: 8, packetLossPct: 0.5, connectedAddr: '192.168.50.3' });

    expect(await host.closeSession('camel_done')).toEqual({ ok: true });
  });

  it('[BF-1112] forwards all 5 RemoteDeskHost NDJSON callbacks end-to-end through main.ts -> preload.ts & preload-entry.cjs', async () => {
    const { resourcesDir } = seedSignedViewer(process.platform);
    const { spawns, spawnFn } = makeViewerSpawner();
    const handlers = new Map<string, (e: unknown, ...a: unknown[]) => unknown>();
    const mainBus = new EventEmitter();
    const win: BrowserWindowLike = {
      webContents: {
        send: (ch, ...a) => { mainBus.emit(ch, {}, ...a); }, setZoomFactor: vi.fn(), getZoomFactor: () => 1,
        getURL: () => 'file:///ui/index.html', loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn(),
        on: vi.fn(),
      },
      contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
      show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(), minimize: vi.fn(),
      maximize: vi.fn(), unmaximize: vi.fn(), isMaximized: () => false, isMinimized: () => false,
      isDestroyed: () => false, close: vi.fn(), destroy: vi.fn(), on: vi.fn(),
    };
    const childEv = new EventEmitter();
    const fakeCore: CoreChildLike = {
      pid: 9912, stdin: { write: vi.fn(), end: vi.fn() },
      kill: () => { queueMicrotask(() => childEv.emit('exit', 0, 'SIGTERM')); return true; },
      on: (e, cb) => childEv.on(e, cb), once: (e, cb) => childEv.once(e, cb),
    };
    const running = bootstrapShell({
      app: { requestSingleInstanceLock: () => true, on: vi.fn(), quit: vi.fn(), getPath: () => mkTmp('bf1112-ud-') },
      ipcMain: { handle: (ch, fn) => { handlers.set(ch, fn); } },
      createWindow: () => win, createView: () => ({ setBounds: vi.fn(), setVisible: vi.fn(), webContents: win.webContents }) as WebContentsViewLike,
      createTray: () => ({ setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() }),
      buildMenu: () => ({ popup: vi.fn() }), showErrorBox: vi.fn(),
      openFileDialog: async () => [], openDirDialog: async () => null, openExternalPath: async () => undefined,
      resourcesDir, preloadPath: '/p/preload.js', uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: macPlatformAdapter, skipManifestCheck: true, spawnCoreFn: () => fakeCore, spawnViewerFn: spawnFn, argv: [], disableBrowserBridge: true,
    });
    expect(running).not.toBeNull();

    const api = exposeBfHost(
      { exposeInMainWorld: vi.fn() },
      {
        invoke: async (ch, ...a) => handlers.get(ch)?.({ sender: win.webContents }, ...a),
        on: (c, fn) => { mainBus.on(c, fn); },
        removeListener: (c, fn) => { mainBus.off(c, fn); },
      },
      { windowChromeStyle: 'mac', apiBaseUrl: 'http://127.0.0.1:41689', wsUrl: 'ws://127.0.0.1:41689/ws', authToken: 't', isMainWindow: true },
    );

    const readyEvs: Record<string, unknown>[] = [];
    const stateEvs: Record<string, unknown>[] = [];
    const presEvs: Array<{ mode: string; raw: Record<string, unknown> }> = [];
    const dispEvs: Record<string, unknown>[] = [];
    const exitEvs: Array<{ reason: string; raw: Record<string, unknown> }> = [];

    const offReady = api.nativeRemoteDesk!.onReady((info) => readyEvs.push(info));
    const offState = api.nativeRemoteDesk!.onState((st) => stateEvs.push(st));
    const offPres = api.nativeRemoteDesk!.onPresentationRequested((ev) => presEvs.push(ev));
    const offDisp = api.nativeRemoteDesk!.onDisplaySetRequested((req) => dispEvs.push(req));
    const offExit = api.nativeRemoteDesk!.onExitRequested((ev) => exitEvs.push(ev));

    expect(await api.nativeRemoteDesk!.openSession({ session_id: 's-1112', master_key_b64: 'k' }, { x: 0, y: 0, width: 1280, height: 720 })).toEqual({ ok: true });
    const s = spawns[0]!;
    s.stdout.emit('data', [
      '{"type":"ready","version":"0.6.5","backend":"videotoolbox"}',
      '{"type":"state","state":"streaming","width":1920,"height":1080}',
      '{"type":"presentation_requested","mode":"fullscreen","source":"hud"}',
      '{"type":"display_set_requested","maxWidth":2560,"maxHeight":1440,"fps":60}',
      '{"type":"exit_requested","reason":"user_disconnect","source":"hud"}',
      '',
    ].join('\n'));

    expect(readyEvs).toEqual([{ type: 'ready', version: '0.6.5', backend: 'videotoolbox' }]);
    expect(stateEvs).toEqual([{ type: 'state', state: 'streaming', width: 1920, height: 1080 }]);
    expect(presEvs).toEqual([{ mode: 'fullscreen', raw: { type: 'presentation_requested', mode: 'fullscreen', source: 'hud' } }]);
    expect(dispEvs).toEqual([{ type: 'display_set_requested', maxWidth: 2560, maxHeight: 1440, fps: 60 }]);
    expect(exitEvs).toEqual([{ reason: 'user_disconnect', raw: { type: 'exit_requested', reason: 'user_disconnect', source: 'hud' } }]);

    // Unsubscribe stops further delivery
    offReady(); offState(); offPres(); offDisp(); offExit();
    s.stdout.emit('data', '{"type":"state","state":"closed"}\n');
    expect(stateEvs).toHaveLength(1);

    // Verify preload-entry.cjs exposes identical 5 channel bindings
    const cjsSrc = fs.readFileSync(path.resolve(__dirname, '../common/preload-entry.cjs'), 'utf8');
    for (const ch of [
      'bf:remoteDesk:ready',
      'bf:remoteDesk:state',
      'bf:remoteDesk:presentationRequested',
      'bf:remoteDesk:displaySetRequested',
      'bf:remoteDesk:exitRequested',
    ]) {
      expect(cjsSrc).toContain(ch);
    }

    await running!.shutdown();
  });

  it('[BF-1121] resets stale presentationMode per openSession, maps full ticket fields & negative multi-monitor coords, and syncs screen bounds on mainWindow move/resize/minimize/restore/hide/show', async () => {
    const { resourcesDir } = seedSignedViewer('darwin');
    const { spawns, spawnFn } = makeViewerSpawner();
    const host = new RemoteDeskHost({ resourcesDir, platform: 'darwin', spawnFn });

    // Session 1 opens mini, switches to fullscreen, closes
    expect(await host.openSession({ session_id: 's1', master_key_b64: 'k1', viewProfile: 'mini' }, { x: 10, y: 20, width: 800, height: 500 })).toEqual({ ok: true });
    expect(spawns[0]!.args).toContain('mini_centered');
    await host.setPresentationMode('fullscreen');
    expect(host.currentPresentationMode).toBe('fullscreen');
    await host.closeSession('user_close');

    // Session 2 opens with viewProfile='mini' -> MUST NOT inherit stale 'fullscreen'!
    expect(await host.openSession({
      sessionId: 's2', masterKeyB64: 'k2', viewProfile: 'mini', ticketTtlMs: 25000,
      hostName: 'Mac Mini Studio', chroma444: true, noCursor: true, audioUpAvailable: true, locale: 'en',
    }, { x: -1200, y: 80, width: 900, height: 560 })).toEqual({ ok: true });
    expect(host.currentPresentationMode).toBe('mini_centered');
    expect(spawns[1]!.args).toContain('mini_centered');
    expect(spawns[1]!.args).toContain('-1200');
    const s2Open = JSON.parse(spawns[1]!.stdinWrites[0]!);
    expect(s2Open.presentation).toBe('mini_centered');
    expect(s2Open.rect).toMatchObject({ x: -1200, y: 80, width: 900, height: 560 });
    expect(s2Open.ticket).toMatchObject({
      ticket_ttl_ms: 25000, device_name: 'Mac Mini Studio', chroma444: true, no_cursor: true, audio_up_available: true, locale: 'en',
    });
    await host.closeSession('user_close');

    // Session 3 opens directly in fullscreen via viewProfile='full'
    expect(await host.openSession({ sessionId: 's3', masterKeyB64: 'k3', viewProfile: 'full' }, { x: 0, y: 0, width: 1920, height: 1080 })).toEqual({ ok: true });
    expect(host.currentPresentationMode).toBe('fullscreen');
    expect(spawns[2]!.args).toContain('fullscreen');
    await host.closeSession('user_close');

    // main.ts client->screen translation & move/resize/minimize/hide/restore/show sync
    const { resourcesDir: shellResourcesDir } = seedSignedViewer(process.platform);
    const handlers = new Map<string, (e: unknown, ...a: unknown[]) => unknown>();
    const winEv = new EventEmitter();
    let contentBounds = { x: 200, y: 120, width: 1280, height: 820 };
    let minimized = false;
    let visible = true;
    const win: BrowserWindowLike & { getContentBounds(): { x: number; y: number; width: number; height: number } } = {
      webContents: {
        send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => 'file:///ui/index.html',
        loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn(), on: vi.fn(),
      },
      contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
      show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(), minimize: vi.fn(),
      maximize: vi.fn(), unmaximize: vi.fn(), isMaximized: () => false, isMinimized: () => minimized,
      isVisible: () => visible, isDestroyed: () => false, getContentBounds: () => contentBounds,
      getNativeWindowHandle: () => Buffer.from([0xab, 0xcd]), close: vi.fn(), destroy: vi.fn(),
      on: (e, fn) => { winEv.on(e, fn); },
    };
    const childEv = new EventEmitter();
    const fakeCore: CoreChildLike = {
      pid: 9903, stdin: { write: vi.fn(), end: vi.fn() },
      kill: () => { queueMicrotask(() => childEv.emit('exit', 0, 'SIGTERM')); return true; },
      on: (e, cb) => childEv.on(e, cb), once: (e, cb) => childEv.once(e, cb),
    };
    const running = bootstrapShell({
      app: { requestSingleInstanceLock: () => true, on: vi.fn(), quit: vi.fn(), getPath: () => mkTmp('bf1121-ud-') },
      ipcMain: { handle: (ch, fn) => { handlers.set(ch, fn); } },
      createWindow: () => win, createView: () => ({ setBounds: vi.fn(), setVisible: vi.fn(), webContents: win.webContents }) as WebContentsViewLike,
      createTray: () => ({ setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() }),
      buildMenu: () => ({ popup: vi.fn() }), showErrorBox: vi.fn(),
      openFileDialog: async () => [], openDirDialog: async () => null, openExternalPath: async () => undefined,
      resourcesDir: shellResourcesDir, preloadPath: '/p/preload.js', uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: macPlatformAdapter, skipManifestCheck: true, spawnCoreFn: () => fakeCore, spawnViewerFn: spawnFn, argv: [], disableBrowserBridge: true,
    });

    await handlers.get(IPC_CHANNELS.remoteDeskOpen)?.({ sender: win.webContents }, { session_id: 's-screen', master_key_b64: 'k' }, { x: 24, y: 86, width: 720, height: 480 });
    const sScreen = spawns[3]!;
    expect(JSON.parse(sScreen.stdinWrites[0]!).rect).toEqual({ x: 224, y: 206, width: 720, height: 480, visible: true });
    expect(JSON.parse(sScreen.stdinWrites[0]!).parent_handle).toBe('abcd');

    contentBounds = { x: 350, y: 200, width: 1280, height: 820 };
    winEv.emit('move');
    expect(JSON.parse(sScreen.stdinWrites[1]!).rect).toEqual({ x: 374, y: 286, width: 720, height: 480, visible: true });

    minimized = true;
    winEv.emit('minimize');
    expect(JSON.parse(sScreen.stdinWrites[2]!).rect.visible).toBe(false);

    minimized = false;
    winEv.emit('restore');
    expect(JSON.parse(sScreen.stdinWrites[3]!).rect.visible).toBe(true);

    visible = false;
    winEv.emit('hide');
    expect(JSON.parse(sScreen.stdinWrites[4]!).rect.visible).toBe(false);

    visible = true;
    winEv.emit('show');
    expect(JSON.parse(sScreen.stdinWrites[5]!).rect.visible).toBe(true);

    await running!.shutdown();
  });
});
