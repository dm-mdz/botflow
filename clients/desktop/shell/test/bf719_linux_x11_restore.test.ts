import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { EventEmitter } from 'node:events';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { AppLike, BrowserWindowLike, MenuItemSpec, PlatformAdapter, TrayLike } from '../common/index.js';
import { bootstrapShell } from '../common/main.js';
import { TrayManager } from '../common/tray-manager.js';
import { isLinuxX11Backend, linuxPlatformAdapter, revealLinuxWindow, type X11EwmhRunner } from '../plat/linux/window_linux.js';

function makeFakeLinuxWindow(opts?: { minimized?: boolean; visible?: boolean; destroyed?: boolean; xid?: number; y?: number }) {
  const listeners = new Map<string, Array<(...args: unknown[]) => void>>();
  let minimized = opts?.minimized ?? true;
  let visible = opts?.visible ?? false;
  let destroyed = opts?.destroyed ?? false;
  let bounds = { x: 100, y: opts?.y ?? 175, width: 1280, height: 820 };
  const order: string[] = [];
  const handleBuf = Buffer.alloc(8);
  handleBuf.writeUInt32LE(opts?.xid ?? 0x1000004, 0);
  const emit = (event: string, ...args: unknown[]) => {
    for (const fn of listeners.get(event) ?? []) fn(...args);
  };
  const origRestore = vi.fn(() => { order.push('origRestore'); });
  const hide = vi.fn(() => {
    order.push('hide');
    if (minimized) bounds = { ...bounds, y: bounds.y - 37 };
    visible = false;
  });
  const show = vi.fn(() => { order.push('show'); });
  const moveTop = vi.fn(() => { order.push('moveTop'); });
  const focus = vi.fn(() => { order.push('focus'); });
  const setSkipTaskbar = vi.fn((skip: boolean) => { order.push(`setSkipTaskbar:${skip}`); });
  const setVisibleOnAllWorkspaces = vi.fn((v: boolean) => { order.push(`setVisibleOnAllWorkspaces:${v}`); });
  const win: BrowserWindowLike = {
    webContents: {
      send: vi.fn(),
      setWindowOpenHandler: vi.fn(),
      setZoomFactor: vi.fn(),
      getZoomFactor: vi.fn(() => 1),
      getURL: vi.fn(() => 'http://127.0.0.1:41689/'),
      loadURL: vi.fn(async () => undefined),
      capturePage: vi.fn(async () => ({ toDataURL: () => '' })),
      executeJavaScript: vi.fn(async () => undefined),
    },
    loadURL: vi.fn(),
    show,
    hide,
    moveTop,
    focus,
    setSkipTaskbar,
    setVisibleOnAllWorkspaces,
    minimize: vi.fn(() => { minimized = true; }),
    maximize: vi.fn(),
    unmaximize: vi.fn(),
    restore: origRestore,
    close: vi.fn(),
    destroy: vi.fn(),
    isMaximized: vi.fn(() => false),
    isMinimized: vi.fn(() => minimized),
    isVisible: vi.fn(() => visible),
    isDestroyed: vi.fn(() => destroyed),
    getBounds: () => ({ ...bounds }),
    getNativeWindowHandle: () => handleBuf,
    setBackgroundColor: vi.fn(),
    on(event: string, listener: (...args: unknown[]) => void) {
      const list = listeners.get(event) ?? [];
      list.push(listener);
      listeners.set(event, list);
    },
  };
  return {
    win,
    origRestore,
    hide,
    show,
    moveTop,
    focus,
    setVisibleOnAllWorkspaces,
    order,
    getBounds: () => ({ ...bounds }),
    setMinimized: (v: boolean) => { minimized = v; },
    setVisible: (v: boolean) => { visible = v; },
    setDestroyed: (v: boolean) => { destroyed = v; },
    emit,
  };
}

describe('BF-719 / BF-759: Linux X11 / XWayland IconicState non-hide restore, EWMH fallback, tray routing & close-to-tray cancellation', () => {
  const origEnv = { ...process.env };
  const origArgv = [...process.argv];

  beforeEach(() => {
    vi.useFakeTimers();
  });

  afterEach(() => {
    vi.useRealTimers();
    process.env = { ...origEnv };
    process.argv = [...origArgv];
  });

  it('isLinuxX11Backend detects pure X11, Wayland+--ozone-platform=x11, and NVIDIA+Wayland+DISPLAY XWayland while skipping pure Wayland', () => {
    const noNvidia = { readFileText: () => null, pathExists: () => false };
    const withNvidia = { readFileText: (p: string) => (p === '/proc/driver/nvidia/version' ? 'NVRM 595.112.07' : null), pathExists: () => false };

    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'x11', DISPLAY: ':0' }, noNvidia, ['electron'])).toBe(true);
    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'x11', DISPLAY: ':0' }, noNvidia, ['electron', '--ozone-platform=wayland'])).toBe(false);
    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'x11', DISPLAY: ':0', BOTFLOW_OZONE_PLATFORM: 'wayland' }, noNvidia, ['electron'])).toBe(false);

    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1', DISPLAY: ':2' }, noNvidia, ['electron', '--ozone-platform=x11'])).toBe(true);
    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1', DISPLAY: ':2' }, noNvidia, ['electron', '--ozone-platform', 'x11'])).toBe(true);
    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1', DISPLAY: ':2' }, withNvidia, ['electron'])).toBe(true);
    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1' }, withNvidia, ['electron'])).toBe(false);
    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-0' }, noNvidia, ['electron'])).toBe(false);
  });

  it('un-minimizes Iconic XWayland window WITHOUT hide() at 0ms, runs bounded 160ms hide->origRestore->show fallback if still Iconic, and stops', () => {
    process.env.XDG_SESSION_TYPE = 'x11';
    delete process.env.WAYLAND_DISPLAY;
    delete process.env.BOTFLOW_OZONE_PLATFORM;
    process.env.DISPLAY = ':0';
    process.argv = ['electron'];

    const fake = makeFakeLinuxWindow({ minimized: true, visible: false, y: 175 });
    linuxPlatformAdapter.attachWindowEvents(fake.win);

    // Immediate direct un-minimize (NO win.hide() at 0ms!)
    const noopRunner: X11EwmhRunner = () => undefined;
    revealLinuxWindow(fake.win, true, noopRunner);
    expect(fake.order).toEqual(['setSkipTaskbar:false', 'origRestore', 'show', 'moveTop', 'focus']);
    expect(fake.hide).not.toHaveBeenCalled();
    expect(fake.getBounds().y).toBe(175);

    // Still minimized at 160ms -> bounded GNOME 50.1 unfocused Iconic fallback (hide -> origRestore -> show -> moveTop -> focus)
    vi.advanceTimersByTime(160);
    expect(fake.order).toEqual([
      'setSkipTaskbar:false', 'origRestore', 'show', 'moveTop', 'focus',
      'hide', 'origRestore', 'show', 'moveTop', 'focus',
    ]);
    expect(fake.hide).toHaveBeenCalledTimes(1);

    // No further timers after bounded fallback
    vi.advanceTimersByTime(1000);
    expect(fake.show).toHaveBeenCalledTimes(2);
    expect(fake.focus).toHaveBeenCalledTimes(2);
  });

  it('cancels 160ms fallback immediately on close-to-tray, verified unminimized restore/focus, or post-reveal re-minimize (0 unintended reopen)', () => {
    process.env.XDG_SESSION_TYPE = 'x11';
    delete process.env.WAYLAND_DISPLAY;
    delete process.env.BOTFLOW_OZONE_PLATFORM;
    process.env.DISPLAY = ':0';
    process.argv = ['electron'];
    const noopRunner: X11EwmhRunner = () => undefined;

    // 1) Close-to-tray cancels 160ms fallback immediately
    const fake = makeFakeLinuxWindow({ minimized: true, visible: false });
    linuxPlatformAdapter.attachWindowEvents(fake.win);
    const tray: TrayLike = { setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() };
    const mgr = new TrayManager({
      supportsTray: true,
      initialMinimizeToTray: true,
      createTray: () => tray,
      buildMenu: (t) => t,
      onQuit: vi.fn(),
      onTrayClick: (w) => revealLinuxWindow(w, true, noopRunner),
    });
    mgr.attach(fake.win);

    revealLinuxWindow(fake.win, true, noopRunner);
    expect(fake.show).toHaveBeenCalledTimes(1);
    fake.setMinimized(false);
    fake.setVisible(true);
    fake.emit('show');
    vi.advanceTimersByTime(50);
    fake.emit('close', { preventDefault: vi.fn() });
    vi.advanceTimersByTime(1000);
    expect(fake.show).toHaveBeenCalledTimes(1);

    // 2) Verified unminimized restore/focus cancels fallback
    for (const ev of ['restore', 'focus'] as const) {
      const f2 = makeFakeLinuxWindow({ minimized: true, visible: false });
      linuxPlatformAdapter.attachWindowEvents(f2.win);
      revealLinuxWindow(f2.win, true, noopRunner);
      f2.setMinimized(false);
      f2.setVisible(true);
      f2.emit(ev);
      f2.setMinimized(true); // would trigger fallback if timer were still alive
      vi.advanceTimersByTime(500);
      expect(f2.show).toHaveBeenCalledTimes(1);
    }

    // 3) Post-reveal explicit re-minimize cancels fallback
    const f3 = makeFakeLinuxWindow({ minimized: true, visible: false });
    linuxPlatformAdapter.attachWindowEvents(f3.win);
    revealLinuxWindow(f3.win, true, noopRunner);
    f3.setMinimized(false);
    f3.setVisible(true);
    f3.emit('show');
    f3.setMinimized(true);
    f3.emit('minimize');
    vi.advanceTimersByTime(500);
    expect(f3.show).toHaveBeenCalledTimes(1);
  });

  it('routes tray menu Open Main Window via onTrayClick for both hide->openMain and minimize->openMain & routes main.ts activate via adapter.onTrayClick', async () => {
    process.env.XDG_SESSION_TYPE = 'wayland';
    process.env.WAYLAND_DISPLAY = 'wayland-1';
    process.env.DISPLAY = ':2';
    delete process.env.BOTFLOW_OZONE_PLATFORM;
    process.argv = ['electron', '--ozone-platform=x11'];
    const noopRunner: X11EwmhRunner = () => undefined;

    // Hidden (Case A: Normal -> hide -> openMain) -> setSkipTaskbar(false) -> show -> moveTop -> focus (0 hide, 0 origRestore)
    const hidden = makeFakeLinuxWindow({ minimized: false, visible: false, y: 175 });
    linuxPlatformAdapter.attachWindowEvents(hidden.win);
    revealLinuxWindow(hidden.win, true, noopRunner);
    expect(hidden.order).toEqual(['setSkipTaskbar:false', 'show', 'moveTop', 'focus']);
    expect(hidden.origRestore).not.toHaveBeenCalled();
    expect(hidden.hide).not.toHaveBeenCalled();
    expect(hidden.getBounds().y).toBe(175);

    // Pure Wayland skips wrapping win.restore
    process.env.XDG_SESSION_TYPE = 'wayland';
    process.env.WAYLAND_DISPLAY = 'wayland-0';
    delete process.env.DISPLAY;
    process.argv = ['electron'];
    const wlFake = makeFakeLinuxWindow({ minimized: true });
    linuxPlatformAdapter.attachWindowEvents(wlFake.win);
    expect(wlFake.win.restore).toBe(wlFake.origRestore);

    // main.ts revealMain routes app 'activate' through adapter.onTrayClick
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf719-main-'));
    try {
      const appListeners = new Map<string, Array<(...a: unknown[]) => void>>();
      const app: AppLike = {
        requestSingleInstanceLock: () => true,
        getPath: () => tmpDir,
        quit: vi.fn(),
        on(ev, fn) {
          const list = appListeners.get(ev) ?? [];
          list.push(fn);
          appListeners.set(ev, list);
        },
      };
      const winFake = makeFakeLinuxWindow({ minimized: true });
      const onTrayClick = vi.fn();
      const adapter: PlatformAdapter = {
        ...linuxPlatformAdapter,
        supportsTray: () => false,
        prelaunchCheck: () => ({ ok: true, warnings: [], errors: [] }),
        resolveCoreBinaryPath: () => path.join(tmpDir, 'botflow-core'),
        onTrayClick,
      };
      const shell = bootstrapShell({
        app,
        ipcMain: { handle: vi.fn() },
        createWindow: () => winFake.win,
        createView: vi.fn() as never,
        createTray: () => null,
        buildMenu: () => null,
        showErrorBox: vi.fn(),
        openFileDialog: async () => [],
        openDirDialog: async () => null,
        openExternalPath: async () => {},
        resourcesDir: tmpDir,
        preloadPath: path.join(tmpDir, 'preload.cjs'),
        uiEntryUrl: 'file:///ui/index.html',
        argv: ['--isolated', '--data-dir', path.join(tmpDir, 'data')],
        adapter,
        skipManifestCheck: true,
        disableBrowserBridge: true,
        spawnCoreFn: () => {
          const ee = new EventEmitter();
          return Object.assign(ee, {
            pid: 99992,
            stdin: { write: vi.fn(), end: vi.fn() },
            stdout: new EventEmitter(),
            stderr: new EventEmitter(),
            kill: vi.fn(() => { ee.emit('exit', 0, null); return true; }),
          }) as never;
        },
      });
      expect(shell).not.toBeNull();
      for (const fn of appListeners.get('activate') ?? []) fn();
      expect(onTrayClick).toHaveBeenCalledTimes(1);
      await shell!.shutdown();
    } finally {
      fs.rmSync(tmpDir, { recursive: true, force: true });
    }
  });
});
