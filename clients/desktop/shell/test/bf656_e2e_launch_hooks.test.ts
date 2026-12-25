import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { buildCoreEnv, CoreSupervisor, type CoreChildLike } from '../common/core-supervisor.js';
import { launchElectronRuntime, type ElectronModuleLike } from '../common/electron-entry.js';
import type { BrowserWindowLike, BrowserWindowOptions } from '../common/index.js';

const tmpDirs: string[] = [];
const mkTmp = (prefix: string): string => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  tmpDirs.push(dir);
  return dir;
};

afterEach(() => {
  for (const d of tmpDirs.splice(0)) fs.rmSync(d, { recursive: true, force: true });
  delete process.env.BOTFLOW_BIND_LOOPBACK;
  vi.restoreAllMocks();
});

function makeFakeChild(): CoreChildLike {
  const ev = new EventEmitter();
  return {
    pid: 43210,
    kill: () => { queueMicrotask(() => ev.emit('exit', 0, 'SIGTERM')); return true; },
    on: (e, cb) => ev.on(e, cb),
    once: (e, cb) => ev.once(e, cb),
  };
}

function makeElectronMock(isPackaged = false) {
  const capturedWinOpts: BrowserWindowOptions[] = [];
  const showInactiveCalls = vi.fn();
  const appEv = new EventEmitter();
  const el: ElectronModuleLike = {
    app: {
      isPackaged, whenReady: async () => undefined, requestSingleInstanceLock: () => true,
      on: (e, fn) => { appEv.on(e, fn); }, quit: vi.fn(), getPath: () => mkTmp('bf656-ud-'), setPath: vi.fn(),
    },
    BrowserWindow: class MockWin implements BrowserWindowLike {
      readonly webContents = {
        send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => 'file:///index.html',
        loadURL: vi.fn(), capturePage: vi.fn(async () => ({ toDataURL: () => '' })),
        executeJavaScript: vi.fn(async () => undefined), on: vi.fn(),
      };
      constructor(wOpts: BrowserWindowOptions) { capturedWinOpts.push(wOpts); }
      show = vi.fn(); showInactive = showInactiveCalls; hide = vi.fn(); focus = vi.fn();
      restore = vi.fn(); minimize = vi.fn(); maximize = vi.fn(); unmaximize = vi.fn();
      isMaximized = () => false; isMinimized = () => false; isDestroyed = () => false;
      close = vi.fn(); destroy = vi.fn(); on = vi.fn(); loadURL = vi.fn();
    },
    ipcMain: { handle: vi.fn(), on: vi.fn() },
    Menu: { buildFromTemplate: vi.fn(() => ({})), setApplicationMenu: vi.fn() },
    Tray: class { setToolTip = vi.fn(); setContextMenu = vi.fn(); on = vi.fn(); destroy = vi.fn(); },
    dialog: { showErrorBox: vi.fn(), showOpenDialog: vi.fn(async () => ({ canceled: true, filePaths: [] })) },
    shell: { openExternal: vi.fn(async () => undefined), openPath: vi.fn(async () => '') },
  };
  return { el, capturedWinOpts, showInactiveCalls };
}

describe('BF-656 E2E opt-in shell launch hooks', () => {
  it('CoreSupervisor appends --host 127.0.0.1 only when BOTFLOW_BIND_LOOPBACK=1', async () => {
    const resDir = mkTmp('bf656-sup-res-'), dataDir = mkTmp('bf656-sup-data-');
    const supOff = new CoreSupervisor({
      coreBinaryPath: '/bin/fake-core', resourcesDir: resDir, dataDir, port: 41700, httpPort: 41701,
      logPath: path.join(dataDir, 'core.log'), skipManifestCheck: true, spawnFn: () => makeFakeChild(),
    });
    supOff.start();
    expect(supOff.spawnArgs).not.toContain('--host');
    await supOff.stop();

    process.env.BOTFLOW_BIND_LOOPBACK = '1';
    const supOn = new CoreSupervisor({
      coreBinaryPath: '/bin/fake-core', resourcesDir: resDir, dataDir, port: 41702, httpPort: 41703,
      logPath: path.join(dataDir, 'core.log'), skipManifestCheck: true, spawnFn: () => makeFakeChild(),
    });
    supOn.start();
    const hostIdx = supOn.spawnArgs.indexOf('--host');
    expect(hostIdx).toBeGreaterThan(-1);
    expect(supOn.spawnArgs[hostIdx + 1]).toBe('127.0.0.1');
    await supOn.stop();
  });

  it('launchElectronRuntime honors BOTFLOW_E2E_BACKGROUND=1 off-screen showInactive & BOTFLOW_RESOURCES_DIR', async () => {
    const resDir = mkTmp('bf656-res-');
    fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true }); fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<!doctype html>'); fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core.exe'), '');
    const { el, capturedWinOpts, showInactiveCalls } = makeElectronMock(false);
    const running = await launchElectronRuntime(el, {
      env: { BOTFLOW_RESOURCES_DIR: resDir, BOTFLOW_E2E_BACKGROUND: '1', BOTFLOW_QUIT_ON_CLOSE: '1' },
      argv: ['--port', '41710', '--http-port', '41711'],
      skipManifestCheck: true, spawnCoreFn: () => makeFakeChild(), platform: 'win32',
    });
    expect(running).not.toBeNull();
    expect(capturedWinOpts).toHaveLength(1);
    expect(capturedWinOpts[0]).toMatchObject({ x: -10000, y: -10000, show: false, skipTaskbar: true });
    expect(showInactiveCalls).toHaveBeenCalledTimes(1);
    await running!.shutdown();
  });

  it('buildCoreEnv strips PATH & isolates HOME/USERPROFILE only when BOTFLOW_E2E_NO_VENDOR_CLI=1', () => {
    const fakeBin = path.join(os.tmpdir(), 'bf656-bin'), fakeHome = path.join(os.tmpdir(), 'bf656-home');
    const stripped = buildCoreEnv({ Path: fakeBin, USERPROFILE: fakeHome, BOTFLOW_DATA_DIR: '/iso', BOTFLOW_E2E_NO_VENDOR_CLI: '1' }, 'win32');
    expect(stripped.PATH).toBe(''); expect(stripped.Path).toBeUndefined(); expect(stripped.USERPROFILE).toBe('/iso');
    expect(buildCoreEnv({ Path: fakeBin }, 'win32').PATH).toContain(fakeBin);
  });
});
