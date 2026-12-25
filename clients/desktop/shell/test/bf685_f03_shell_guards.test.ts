import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { launchElectronRuntime, type ElectronModuleLike } from '../common/electron-entry.js';
import type { BrowserWindowLike, MenuItemSpec, TrayLike } from '../common/index.js';
import { TrayManager } from '../common/tray-manager.js';

const tmpDirs: string[] = [];
function mkTmp(prefix: string): string {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  tmpDirs.push(dir);
  return dir;
}

afterEach(() => {
  while (tmpDirs.length > 0) {
    const d = tmpDirs.pop()!;
    fs.rmSync(d, { recursive: true, force: true });
  }
});

function createFakeChild() {
  const ee = new EventEmitter();
  return {
    ee,
    child: Object.assign(ee, {
      pid: 42424,
      stdin: { write: vi.fn(), end: vi.fn() },
      stdout: new EventEmitter(),
      stderr: new EventEmitter(),
      kill: vi.fn(() => true),
    }),
  };
}

function createFakeElectron(opts?: { omitWebContentsView?: boolean }) {
  const appEvents = new Map<string, Array<(...a: unknown[]) => void>>();
  const winEvents = new Map<string, Array<(...a: unknown[]) => void>>();
  const builtMenus: MenuItemSpec[][] = [];
  const winHide = vi.fn();
  const trayCtorCalls = vi.fn();
  const win: BrowserWindowLike = {
    webContents: {
      send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1,
      getURL: () => 'file:///ui/index.html', loadURL: vi.fn(),
      capturePage: vi.fn(async () => ({ toDataURL: () => 'data:image/png;base64,' })),
      executeJavaScript: vi.fn(async () => null), on: vi.fn(),
    },
    show: vi.fn(), hide: winHide, focus: vi.fn(), restore: vi.fn(),
    minimize: vi.fn(), maximize: vi.fn(), unmaximize: vi.fn(),
    isMaximized: () => false, isMinimized: () => false, isDestroyed: () => false,
    close: vi.fn(), destroy: vi.fn(), loadURL: vi.fn(),
    on: (ev, fn) => { const list = winEvents.get(ev) ?? []; list.push(fn); winEvents.set(ev, list); },
  };

  class FakeWindow { constructor() { return win as unknown as FakeWindow; } }
  class FakeTray implements TrayLike {
    constructor(ico: string) { trayCtorCalls(ico); }
    setToolTip = vi.fn();
    setContextMenu = vi.fn();
    on = vi.fn();
    destroy = vi.fn();
  }
  const el: ElectronModuleLike = {
    app: {
      requestSingleInstanceLock: () => true,
      on: (ev, fn) => { const list = appEvents.get(ev) ?? []; list.push(fn); appEvents.set(ev, list); },
      quit: vi.fn(),
      getPath: () => mkTmp('bf-f03-ud-'),
      whenReady: async () => undefined,
      isPackaged: false,
    },
    BrowserWindow: FakeWindow as unknown as ElectronModuleLike['BrowserWindow'],
    ...(opts?.omitWebContentsView ? {} : { WebContentsView: class { webContents = win.webContents; setBounds = vi.fn(); setVisible = vi.fn(); } as unknown as ElectronModuleLike['WebContentsView'] }),
    ipcMain: { handle: vi.fn(), on: vi.fn() },
    Menu: {
      buildFromTemplate: (t: MenuItemSpec[]) => { builtMenus.push(t); return { template: t }; },
      setApplicationMenu: vi.fn(),
    },
    Tray: FakeTray as unknown as ElectronModuleLike['Tray'],
    dialog: { showErrorBox: vi.fn(), showOpenDialog: vi.fn(async () => ({ canceled: true, filePaths: [] })) },
    shell: { openExternal: vi.fn(async () => undefined), openPath: vi.fn(async () => '') },
  };
  return { el, win, winEvents, winHide, builtMenus, trayCtorCalls };
}

describe('S5b F03 D1-D3 shell fail-closed WebContentsView, nullable createTray & real TrayManager state', () => {
  it('D1+D2: fails closed when WebContentsView is absent and returns null tray (never hides window) when tray icon is missing', async () => {
    const resDir = mkTmp('bf-f03-res-');
    const entryDir = mkTmp('bf-f03-ent-');
    const dataDir = mkTmp('bf-f03-data-');
    const { el, winEvents, winHide, trayCtorCalls } = createFakeElectron({ omitWebContentsView: true });
    const child = createFakeChild();

    const running = await launchElectronRuntime(el, {
      resourcesDir: resDir,
      entryDir,
      argv: ['--port', '42310'],
      env: { BOTFLOW_DATA_DIR: dataDir },
      skipManifestCheck: true,
      spawnCoreFn: () => child.child,
      platform: 'darwin',
    });
    expect(running).not.toBeNull();

    // D1: missing WebContentsView must fail closed rather than aliasing mainWindow.webContents
    expect(() => running!.browserViews.getOrCreateView(1)).toThrow('WebContentsView unavailable in Electron runtime');

    // D2: missing tray icon file returns null -> tray inactive & close event does NOT hide window
    expect(trayCtorCalls).not.toHaveBeenCalled();
    expect(running!.tray.isTrayActive).toBe(false);
    expect(running!.tray.shouldHideOnClose).toBe(false);
    const preventDefault = vi.fn();
    for (const fn of winEvents.get('close') ?? []) fn({ preventDefault });
    expect(preventDefault).not.toHaveBeenCalled();
    expect(winHide).not.toHaveBeenCalled();

    await running!.shutdown();
  });

  it('D3: TrayManager starts with truthful starting label (never hardcoded 核心主设备) and main.ts wires real CoreSupervisor states to tray menu', async () => {
    const builtStandalone: MenuItemSpec[][] = [];
    const fakeWin = createFakeElectron().win;
    const standaloneTray = new TrayManager({
      supportsTray: true,
      createTray: () => ({ setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() }),
      buildMenu: (t) => { builtStandalone.push(t); return t; },
      onQuit: vi.fn(),
    });
    standaloneTray.attach(fakeWin);
    expect(builtStandalone[0]?.map((i) => i.label).join('|')).toContain('本机服务 · 启动中');
    expect(builtStandalone[0]?.map((i) => i.label).join('|')).not.toContain('核心主设备');

    // Now verify real bootstrapShell / launchElectronRuntime wiring from CoreSupervisor onStateChange
    const resDir = mkTmp('bf-f03-res2-');
    const entryDir = mkTmp('bf-f03-ent2-');
    const dataDir = mkTmp('bf-f03-data2-');
    fs.mkdirSync(path.join(resDir, 'icons'), { recursive: true });
    fs.writeFileSync(path.join(resDir, 'icons', 'trayTemplate.png'), 'png');

    const { el, builtMenus } = createFakeElectron();
    const child = createFakeChild();
    const running = await launchElectronRuntime(el, {
      resourcesDir: resDir,
      entryDir,
      argv: ['--port', '42320'],
      env: { BOTFLOW_DATA_DIR: dataDir },
      skipManifestCheck: true,
      spawnCoreFn: () => child.child,
      platform: 'darwin',
    });
    expect(running).not.toBeNull();
    expect(running!.tray.isTrayActive).toBe(true);

    // After supervisor.start(), tray menu reflects live 'running' state
    const lastLabels = () => builtMenus[builtMenus.length - 1]?.map((i) => i.label ?? '').join('|') ?? '';
    expect(lastLabels()).toContain('本机服务 · 运行中');
    expect(lastLabels()).not.toContain('核心主设备');

    // Unexpected child exit transitions supervisor to 'restarting' -> updates live tray status
    child.ee.emit('exit', 1, null);
    expect(lastLabels()).toContain('本机服务 · 重启中');

    await running!.shutdown();
  });
});
