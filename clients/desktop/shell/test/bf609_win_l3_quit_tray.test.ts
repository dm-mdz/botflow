import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { CoreChildLike } from '../common/core-supervisor.js';
import type { BrowserWindowLike } from '../common/index.js';
import { IPC_CHANNELS } from '../common/ipc-bridge.js';
import { bootstrapShell } from '../common/main.js';
import { winPlatformAdapter } from '../plat/win/window_win.js';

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
  vi.restoreAllMocks();
});

function makeFakeChild(): { child: CoreChildLike; signals: string[] } {
  const ev = new EventEmitter();
  const signals: string[] = [];
  const child: CoreChildLike = {
    pid: Math.floor(Math.random() * 50_000) + 1000,
    kill: (sig?: NodeJS.Signals | number) => {
      signals.push(String(sig ?? 'SIGTERM'));
      queueMicrotask(() => ev.emit('exit', 0, 'SIGTERM'));
      return true;
    },
    on: (e, cb) => ev.on(e, cb),
    once: (e, cb) => ev.once(e, cb),
  };
  return { child, signals };
}

function makeFakeWindow() {
  const emitter = new EventEmitter();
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
    close: vi.fn(() => {
      emitter.emit('close', { preventDefault: vi.fn() });
    }),
    destroy: vi.fn(),
    on: (ev, fn) => {
      emitter.on(ev, fn);
    },
    loadURL: vi.fn(),
    webContents: {
      send: vi.fn(),
      setZoomFactor: vi.fn(),
      getZoomFactor: () => 1,
      getURL: () => 'file:///index.html',
      loadURL: vi.fn(),
      capturePage: vi.fn(async () => ({ toDataURL: () => '' })),
      executeJavaScript: vi.fn(async () => undefined),
    },
  };
  return { win, emitter };
}

describe('BF-609 L3 Fix-B: Windows quit-from-profile & BOTFLOW_QUIT_ON_CLOSE lock', () => {
  it('windowChromeAction("quit") bypasses minimizeToTray, stops core, destroys tray, and calls app.quit()', async () => {
    const appEv = new EventEmitter();
    const quitFn = vi.fn();
    const trayDestroy = vi.fn();
    const ipcHandlers = new Map<string, (ev: unknown, ...a: unknown[]) => unknown>();
    const fakeWin = makeFakeWindow();
    const fakeChild = makeFakeChild();

    const running = bootstrapShell({
      app: {
        requestSingleInstanceLock: () => true,
        on: (e, fn) => { appEv.on(e, fn); },
        quit: quitFn,
        getPath: () => mkTmp('bf609-ud-'),
      },
      ipcMain: {
        handle: (ch, fn) => { ipcHandlers.set(ch, fn); },
      },
      createWindow: () => fakeWin.win,
      createView: vi.fn(),
      createTray: () => ({
        setToolTip: vi.fn(),
        setContextMenu: vi.fn(),
        on: vi.fn(),
        destroy: trayDestroy,
      }),
      buildMenu: vi.fn(),
      showErrorBox: vi.fn(),
      openFileDialog: async () => [],
      openDirDialog: async () => null,
      openExternalPath: async () => {},
      resourcesDir: mkTmp('bf609-res-'),
      preloadPath: '/p/preload.js',
      uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: { ...winPlatformAdapter, prelaunchCheck: () => ({ ok: true, warnings: [], errors: [] }) },
      skipManifestCheck: true,
      disableBrowserBridge: true,
      spawnCoreFn: () => fakeChild.child,
      argv: [],
      env: {},
    });
    expect(running).not.toBeNull();
    expect(running!.tray.shouldHideOnClose).toBe(true);

    const chromeHandler = ipcHandlers.get(IPC_CHANNELS.windowChromeAction);
    expect(chromeHandler).toBeTypeOf('function');

    // Ordinary 'close' still hides to tray when minimizeToTray is true
    const closeEv = { preventDefault: vi.fn() };
    fakeWin.emitter.emit('close', closeEv);
    expect(closeEv.preventDefault).toHaveBeenCalledTimes(1);
    expect(fakeWin.win.hide).toHaveBeenCalledTimes(1);

    // Explicit 'quit' immediately disables hide-on-close, stops core, and quits app
    await chromeHandler!({}, 'quit');
    expect(running!.tray.shouldHideOnClose).toBe(false);
    await new Promise((r) => setTimeout(r, 25));
    expect(fakeChild.signals).toContain('SIGTERM');
    expect(trayDestroy).toHaveBeenCalledTimes(1);
    expect(quitFn).toHaveBeenCalledTimes(1);
  });

  it('BOTFLOW_QUIT_ON_CLOSE=1 prevents renderer setMinimizeToTray(true) from re-enabling hide-on-close', async () => {
    const appEv = new EventEmitter();
    const ipcHandlers = new Map<string, (ev: unknown, ...a: unknown[]) => unknown>();
    const fakeWin = makeFakeWindow();
    const fakeChild = makeFakeChild();

    const running = bootstrapShell({
      app: {
        requestSingleInstanceLock: () => true,
        on: (e, fn) => { appEv.on(e, fn); },
        quit: vi.fn(),
        getPath: () => mkTmp('bf609-qoc-ud-'),
      },
      ipcMain: {
        handle: (ch, fn) => { ipcHandlers.set(ch, fn); },
      },
      createWindow: () => fakeWin.win,
      createView: vi.fn(),
      createTray: () => ({
        setToolTip: vi.fn(),
        setContextMenu: vi.fn(),
        on: vi.fn(),
        destroy: vi.fn(),
      }),
      buildMenu: vi.fn(),
      showErrorBox: vi.fn(),
      openFileDialog: async () => [],
      openDirDialog: async () => null,
      openExternalPath: async () => {},
      resourcesDir: mkTmp('bf609-qoc-res-'),
      preloadPath: '/p/preload.js',
      uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: { ...winPlatformAdapter, prelaunchCheck: () => ({ ok: true, warnings: [], errors: [] }) },
      skipManifestCheck: true,
      disableBrowserBridge: true,
      spawnCoreFn: () => fakeChild.child,
      argv: [],
      env: { BOTFLOW_QUIT_ON_CLOSE: '1' },
    });
    expect(running).not.toBeNull();
    expect(running!.tray.shouldHideOnClose).toBe(false);

    // Renderer startup syncs prefsStore.minimizeToTray=true via IPC -> must NOT override BOTFLOW_QUIT_ON_CLOSE=1
    const setTrayHandler = ipcHandlers.get(IPC_CHANNELS.setMinimizeToTray);
    expect(setTrayHandler).toBeTypeOf('function');
    await setTrayHandler!({}, true);
    expect(running!.tray.shouldHideOnClose).toBe(false);

    const closeEv = { preventDefault: vi.fn() };
    fakeWin.emitter.emit('close', closeEv);
    expect(closeEv.preventDefault).not.toHaveBeenCalled();
    expect(fakeWin.win.hide).not.toHaveBeenCalled();

    await running!.shutdown();
  });
});
