import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { buildCoreEnv, CoreSupervisor, type CoreChildLike } from '../common/core-supervisor.js';
import type { AppLike, BrowserWindowLike } from '../common/index.js';
import { IPC_CHANNELS } from '../common/ipc-bridge.js';
import { bootstrapShell } from '../common/main.js';
import {
  buildStorageDirInfo,
  readStorageDirPref,
  STORAGE_DIR_PREF_FILE,
  validateStorageDirCandidate,
  writeStorageDirPref,
} from '../common/storage-dir-pref.js';
import { macPlatformAdapter } from '../plat/mac/window_mac.js';

const tmpDirs: string[] = [];
const mkTmp = (prefix: string) => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  tmpDirs.push(dir);
  return dir;
};
const mkPosixTmp = (prefix: string) => {
  if (process.platform !== 'win32') return mkTmp(prefix);
  const dir = fs.mkdtempSync(path.join(process.cwd(), `.tmp-${prefix}`));
  tmpDirs.push(dir);
  return dir.replace(/^[a-zA-Z]:/, '');
};
afterEach(() => {
  while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true });
});

function makeFakeWindow(): BrowserWindowLike {
  const emitter = new EventEmitter();
  return {
    webContents: {
      send: vi.fn(),
      setZoomFactor: vi.fn(),
      getZoomFactor: () => 1,
      getURL: () => 'http://127.0.0.1:41688',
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
    maximize: vi.fn(),
    unmaximize: vi.fn(),
    isMaximized: () => false,
    isMinimized: () => false,
    close: vi.fn(),
    destroy: vi.fn(),
    on: (e, fn) => {
      emitter.on(e, fn);
    },
  };
}

function makeFakeChild(): CoreChildLike {
  const emitter = new EventEmitter();
  return {
    pid: 9901,
    stdin: { write: vi.fn(), end: vi.fn() },
    kill: () => {
      queueMicrotask(() => emitter.emit('exit', 0, 'SIGTERM'));
      return true;
    },
    on: (ev, cb) => emitter.on(ev, cb),
    once: (ev, cb) => emitter.once(ev, cb),
  };
}

describe('P3 Wave 1 Shell: PATH injection (P0-4) & Storage Dir Persistence (P0-14)', () => {
  it('prepends resourcesDir/bin to PATH and appends cargo/bun/pnpm without duplicates', () => {
    const resDir = mkPosixTmp('bf-res-');
    const resBin = path.join(resDir, 'bin');
    fs.mkdirSync(resBin, { recursive: true });

    const fakeHome = mkPosixTmp('bf-home-');
    const cargoBin = path.join(fakeHome, '.cargo', 'bin');
    const bunBin = path.join(fakeHome, '.bun', 'bin');
    const macPnpm = path.join(fakeHome, 'Library', 'pnpm');
    const linuxPnpm = path.join(fakeHome, '.local', 'share', 'pnpm');
    for (const d of [cargoBin, bunBin, macPnpm, linuxPnpm]) fs.mkdirSync(d, { recursive: true });

    const env = buildCoreEnv(
      { HOME: fakeHome, PATH: `/usr/bin:${cargoBin}` },
      'darwin',
      () => '',
      resDir,
    );
    const segs = (env.PATH ?? '').split(':');
    expect(segs[0]).toBe(resBin);
    expect(segs.indexOf('/usr/bin')).toBe(1);
    expect(segs.filter((s) => s === cargoBin)).toHaveLength(1);
    expect(segs).toContain(bunBin);
    expect(segs).toContain(macPnpm);
    expect(segs).toContain(linuxPnpm);

    let spawnedPath = '';
    const sup = new CoreSupervisor({
      coreBinaryPath: path.join(resBin, 'botflow-core'),
      resourcesDir: resDir,
      dataDir: mkTmp('bf-data-'),
      port: 41688,
      logPath: '/tmp/bf.log',
      skipManifestCheck: true,
      spawnFn: (_cmd, _args, opts) => {
        spawnedPath = opts.env.PATH ?? '';
        return makeFakeChild();
      },
    });
    sup.start();
    expect(spawnedPath.split(path.delimiter)[0]).toBe(resBin);
    void sup.stop();
  });

  it('D-P1-04: deduplicates Windows Path/PATH keys, prepends resources/bin, and appends Windows CLI dirs', () => {
    const resDir = mkTmp('bf-win-res-');
    const resBin = path.join(resDir, 'bin');
    const winHome = mkTmp('bf-win-home-');
    const winAppData = mkTmp('bf-win-appdata-');
    const winLocalAppData = mkTmp('bf-win-local-');
    const extraPath = mkTmp('bf-win-ep-');
    const extraBin = mkTmp('bf-win-eb-');

    const localBin = path.join(winHome, '.local', 'bin');
    const npmBin = path.join(winAppData, 'npm');
    const cargoBin = path.join(winHome, '.cargo', 'bin');
    const bunBin = path.join(winHome, '.bun', 'bin');
    const pnpmBin = path.join(winLocalAppData, 'pnpm');
    const opencodeBin = path.join(winHome, '.opencode', 'bin');
    const voltaBin = path.join(winHome, '.volta', 'bin');
    for (const d of [resBin, localBin, npmBin, cargoBin, bunBin, pnpmBin, opencodeBin, voltaBin]) {
      fs.mkdirSync(d, { recursive: true });
    }

    const sysBin = ['C:', 'Windows', 'System32'].join('\\');
    const toolsBin = ['C:', 'Tools'].join('\\');
    const env = buildCoreEnv(
      {
        Path: `${sysBin};${cargoBin.toUpperCase()}`,
        PATH: `${sysBin.toLowerCase()};${toolsBin}`,
        USERPROFILE: winHome,
        APPDATA: winAppData,
        LOCALAPPDATA: winLocalAppData,
        BOTFLOW_EXTRA_PATH: extraPath,
        BOTFLOW_EXTRA_BIN_DIRS: extraBin,
      },
      'win32',
      undefined,
      resDir,
    );

    // Must collapse Path + PATH into single canonical PATH key (zero Path shadowing in CreateProcessW)
    const pathKeys = Object.keys(env).filter((k) => k.toLowerCase() === 'path');
    expect(pathKeys).toEqual(['PATH']);
    const segs = (env.PATH ?? '').split(';');
    expect(segs[0]).toBe(resBin);
    expect(segs.filter((s) => s.toLowerCase() === sysBin.toLowerCase())).toHaveLength(1);
    expect(segs.filter((s) => s.toLowerCase() === cargoBin.toLowerCase())).toHaveLength(1);
    for (const expected of [extraPath, extraBin, localBin, npmBin, bunBin, pnpmBin, opencodeBin, voltaBin]) {
      expect(segs).toContain(expected);
    }
  });

  it('persists storage-dir.json, rejects unsafe dirs, and boots CoreSupervisor with saved dir', async () => {
    const userDataDir = mkTmp('bf-ud-');
    const customDir = path.join(mkTmp('bf-custom-'), 'botflow-data');
    const defaultDir = path.join(userDataDir, 'data');
    const winUserDir = ['C:', 'Temp', 'bf-ud'].join('\\');

    expect(validateStorageDirCandidate('../escape', '/tmp/bf-ud', 'darwin')).toBeNull();
    expect(validateStorageDirCandidate('//server/share', '/tmp/bf-ud', 'darwin')).toBeNull();
    expect(validateStorageDirCandidate('/tmp/bf-ud', '/tmp/bf-ud', 'darwin')).toBeNull();
    expect(validateStorageDirCandidate('../escape', winUserDir, 'win32')).toBeNull();
    expect(validateStorageDirCandidate('\\\\server\\share', winUserDir, 'win32')).toBeNull();
    expect(validateStorageDirCandidate(userDataDir, userDataDir)).toBeNull();

    const saved = writeStorageDirPref(userDataDir, customDir, defaultDir);
    expect(saved).toBe(path.resolve(customDir));
    expect(fs.existsSync(path.join(userDataDir, STORAGE_DIR_PREF_FILE))).toBe(true);
    expect(readStorageDirPref(userDataDir)).toBe(path.resolve(customDir));

    const infoBeforeRestart = buildStorageDirInfo({
      activeDataDir: defaultDir,
      userDataDir,
      defaultDataDir: defaultDir,
      isolated: false,
    });
    expect(infoBeforeRestart.pendingRestart).toBe(true);
    expect(infoBeforeRestart.configuredDataDir).toBe(path.resolve(customDir));

    const handlers = new Map<string, (e: unknown, ...a: unknown[]) => unknown>();
    let spawnedArgs: string[] = [];
    const appEv = new EventEmitter();
    const app: AppLike = {
      requestSingleInstanceLock: () => true,
      on: (e, fn) => {
        appEv.on(e, fn);
      },
      quit: vi.fn(),
      getPath: () => userDataDir,
    };

    const running = bootstrapShell({
      app,
      ipcMain: {
        handle: (ch, fn) => {
          handlers.set(ch, fn);
        },
      },
      createWindow: () => makeFakeWindow(),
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
      resourcesDir: mkTmp('bf-res2-'),
      preloadPath: '/tmp/preload.cjs',
      uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: macPlatformAdapter,
      skipManifestCheck: true,
      spawnCoreFn: (_c, a) => {
        spawnedArgs = [...a];
        return makeFakeChild();
      },
      argv: [],
    });

    expect(running).not.toBeNull();
    expect(spawnedArgs).toContain(path.resolve(customDir));

    const nextDir = path.join(mkTmp('bf-next-'), 'data2');
    const setRes = (await handlers.get(IPC_CHANNELS.setStorageDirPref)?.({}, nextDir)) as {
      ok: boolean;
      needsRestart: boolean;
    };
    expect(setRes).toEqual({ ok: true, needsRestart: true });
    expect(readStorageDirPref(userDataDir)).toBe(path.resolve(nextDir));

    const infoAfterSet = (await handlers.get(IPC_CHANNELS.getStorageDirInfo)?.({})) as {
      currentDir: string;
      configuredDataDir?: string | null;
      pendingRestart?: boolean;
    };
    expect(infoAfterSet.currentDir).toBe(path.resolve(customDir));
    expect(infoAfterSet.configuredDataDir).toBe(path.resolve(nextDir));
    expect(infoAfterSet.pendingRestart).toBe(true);

    // Resetting to defaultDir removes storage-dir.json
    await handlers.get(IPC_CHANNELS.setStorageDirPref)?.({}, defaultDir);
    expect(readStorageDirPref(userDataDir)).toBeNull();
    await running!.shutdown();
  });
});
