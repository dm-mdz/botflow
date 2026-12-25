import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { bootstrapShell } from '../common/main.js';
import { CoreSupervisor, type CoreChildLike } from '../common/core-supervisor.js';
import { CoreBrowserBridge, type WsLike } from '../common/browser-cdp-bridge.js';
import { IPC_CHANNELS } from '../common/ipc-bridge.js';
import { exposeBfHost, type CoreStatePayload, type PreloadHostMeta } from '../common/preload.js';
import type { BrowserViewHost } from '../common/browser-view-host.js';
import type { BrowserWindowLike } from '../common/index.js';

const tmpDirs: string[] = [];
function mkTmp(prefix: string): string {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  tmpDirs.push(dir);
  return dir;
}

afterEach(() => {
  for (const d of tmpDirs.splice(0)) {
    fs.rmSync(d, { recursive: true, force: true });
  }
  vi.useRealTimers();
  vi.restoreAllMocks();
});

function makeFakeChild(): { child: CoreChildLike; emitExit: (code: number) => void } {
  const ev = new EventEmitter();
  const child: CoreChildLike = {
    pid: Math.floor(Math.random() * 50_000) + 1000,
    kill: () => {
      queueMicrotask(() => ev.emit('exit', 0, 'SIGTERM'));
      return true;
    },
    on: (e, cb) => ev.on(e, cb),
    once: (e, cb) => ev.once(e, cb),
  };
  return { child, emitExit: (code) => ev.emit('exit', code, null) };
}

function makeFakeWindow() {
  const sent: Array<{ ch: string; payload: unknown }> = [];
  const win: BrowserWindowLike = {
    isDestroyed: () => false,
    isMinimized: () => false,
    isMaximized: () => false,
    show: vi.fn(),
    hide: vi.fn(),
    focus: vi.fn(),
    restore: vi.fn(),
    minimize: vi.fn(),
    maximize: vi.fn(),
    unmaximize: vi.fn(),
    close: vi.fn(),
    destroy: vi.fn(),
    on: vi.fn(),
    loadURL: vi.fn(),
    webContents: {
      send: (ch: string, payload?: unknown) => sent.push({ ch, payload }),
      setZoomFactor: vi.fn(),
      getZoomFactor: () => 1,
      getURL: () => 'file:///index.html',
      loadURL: vi.fn(),
      capturePage: vi.fn(async () => ({ toDataURL: () => '' })),
      executeJavaScript: vi.fn(async () => undefined),
    },
  };
  return { win, sent };
}

describe('BF-545: Shell core token rotation, browser bridge sync & circuit-breaker recovery', () => {
  it('TC-W3-545-L1-01: rotates token on restart, updates activeMeta + CoreBrowserBridge, pushes bf:core-state & blocks foreign coreRestart', async () => {
    vi.useFakeTimers();
    const logSpy = vi.spyOn(console, 'log').mockImplementation(() => {});
    const warnSpy = vi.spyOn(console, 'warn').mockImplementation(() => {});
    const errSpy = vi.spyOn(console, 'error').mockImplementation(() => {});

    const resDir = mkTmp('bf545-res-');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core.exe'), 'MZ');
    const userDir = mkTmp('bf545-ud-');
    const dataDir = mkTmp('bf545-dd-');
    const children: Array<ReturnType<typeof makeFakeChild>> = [];
    const ipcHandlers = new Map<string, (ev: unknown, ...a: unknown[]) => unknown>();
    const metaUpdates: PreloadHostMeta[] = [];
    const wsSockets: Array<WsLike & { sentFrames: string[]; closed: boolean }> = [];
    const fetchCalls: Array<{ url: string; headers: Record<string, string> }> = [];
    const { win, sent } = makeFakeWindow();

    const running = bootstrapShell({
      app: {
        requestSingleInstanceLock: () => true,
        on: vi.fn(),
        quit: vi.fn(),
        getPath: () => userDir,
      },
      ipcMain: { handle: (ch, fn) => ipcHandlers.set(ch, fn) },
      createWindow: () => win,
      createView: () => ({ webContents: win.webContents, setBounds() {}, setVisible() {} }),
      createTray: () => ({ setToolTip() {}, setContextMenu() {}, on() {}, destroy() {} }),
      buildMenu: (t) => t,
      showErrorBox: vi.fn(),
      openFileDialog: async () => [],
      openDirDialog: async () => null,
      openExternalPath: async () => {},
      resourcesDir: resDir,
      preloadPath: '/tmp/preload.cjs',
      uiEntryUrl: 'file:///index.html',
      skipManifestCheck: true,
      argv: ['--data-dir', dataDir, '--port', '43100', '--http-port', '43101'],
      spawnCoreFn: () => {
        const c = makeFakeChild();
        children.push(c);
        return c.child;
      },
      onHostMetaUpdate: (m) => metaUpdates.push(m),
      bridgeWsFactory: () => {
        const sock: WsLike & { sentFrames: string[]; closed: boolean } = {
          onopen: null,
          onmessage: null,
          onclose: null,
          onerror: null,
          sentFrames: [],
          closed: false,
          send(d: string) {
            this.sentFrames.push(d);
          },
          close() {
            this.closed = true;
          },
        };
        wsSockets.push(sock);
        return sock;
      },
      bridgeFetchFn: async (url, init) => {
        fetchCalls.push({ url, headers: init.headers });
        return { ok: true };
      },
    });

    expect(running).toBeTruthy();
    const token1 = running!.mainHostMeta.authToken;
    expect(token1).toMatch(/^[0-9a-f]{64}$/);

    // Simulate crash -> auto restart after 500ms backoff
    children[0]!.emitExit(137);
    const restartingEvs = sent.filter((s) => s.ch === 'bf:core-state').map((s) => s.payload as CoreStatePayload);
    expect(restartingEvs.some((e) => e.state === 'restarting' && e.authToken === '')).toBe(true);

    await vi.advanceTimersByTimeAsync(600);
    const token2 = running!.mainHostMeta.authToken;
    expect(token2).toMatch(/^[0-9a-f]{64}$/);
    expect(token2).not.toBe(token1);
    expect(metaUpdates[metaUpdates.length - 1]?.authToken).toBe(token2);

    const runningEv = sent
      .filter((s) => s.ch === 'bf:core-state')
      .map((s) => s.payload as CoreStatePayload)
      .find((e) => e.state === 'running' && e.authToken === token2);
    expect(runningEv).toBeTruthy();

    // CoreBrowserBridge reconnected with token2 and sends Bearer token2 on HTTP fallback
    expect(wsSockets.length).toBeGreaterThanOrEqual(2);
    expect(wsSockets[0]!.closed).toBe(true);
    wsSockets[wsSockets.length - 1]!.onopen?.();
    const hello = JSON.parse(wsSockets[wsSockets.length - 1]!.sentFrames[0]!) as {
      params?: { token?: string };
    };
    expect(hello.params?.token).toBe(token2);

    // Foreign sender blocked on bf:coreRestart IPC; non-main window blocked in preload
    const restartHandler = ipcHandlers.get(IPC_CHANNELS.coreRestart)!;
    const foreignRes = (await restartHandler({ sender: {} })) as { ok: boolean; error?: string };
    expect(foreignRes.ok).toBe(false);
    expect(() =>
      exposeBfHost(
        { exposeInMainWorld: vi.fn() },
        { invoke: vi.fn() },
        {
          windowChromeStyle: 'mac',
          apiBaseUrl: 'http://127.0.0.1:43101',
          wsUrl: 'ws://127.0.0.1:43101/ws',
          authToken: token2,
          isMainWindow: false,
        },
      ),
    ).toThrow(/main window/i);

    // Zero plaintext token leaked in console logs
    const allLogs = [
      ...logSpy.mock.calls.flat(),
      ...warnSpy.mock.calls.flat(),
      ...errSpy.mock.calls.flat(),
    ].join('\n');
    expect(allLogs).not.toContain(token1);
    expect(allLogs).not.toContain(token2);

    await running!.shutdown();
  });

  it('TC-W3-545-L1-02: trips circuit breaker after 5 crashes in 60s and single-flight manualRestart recovers cleanly', async () => {
    vi.useFakeTimers();
    let now = 100_000;
    const states: string[] = [];
    let spawnCount = 0;
    const children: Array<ReturnType<typeof makeFakeChild>> = [];

    const sup = new CoreSupervisor({
      coreBinaryPath: '/bin/botflow-core',
      resourcesDir: mkTmp('bf545-cb-'),
      dataDir: mkTmp('bf545-cb-dd-'),
      port: 43200,
      httpPort: 43201,
      logPath: '/tmp/core.log',
      skipManifestCheck: true,
      nowFn: () => now,
      backoffDelaysMs: [10, 10, 10],
      onStateChange: (s) => states.push(s),
      spawnFn: () => {
        spawnCount += 1;
        const c = makeFakeChild();
        children.push(c);
        return c.child;
      },
    });

    sup.start();
    expect(spawnCount).toBe(1);

    for (let i = 0; i < 5; i += 1) {
      now += 1000;
      children[children.length - 1]!.emitExit(1);
      await vi.advanceTimersByTimeAsync(20);
    }

    expect(sup.isCircuitTripped).toBe(true);
    expect(states).toContain('tripped');
    const countBeforeManual = spawnCount;

    // Double-click manualRestart concurrently -> single-flight, spawns exactly once
    const p1 = sup.manualRestart();
    const p2 = sup.manualRestart();
    await Promise.all([p1, p2]);

    expect(sup.isCircuitTripped).toBe(false);
    expect(spawnCount).toBe(countBeforeManual + 1);
    expect(sup.authToken).toMatch(/^[0-9a-f]{64}$/);
    expect(states[states.length - 1]).toBe('running');

    // Verify CoreBrowserBridge HTTP fallback carries updated token
    const headersSeen: Record<string, string>[] = [];
    const bridge = new CoreBrowserBridge({
      apiBaseUrl: 'http://127.0.0.1:43201',
      wsUrl: 'ws://127.0.0.1:43201/ws',
      authToken: 'old_token',
      browserViews: {} as BrowserViewHost,
      fetchFn: async (_u, init) => {
        headersSeen.push(init.headers);
        return { ok: true };
      },
    });
    bridge.updateAuthToken(sup.authToken);
    await bridge.postReply({ bridge_reply: true, req_id: 'r1', ok: true });
    expect(headersSeen[0]?.Authorization).toBe(`Bearer ${sup.authToken}`);

    await sup.stop();
  });
});
