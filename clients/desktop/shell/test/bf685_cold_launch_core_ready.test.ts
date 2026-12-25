import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { waitForLocalCoreReady } from '../common/electron-entry.js';
import { createSecureWebPreferences, type BrowserWindowLike, type CoreReadyWaiter, type PlatformAdapter } from '../common/index.js';
import { bootstrapShell } from '../common/main.js';
import type { SpawnCoreFn } from '../common/core-supervisor.js';

const tmpDirs: string[] = [];
function mkTmp(prefix: string): string {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  tmpDirs.push(dir);
  return dir;
}

afterEach(() => {
  while (tmpDirs.length > 0) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true });
});

async function pickFreePort(): Promise<number> {
  const srv = net.createServer();
  await new Promise<void>((resolve) => srv.listen(0, '127.0.0.1', resolve));
  const { port } = srv.address() as net.AddressInfo;
  await new Promise<void>((resolve) => srv.close(() => resolve()));
  return port;
}

function makeFakeChild(): ReturnType<SpawnCoreFn> {
  const proc = new EventEmitter() as EventEmitter & {
    pid: number;
    killed: boolean;
    stdout: EventEmitter;
    stderr: EventEmitter;
    stdin: { write: ReturnType<typeof vi.fn>; end: ReturnType<typeof vi.fn> };
    kill: ReturnType<typeof vi.fn>;
  };
  proc.pid = 43210;
  proc.killed = false;
  proc.stdout = new EventEmitter();
  proc.stderr = new EventEmitter();
  proc.stdin = { write: vi.fn(), end: vi.fn() };
  proc.kill = vi.fn(() => {
    proc.killed = true;
    proc.emit('exit', 0, null);
    return true;
  });
  return proc as unknown as ReturnType<SpawnCoreFn>;
}

function bootWithWaiter(waitForCoreReady?: CoreReadyWaiter, destroyedRef?: { value: boolean }) {
  const tmpDir = mkTmp('bf-ready-');
  const loadURL = vi.fn();
  const bridgeWsFactory = vi.fn(() => ({ close: vi.fn(), send: vi.fn(), addEventListener: vi.fn(), removeEventListener: vi.fn() } as never));
  const win: BrowserWindowLike = {
    webContents: {
      send: vi.fn(),
      setZoomFactor: vi.fn(),
      getZoomFactor: () => 1,
      getURL: () => '',
      loadURL,
      capturePage: vi.fn(async () => ({})),
      executeJavaScript: vi.fn(async () => undefined),
    },
    show: vi.fn(),
    focus: vi.fn(),
    hide: vi.fn(),
    minimize: vi.fn(),
    maximize: vi.fn(),
    unmaximize: vi.fn(),
    isMaximized: () => false,
    isMinimized: () => false,
    isDestroyed: () => Boolean(destroyedRef?.value),
    restore: vi.fn(),
    close: vi.fn(),
    destroy: vi.fn(),
    on: vi.fn(),
    loadURL,
  };
  const adapter: PlatformAdapter = {
    chromeStyle: 'mac',
    coreBinaryName: 'botflow-core',
    trayIconRelPath: 'tray.png',
    supportsTray: () => false,
    prelaunchCheck: () => ({ ok: true, warnings: [], errors: [] }),
    resolveCoreBinaryPath: () => path.join(tmpDir, 'botflow-core'),
    buildWindowOptions: () => ({
      width: 1200,
      height: 800,
      webPreferences: createSecureWebPreferences({ preload: '/tmp/preload.cjs' }),
    }),
    attachWindowEvents: () => {},
  };
  const running = bootstrapShell({
    app: { requestSingleInstanceLock: () => true, getPath: () => tmpDir, quit: vi.fn(), on: vi.fn() },
    ipcMain: { handle: vi.fn() },
    createWindow: () => win,
    createView: () => ({ webContents: win.webContents, setBounds() {}, setVisible() {} }),
    createTray: () => ({ setToolTip() {}, setContextMenu() {}, on() {}, destroy() {} }),
    buildMenu: () => null,
    showErrorBox: vi.fn(),
    openFileDialog: async () => [],
    openDirDialog: async () => null,
    openExternalPath: async () => {},
    resourcesDir: tmpDir,
    preloadPath: '/tmp/preload.cjs',
    uiEntryUrl: 'file:///tmp/index.html',
    adapter,
    skipManifestCheck: true,
    spawnCoreFn: makeFakeChild,
    bridgeWsFactory,
    waitForCoreReady,
    argv: ['--port', '43100', '--http-port', '43101'],
    env: {},
  });
  return { running: running!, loadURL, bridgeWsFactory };
}

describe('BF-685 cold-launch core readiness gate', () => {
  it('waits to start browserBridge and call mainWindow.loadURL until waitForCoreReady resolves', async () => {
    let release!: () => void;
    let seenUrl = '';
    let seenToken = '';
    const waiter: CoreReadyWaiter = (apiBaseUrl, authToken) => {
      seenUrl = apiBaseUrl;
      seenToken = authToken;
      return new Promise<void>((resolve) => { release = resolve; });
    };
    const { running, loadURL, bridgeWsFactory } = bootWithWaiter(waiter);
    expect(seenUrl).toBe('http://127.0.0.1:43101');
    expect(seenToken.length).toBeGreaterThan(0);
    expect(loadURL).not.toHaveBeenCalled();
    expect(bridgeWsFactory).not.toHaveBeenCalled();

    release();
    await vi.waitFor(() => {
      expect(loadURL).toHaveBeenCalledWith('file:///tmp/index.html');
      expect(bridgeWsFactory).toHaveBeenCalledTimes(1);
    });
    await running.shutdown();
  });

  it('resolves waitForLocalCoreReady immediately once local HTTP server starts accepting dm.ping', async () => {
    const port = await pickFreePort();
    const seen: Array<{ method?: string; url?: string; auth?: string; body: string }> = [];
    const srv = http.createServer((req, res) => {
      let body = '';
      req.setEncoding('utf8');
      req.on('data', (chunk) => { body += chunk; });
      req.on('end', () => {
        seen.push({ method: req.method, url: req.url, auth: req.headers.authorization, body });
        res.writeHead(200, { 'Content-Type': 'application/json' });
        res.end('{"ok":true}');
      });
    });
    const t0 = Date.now();
    const listenTimer = setTimeout(() => { srv.listen(port, '127.0.0.1'); }, 75);
    try {
      await waitForLocalCoreReady(`http://127.0.0.1:${port}`, 'tok-ready', () => false, { timeoutMs: 2500, pollMs: 15 });
      expect(Date.now() - t0).toBeLessThan(1500);
      expect(seen.length).toBe(1);
      expect(seen[0]).toMatchObject({ method: 'POST', url: '/rpc', auth: 'Bearer tok-ready' });
      expect(JSON.parse(seen[0]!.body)).toMatchObject({ method: 'dm.ping' });
    } finally {
      clearTimeout(listenTimer);
      await new Promise<void>((resolve) => srv.close(() => resolve()));
    }
  });

  it('skips loadURL and browserBridge.start cleanly when shutdown or window destroy cancels wait', async () => {
    let release!: () => void;
    let checkCancelled!: () => boolean;
    const waiter: CoreReadyWaiter = (_u, _t, isCancelled) => {
      checkCancelled = isCancelled;
      return new Promise<void>((resolve) => { release = resolve; });
    };
    const { running, loadURL, bridgeWsFactory } = bootWithWaiter(waiter);
    expect(checkCancelled()).toBe(false);
    await running.shutdown();
    expect(checkCancelled()).toBe(true);
    release();
    await new Promise((r) => setTimeout(r, 20));
    expect(loadURL).not.toHaveBeenCalled();
    expect(bridgeWsFactory).not.toHaveBeenCalled();
  });

  it('falls back to loading window on timeout or waiter error without deadlocking', async () => {
    const port = await pickFreePort();
    await waitForLocalCoreReady(`http://127.0.0.1:${port}`, 'tok-timeout', () => false, { timeoutMs: 60, pollMs: 15 });

    const { running, loadURL, bridgeWsFactory } = bootWithWaiter(async () => { throw new Error('probe failed'); });
    await vi.waitFor(() => {
      expect(loadURL).toHaveBeenCalledWith('file:///tmp/index.html');
      expect(bridgeWsFactory).toHaveBeenCalledTimes(1);
    });
    await running.shutdown();
  });
});
