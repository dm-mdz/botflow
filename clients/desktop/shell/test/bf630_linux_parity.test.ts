import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { pathToFileURL } from 'node:url';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { readClipboardFilePaths } from '../common/clipboard-files.js';
import type { CoreChildLike } from '../common/core-supervisor.js';
import { launchElectronRuntime, type ElectronModuleLike } from '../common/electron-entry.js';
import type { BrowserWindowLike, BrowserWindowOptions } from '../common/index.js';
import { buildLinuxWindowOptions, linuxPlatformAdapter } from '../plat/linux/window_linux.js';

const tmpDirs: string[] = [];
const mkTmp = (prefix: string): string => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  tmpDirs.push(dir);
  return dir;
};
afterEach(() => {
  while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true });
});

function makeFakeWindow() {
  const emitter = new EventEmitter();
  const sent: Array<[string, unknown[]]> = [];
  let max = false;
  const win: BrowserWindowLike = {
    webContents: {
      send: (ch, ...args) => { sent.push([ch, args]); },
      setZoomFactor: vi.fn(),
      getZoomFactor: () => 1,
      getURL: () => 'file:///ui/index.html',
      loadURL: vi.fn(),
      capturePage: vi.fn(),
      executeJavaScript: vi.fn(),
    },
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(),
    hide: vi.fn(),
    focus: vi.fn(),
    restore: vi.fn(),
    minimize: vi.fn(),
    maximize: () => { max = true; emitter.emit('maximize'); },
    unmaximize: () => { max = false; emitter.emit('unmaximize'); },
    isMaximized: () => max,
    isMinimized: () => false,
    close: vi.fn(),
    destroy: vi.fn(),
    on: (e, fn) => { emitter.on(e, fn); },
  };
  return { win, emitter, sent };
}

function makeFakeChild(): CoreChildLike {
  const emitter = new EventEmitter();
  return {
    pid: 6301,
    stdin: { write: vi.fn(), end: vi.fn() },
    kill: () => {
      queueMicrotask(() => emitter.emit('exit', 0, 'SIGTERM'));
      return true;
    },
    on: (ev, cb) => emitter.on(ev, cb),
    once: (ev, cb) => emitter.once(ev, cb),
  };
}

describe('BF-630: Linux Desktop shell parity (window, switches, icon, menu, clipboard)', () => {
  it('parses Linux clipboard file URIs (text/uri-list & x-special/gnome-copied-files)', () => {
    const dir = mkTmp('bf630-clip-');
    const f1 = path.join(dir, 'design spec.md');
    const f2 = path.join(dir, '架构图.png');
    fs.writeFileSync(f1, 'ok');
    fs.writeFileSync(f2, 'ok');
    const uriList = `${pathToFileURL(f1).href}\r\n# comment\r\n${pathToFileURL(f2).href}\r\nfile:///nonexistent/missing.txt\r\n`;
    const fromUriList = readClipboardFilePaths(
      { readBuffer: (fmt) => (fmt === 'text/uri-list' ? Buffer.from(uriList, 'utf8') : Buffer.alloc(0)) },
      { platform: 'linux' },
    );
    expect(fromUriList).toEqual([f1, f2]);

    const gnomeBuf = Buffer.from(`copy\n${pathToFileURL(f1).href}\n`, 'utf8');
    const fromGnome = readClipboardFilePaths(
      { readBuffer: (fmt) => (fmt === 'x-special/gnome-copied-files' ? gnomeBuf : Buffer.alloc(0)) },
      { platform: 'linux' },
    );
    expect(fromGnome).toEqual([f1]);
  });

  it('builds Linux window options with title + autoHideMenuBar and emits maximize/fullscreen events', () => {
    const opts = buildLinuxWindowOptions('light', '/p/preload.cjs');
    expect(opts).toMatchObject({ title: 'BotFlow', autoHideMenuBar: true, backgroundColor: '#f6f7f9' });
    const fake = makeFakeWindow();
    const resized = vi.fn();
    linuxPlatformAdapter.attachWindowEvents(fake.win, resized);
    fake.win.maximize();
    fake.win.unmaximize();
    fake.emitter.emit('enter-full-screen');
    fake.emitter.emit('leave-full-screen');
    fake.emitter.emit('resized');
    expect(fake.sent).toEqual([
      ['bf:window-state', [{ maximized: true }]],
      ['bf:window-state', [{ maximized: false }]],
      ['bf:fullscreen-change', [{ fullScreen: true }]],
      ['bf:fullscreen-change', [{ fullScreen: false }]],
    ]);
    expect(resized).toHaveBeenCalledTimes(1);
  });

  it('appends Wayland Ozone switches BEFORE app.whenReady, attaches Linux icon, and clears default menu bar', async () => {
    const resDir = mkTmp('bf630-res-');
    const entryDir = path.join(resDir, 'app', 'shell', 'common');
    const iconDir = path.join(resDir, 'icons');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true });
    fs.mkdirSync(entryDir, { recursive: true });
    fs.mkdirSync(iconDir, { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core'), 'elf');
    fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<h1>ok</h1>');
    fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');
    const iconPath = path.join(iconDir, 'botflow-256.png');
    fs.writeFileSync(iconPath, 'png');

    const callOrder: string[] = [];
    const capturedWinOpts: BrowserWindowOptions[] = [];
    class CapturingWin {
      constructor(opts: BrowserWindowOptions) {
        capturedWinOpts.push(opts);
        return makeFakeWindow().win as unknown as CapturingWin;
      }
    }
    const setAppMenu = vi.fn();
    const fakeEl: ElectronModuleLike = {
      app: {
        isPackaged: false,
        whenReady: async () => { callOrder.push('whenReady'); },
        requestSingleInstanceLock: () => true,
        on: vi.fn(),
        quit: vi.fn(),
        getPath: () => mkTmp('bf630-ud-'),
        setPath: vi.fn(),
        commandLine: {
          appendSwitch: (sw, val) => { callOrder.push(`switch:${sw}=${val ?? ''}`); },
        },
      },
      BrowserWindow: CapturingWin as unknown as ElectronModuleLike['BrowserWindow'],
      ipcMain: { handle: vi.fn(), on: vi.fn() },
      Menu: { buildFromTemplate: (t) => t, setApplicationMenu: setAppMenu },
      Tray: vi.fn() as unknown as ElectronModuleLike['Tray'],
      dialog: { showErrorBox: vi.fn(), showOpenDialog: async () => ({ canceled: true, filePaths: [] }) },
      shell: { openExternal: async () => {}, openPath: async () => '' },
    };

    const running = await launchElectronRuntime(fakeEl, {
      resourcesDir: resDir,
      entryDir,
      argv: ['--port', '42310'],
      env: { BOTFLOW_DATA_DIR: mkTmp('bf630-dd-'), XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1' },
      skipManifestCheck: true,
      spawnCoreFn: () => makeFakeChild(),
      platform: 'linux',
    });
    expect(running).not.toBeNull();
    const readyIdx = callOrder.indexOf('whenReady');
    const ozoneIdx = callOrder.indexOf('switch:ozone-platform-hint=auto');
    expect(ozoneIdx).toBeGreaterThanOrEqual(0);
    expect(ozoneIdx).toBeLessThan(readyIdx);
    expect(capturedWinOpts[0]?.icon).toBe(iconPath);
    expect(capturedWinOpts[0]?.autoHideMenuBar).toBe(true);
    expect(setAppMenu).toHaveBeenCalledWith(null);
    await running!.shutdown();
  });

  it('keeps Wayland --ozone-platform-hint=auto default, honors BOTFLOW_OZONE_PLATFORM / CLI args, supports BOTFLOW_DISABLE_GPU=1, and hooks child-process-gone', async () => {
    const resDir = mkTmp('bf630-xw-');
    const entryDir = path.join(resDir, 'app', 'shell', 'common');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true });
    fs.mkdirSync(entryDir, { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core'), 'elf');
    fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<h1>ok</h1>');
    fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');

    const runCase = async (envExtra: NodeJS.ProcessEnv, argv: string[]) => {
      const order: string[] = [];
      const appListeners = new Map<string, Array<(...a: unknown[]) => void>>();
      const fakeEl: ElectronModuleLike = {
        app: {
          isPackaged: false,
          whenReady: async () => { order.push('whenReady'); },
          disableHardwareAcceleration: () => { order.push('disableHardwareAcceleration'); },
          requestSingleInstanceLock: () => true,
          on: (ev, fn) => { appListeners.set(ev, [...(appListeners.get(ev) ?? []), fn]); },
          quit: vi.fn(),
          getPath: () => mkTmp('bf630-ud-'),
          setPath: vi.fn(),
          commandLine: { appendSwitch: (sw, val) => { order.push(`switch:${sw}=${val ?? ''}`); } },
        },
        BrowserWindow: class { constructor() { return makeFakeWindow().win; } } as unknown as ElectronModuleLike['BrowserWindow'],
        ipcMain: { handle: vi.fn(), on: vi.fn() },
        Menu: { buildFromTemplate: (t) => t, setApplicationMenu: vi.fn() },
        Tray: vi.fn() as unknown as ElectronModuleLike['Tray'],
        dialog: { showErrorBox: vi.fn(), showOpenDialog: async () => ({ canceled: true, filePaths: [] }) },
        shell: { openExternal: async () => {}, openPath: async () => '' },
      };
      const running = await launchElectronRuntime(fakeEl, {
        resourcesDir: resDir,
        entryDir,
        argv,
        env: { BOTFLOW_DATA_DIR: mkTmp('bf630-dd-'), ...envExtra },
        skipManifestCheck: true,
        spawnCoreFn: () => makeFakeChild(),
        platform: 'linux',
      });
      await running!.shutdown();
      return { order, appListeners };
    };

    const wlDefault = await runCase(
      { XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-0', DISPLAY: ':0', BOTFLOW_DISABLE_GPU: '1' },
      ['--port', '42312'],
    );
    const readyIdx = wlDefault.order.indexOf('whenReady');
    expect(wlDefault.order.indexOf('disableHardwareAcceleration')).toBeGreaterThanOrEqual(0);
    expect(wlDefault.order.indexOf('disableHardwareAcceleration')).toBeLessThan(readyIdx);
    expect(wlDefault.order.indexOf('switch:ozone-platform-hint=auto')).toBeGreaterThanOrEqual(0);
    expect(wlDefault.order.indexOf('switch:ozone-platform-hint=auto')).toBeLessThan(readyIdx);
    expect(wlDefault.order).toContain('switch:enable-features=WebRTCPipeWireCapturer');
    expect(wlDefault.appListeners.has('child-process-gone')).toBe(true);

    const x11 = await runCase(
      { XDG_SESSION_TYPE: 'wayland', DISPLAY: ':0', BOTFLOW_OZONE_PLATFORM: 'x11' },
      ['--port', '42314'],
    );
    expect(x11.order).toContain('switch:ozone-platform=x11');
    expect(x11.order).not.toContain('switch:ozone-platform-hint=auto');

    const cliArg = await runCase(
      { XDG_SESSION_TYPE: 'wayland', DISPLAY: ':0' },
      ['--port', '42316', '--ozone-platform=wayland'],
    );
    expect(cliArg.order.some((x) => x.startsWith('switch:ozone-platform'))).toBe(false);

    const buildSh = fs.readFileSync(path.resolve(import.meta.dirname, '../../../../packaging/linux/build_linux.sh'), 'utf8');
    expect(buildSh).toContain('BOTFLOW_OZONE_PLATFORM');
    expect(buildSh).toContain('--ozone-platform-hint=auto');
    expect(buildSh).toContain('--ozone-platform="${BOTFLOW_OZONE_PLATFORM}"');
    expect(buildSh).toContain('--enable-features=WebRTCPipeWireCapturer');
  });
});
