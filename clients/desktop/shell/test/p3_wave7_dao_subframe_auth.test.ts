import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import vm from 'node:vm';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { CoreChildLike } from '../common/core-supervisor.js';
import {
  attachPluginSubframeAuth,
  launchElectronRuntime,
  type ElectronModuleLike,
  type WebFrameMainLike,
} from '../common/electron-entry.js';
import type { BrowserWindowLike } from '../common/index.js';
import { PluginHost, readDaoServeToken, resolveDaoRuntime } from '../common/plugin-host.js';

const tmpDirs: string[] = [];
const mkTmp = (prefix: string) => {
  const d = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  tmpDirs.push(d);
  return d;
};
afterEach(() => {
  while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true });
});

function writeServeToken(homeDir: string, port: number, tokenValue: string): string {
  const dir = path.join(homeDir, '.dao-local');
  fs.mkdirSync(dir, { recursive: true });
  const p = path.join(dir, `serve-${port}.json`);
  fs.writeFileSync(p, JSON.stringify({ port, 用户: tokenValue }, null, 2), 'utf8');
  return p;
}

function makeChild(pid: number): { child: CoreChildLike; emitExit: () => void } {
  const em = new EventEmitter();
  return {
    child: {
      pid,
      stdin: { write: vi.fn(), end: vi.fn() },
      kill: () => {
        queueMicrotask(() => em.emit('exit', 0, 'SIGTERM'));
        return true;
      },
      on: (ev, cb) => em.on(ev, cb),
      once: (ev, cb) => em.once(ev, cb),
    },
    emitExit: () => { em.emit('exit', 0, null); },
  };
}

function makeFakeWindow(): { win: BrowserWindowLike; wcEmitter: EventEmitter } {
  const winEmitter = new EventEmitter();
  const wcEmitter = new EventEmitter();
  const win: BrowserWindowLike = {
    webContents: {
      send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1,
      getURL: () => 'file:///ui/index.html', loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn(),
      on: (ev: string, fn: (...a: unknown[]) => void) => { wcEmitter.on(ev, fn); },
    } as BrowserWindowLike['webContents'],
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(),
    minimize: vi.fn(), maximize: vi.fn(), unmaximize: vi.fn(),
    isMaximized: () => false, isMinimized: () => false, close: vi.fn(), destroy: vi.fn(),
    on: (e, fn) => { winEmitter.on(e, fn); },
  };
  return { win, wcEmitter };
}

describe('QA R4 BF-358: dao serve subframe auto-auth injection & Finder dao/DAO_ROOT discovery', () => {
  it('reads ~/.dao-local/serve-<port>.json 用户 token, refreshes on repeated ensureLoopback, clears on disable/exit, and never leaks token in listPlugins/ensureLoopback', async () => {
    const homeDir = mkTmp('bf-r4-home-');
    const plugDir = mkTmp('bf-r4-plug-');
    const port = 49851;
    const tokV1 = 'dao-human-token-v1-"quote"';
    const tokV2 = 'dao-human-token-v2-rotated';

    // Delayed token file write (tests readDaoServeToken retry loop)
    setTimeout(() => { writeServeToken(homeDir, port, tokV1); }, 35);
    expect(await readDaoServeToken(port, homeDir, 600)).toBe(tokV1);

    const rec = makeChild(6501);
    const host = new PluginHost({
      daoHomeDir: homeDir,
      tokenWaitMs: 300,
      readyTimeoutMs: 200,
      readyIntervalMs: 10,
      allocPortFn: async () => port,
      healthCheckFn: async (u) => u.includes(`:${port}`),
      spawnFn: () => rec.child,
    });
    host.registerManifest({
      schemaVersion: 1, id: 'dao-code-flow', name: 'dao · 研发流', version: '1.0.0', rootDir: plugDir,
      mode: 'loopback', entry: 'http://127.0.0.1:8765', healthPath: '/', portMode: 'dynamic',
      trusted: true, runtime: { command: 'dao', args: ['--flow', 'code-flow', 'serve', '--port', '${PORT}', '--exit-on-stdin-eof'] },
    });

    const res1 = await host.ensureLoopback('dao-code-flow');
    expect(res1).toEqual({
      pid: 6501, port, reused: false, origin: `http://127.0.0.1:${port}`, entryUrl: `http://127.0.0.1:${port}`,
    });
    // Token is cached strictly by exact origin and never leaked in listPlugins or ensureLoopback result
    expect(host.getSubframeAuthToken(`http://127.0.0.1:${port}`)).toBe(tokV1);
    expect(host.getSubframeAuthToken(`http://127.0.0.1:${port + 1}`)).toBeNull();
    expect(host.getSubframeAuthToken('https://evil.example.com')).toBeNull();
    expect(JSON.stringify(res1)).not.toContain(tokV1);
    expect(JSON.stringify(host.listPlugins())).not.toContain(tokV1);

    // Token rotates on disk -> repeated ensureLoopback (refresh) picks up rotated token immediately
    writeServeToken(homeDir, port, tokV2);
    const res2 = await host.ensureLoopback('dao-code-flow');
    expect(res2.reused).toBe(true);
    expect(JSON.stringify(res2)).not.toContain(tokV2);
    expect(host.getSubframeAuthToken(`http://127.0.0.1:${port}`)).toBe(tokV2);

    // Child exit immediately clears cached token
    rec.emitExit();
    expect(host.getSubframeAuthToken(`http://127.0.0.1:${port}`)).toBeNull();

    // External already-running service reuse also reads token, and setEnabled(false) clears it immediately
    const extPort = 49852;
    const extTok = 'dao-external-reuse-tok';
    writeServeToken(homeDir, extPort, extTok);
    const extHost = new PluginHost({
      daoHomeDir: homeDir,
      tokenWaitMs: 200,
      healthCheckFn: async () => true,
    });
    extHost.registerManifest({
      schemaVersion: 1, id: 'dao-video-flow', name: 'dao · 视频流', version: '1.0.0', rootDir: plugDir,
      mode: 'loopback', entry: `http://127.0.0.1:${extPort}`, healthPath: '/', portMode: 'dynamic',
      trusted: true, runtime: { command: 'dao', args: ['serve', '--port', '${PORT}'] },
    });
    const extRes = await extHost.ensureLoopback('dao-video-flow');
    expect(extRes.reused).toBe(true);
    expect(extHost.getSubframeAuthToken(`http://127.0.0.1:${extPort}`)).toBe(extTok);
    expect(extHost.setEnabled('dao-video-flow', false).ok).toBe(true);
    expect(extHost.getSubframeAuthToken(`http://127.0.0.1:${extPort}`)).toBeNull();
  });

  it('injects sessionStorage dao-token only into matching local subframe, ignores mainFrame and non-matching origins, and triggers retry once', async () => {
    const { win, wcEmitter } = makeFakeWindow();
    const token = 'tok-sub-"safe"';
    const executedByFrame = new Map<string, string[]>();
    const storageMap = new Map<string, string>();
    let retryClicks = 0;
    const retryBtn = { click: () => { retryClicks += 1; } };

    const makeFrame = (key: string, url: string, origin: string): WebFrameMainLike => ({
      url,
      origin,
      executeJavaScript: async (code: string) => {
        const list = executedByFrame.get(key) ?? [];
        list.push(code);
        executedByFrame.set(key, list);
        if (key === 'dao') {
          const ctx = vm.createContext({
            window: {
              sessionStorage: { setItem: (k: string, v: string) => { storageMap.set(k, v); } },
            },
            document: {
              querySelector: (sel: string) => (sel === '#dk-alert.on [data-a="retry"]' ? retryBtn : null),
            },
            setTimeout,
          });
          // Simulate shared window object across did-frame-navigate + did-frame-finish-load
          vm.runInContext(code, ctx);
        }
      },
    });

    const frames = new Map<string, WebFrameMainLike>([
      ['1:10', makeFrame('main', 'file:///ui/index.html', 'file://')],
      ['1:11', makeFrame('dao', 'http://127.0.0.1:49860/?embed=1', 'http://127.0.0.1:49860')],
      ['1:12', makeFrame('otherPort', 'http://127.0.0.1:49861/', 'http://127.0.0.1:49861')],
      ['1:13', makeFrame('thirdParty', 'https://attacker.example.com/', 'https://attacker.example.com')],
    ]);

    attachPluginSubframeAuth(
      win,
      (origin) => (origin === 'http://127.0.0.1:49860' ? token : null),
      { fromId: (pid, rid) => frames.get(`${pid}:${rid}`) ?? null },
    );

    // 1. isMainFrame === true -> strictly ignored
    wcEmitter.emit('did-frame-navigate', {}, 'http://127.0.0.1:49860/', 200, 'OK', true, 1, 11);
    wcEmitter.emit('did-frame-finish-load', {}, true, 1, 11);
    expect(executedByFrame.size).toBe(0);

    // 2. Non-matching port and third-party origin -> strictly ignored (zero cross-origin leak)
    wcEmitter.emit('did-frame-navigate', {}, 'http://127.0.0.1:49861/', 200, 'OK', false, 1, 12);
    wcEmitter.emit('did-frame-finish-load', {}, false, 1, 13);
    expect(executedByFrame.size).toBe(0);

    // 3. Exact matching local subframe -> injects sessionStorage dao-token and clicks retry button
    wcEmitter.emit('did-frame-finish-load', {}, false, 1, 11);
    await new Promise((r) => setTimeout(r, 15));
    expect(executedByFrame.get('dao')).toHaveLength(1);
    expect(storageMap.get('dao-token')).toBe(token);
    expect(retryClicks).toBe(1);

    // 4. Verify launchElectronRuntime wires attachPluginSubframeAuth automatically
    const resDir = mkTmp('bf-r4-rt-res-');
    const dataDir = mkTmp('bf-r4-rt-data-');
    const entryDir = path.join(resDir, 'app', 'shell', 'common');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true });
    fs.mkdirSync(entryDir, { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core.exe'), 'MZ');
    fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<h1>ui</h1>');
    fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');
    const rtWin = makeFakeWindow();
    const fromIdSpy = vi.fn(() => null);
    class FakeWin { constructor() { return rtWin.win as unknown as FakeWin; } }
    const fakeEl: ElectronModuleLike = {
      app: {
        isPackaged: false, whenReady: async () => {}, requestSingleInstanceLock: () => true,
        on: vi.fn(), quit: vi.fn(), getPath: () => mkTmp('bf-r4-ud-'), setPath: vi.fn(),
      },
      BrowserWindow: FakeWin as unknown as ElectronModuleLike['BrowserWindow'],
      ipcMain: { handle: vi.fn(), on: vi.fn() },
      Menu: { buildFromTemplate: (t) => t, setApplicationMenu: vi.fn() },
      Tray: vi.fn() as unknown as ElectronModuleLike['Tray'],
      dialog: { showErrorBox: vi.fn(), showOpenDialog: async () => ({ canceled: true, filePaths: [] }) },
      shell: { openExternal: async () => {}, openPath: async () => '' },
      webFrameMain: { fromId: fromIdSpy },
    };
    const running = await launchElectronRuntime(fakeEl, {
      resourcesDir: resDir, entryDir, argv: ['--port', '42195'],
      env: { BOTFLOW_DATA_DIR: dataDir }, skipManifestCheck: true,
      spawnCoreFn: () => makeChild(6502).child,
    });
    expect(running).not.toBeNull();
    rtWin.wcEmitter.emit('did-frame-finish-load', {}, false, 2, 22);
    expect(fromIdSpy).toHaveBeenCalledWith(2, 22);
    await running!.shutdown();
  });

  it('discovers dao binary and DAO_ROOT dynamically via env, homeDir, and macOS volumesDir without hardcoded personal paths', async () => {
    const fakeHome = mkTmp('bf-r4-find-home-');
    const fakeVols = mkTmp('bf-r4-find-vols-');
    const volBinDir = path.join(fakeVols, 'MockDisk', 'Developer', 'bin');
    const volDaoBin = path.join(volBinDir, 'dao');
    const volDaoRoot = path.join(fakeVols, 'MockDisk', 'Developer', 'Projects', 'dao');
    fs.mkdirSync(volBinDir, { recursive: true });
    fs.mkdirSync(volDaoRoot, { recursive: true });
    fs.writeFileSync(volDaoBin, '#!/bin/sh\nexit 0\n', { mode: 0o755 });

    // 1. Finder-like minimal PATH on macOS -> discovers dynamic volume dao + DAO_ROOT and prepends bin dir to PATH
    const r1 = resolveDaoRuntime('dao', { PATH: '/usr/bin:/bin' }, { homeDir: fakeHome, platform: 'darwin', volumesDir: fakeVols });
    expect(r1.command).toBe(volDaoBin);
    expect(r1.envPatch.DAO_ROOT).toBe(volDaoRoot);
    expect(r1.envPatch.PATH?.split(path.delimiter)[0]).toBe(volBinDir);

    // 2. DAO_BIN env takes highest priority over volume scan; existing DAO_ROOT is preserved
    const envBinDir = mkTmp('bf-r4-envbin-');
    const envDaoBin = path.join(envBinDir, 'dao');
    fs.writeFileSync(envDaoBin, '#!/bin/sh\nexit 0\n', { mode: 0o755 });
    const r2 = resolveDaoRuntime('dao', { PATH: '/usr/bin', DAO_BIN: envDaoBin, DAO_ROOT: '/custom/dao/root' }, { homeDir: fakeHome, platform: 'darwin', volumesDir: fakeVols });
    expect(r2.command).toBe(envDaoBin);
    expect(r2.envPatch.DAO_ROOT).toBeUndefined();
    expect(r2.envPatch.PATH?.split(path.delimiter)[0]).toBe(envBinDir);

    // 3. Home ~/.local/bin/dao & ~/Developer/Projects/dao discovery (non-darwin too)
    const homeBinDir = path.join(fakeHome, '.local', 'bin');
    const homeDaoBin = path.join(homeBinDir, 'dao');
    const homeDaoRoot = path.join(fakeHome, 'Developer', 'Projects', 'dao');
    fs.mkdirSync(homeBinDir, { recursive: true });
    fs.mkdirSync(homeDaoRoot, { recursive: true });
    fs.writeFileSync(homeDaoBin, '#!/bin/sh\nexit 0\n', { mode: 0o755 });
    const r3 = resolveDaoRuntime('dao', { PATH: '/usr/bin' }, { homeDir: fakeHome, platform: 'linux', volumesDir: fakeVols });
    expect(r3.command).toBe(homeDaoBin);
    expect(r3.envPatch.DAO_ROOT).toBe(homeDaoRoot);

    // 4. Cross-platform Win11 %LOCALAPPDATA%\dao\serve-<port>.json & DAO_LOCAL_DIR token discovery (matches C11 dao__local_dir)
    const winLocalAppData = mkTmp('bf-r4-localappdata-');
    const winDaoDir = path.join(winLocalAppData, 'dao');
    fs.mkdirSync(winDaoDir, { recursive: true });
    fs.writeFileSync(path.join(winDaoDir, 'serve-49871.json'), JSON.stringify({ port: 49871, roles: { 用户: 'win-localappdata-tok' } }), 'utf8');
    expect(await readDaoServeToken(49871, undefined, 200, { LOCALAPPDATA: winLocalAppData })).toBe('win-localappdata-tok');

    const customLocalDir = mkTmp('bf-r4-daolocal-');
    fs.writeFileSync(path.join(customLocalDir, 'serve-49872.json'), JSON.stringify({ port: 49872, 用户: 'dao-local-dir-tok' }), 'utf8');
    expect(await readDaoServeToken(49872, undefined, 200, { DAO_LOCAL_DIR: customLocalDir, LOCALAPPDATA: winLocalAppData })).toBe('dao-local-dir-tok');
  });

  it('DEFECT-T1-DAO-PLUGIN: discovers DAO_ROOT and dao.exe on Windows from MCP configs (~/.gemini, ~/.codex) and pointer files, skipping invalid roots, and passes DAO_ROOT into spawned loopback env', async () => {
    const validRoot = mkTmp('bf-t1-dao-root-');
    fs.mkdirSync(path.join(validRoot, 'ti'), { recursive: true });
    fs.writeFileSync(path.join(validRoot, 'ti', 'config.toml'), '[core]\nversion = "0.2.1"\n', 'utf8');

    const invalidRoot = mkTmp('bf-t1-dao-invalid-');

    // 1. ~/.gemini/config/mcp_config.json (--root + command) on Windows without DAO_ROOT env
    const geminiHome = mkTmp('bf-t1-gemini-home-');
    const fakeBinDir = path.join(geminiHome, 'custom-bin');
    const fakeDaoExe = path.join(fakeBinDir, 'dao.exe');
    fs.mkdirSync(fakeBinDir, { recursive: true });
    fs.writeFileSync(fakeDaoExe, 'MZ', 'utf8');
    fs.mkdirSync(path.join(geminiHome, '.gemini', 'config'), { recursive: true });
    fs.writeFileSync(
      path.join(geminiHome, '.gemini', 'config', 'mcp_config.json'),
      JSON.stringify({
        mcpServers: {
          dao: {
            command: fakeDaoExe,
            args: ['--root', validRoot, '--flow', 'code-flow', 'mcp'],
          },
        },
      }),
      'utf8',
    );
    const resGemini = resolveDaoRuntime('dao', { PATH: '' }, { homeDir: geminiHome, platform: 'win32' });
    expect(resGemini.command).toBe(fakeDaoExe);
    expect(resGemini.envPatch.DAO_ROOT).toBe(validRoot);

    // 2. ~/.codex/config.toml ([mcp_servers.dao] args = ["--root", ...]) + skips invalid gemini root
    const codexHome = mkTmp('bf-t1-codex-home-');
    fs.mkdirSync(path.join(codexHome, '.gemini', 'config'), { recursive: true });
    fs.writeFileSync(
      path.join(codexHome, '.gemini', 'config', 'mcp_config.json'),
      JSON.stringify({ mcpServers: { dao: { args: ['--root', invalidRoot] } } }),
      'utf8',
    );
    fs.mkdirSync(path.join(codexHome, '.codex'), { recursive: true });
    fs.writeFileSync(
      path.join(codexHome, '.codex', 'config.toml'),
      [
        '[mcp_servers.dao]',
        'command = "dao"',
        `args = ["--root", ${JSON.stringify(validRoot)}, "--flow", "code-flow", "mcp"]`,
      ].join('\n'),
      'utf8',
    );
    const resCodex = resolveDaoRuntime('dao', { PATH: '' }, { homeDir: codexHome, platform: 'win32' });
    expect(resCodex.envPatch.DAO_ROOT).toBe(validRoot);

    // 3. %LOCALAPPDATA%\dao\root pointer file on Windows
    const ptrHome = mkTmp('bf-t1-ptr-home-');
    const ptrLocalAppData = mkTmp('bf-t1-ptr-localappdata-');
    fs.mkdirSync(path.join(ptrLocalAppData, 'dao'), { recursive: true });
    fs.writeFileSync(path.join(ptrLocalAppData, 'dao', 'root'), `${validRoot}\n`, 'utf8');
    const resPtr = resolveDaoRuntime(
      'dao',
      { PATH: '', LOCALAPPDATA: ptrLocalAppData },
      { homeDir: ptrHome, platform: 'win32' },
    );
    expect(resPtr.envPatch.DAO_ROOT).toBe(validRoot);

    // 4. PluginHost.ensureLoopback('dao-botflow') passes discovered DAO_ROOT to spawned process when process.env.DAO_ROOT is unset
    const origDaoRoot = process.env.DAO_ROOT;
    delete process.env.DAO_ROOT;
    try {
      const capturedEnvs: NodeJS.ProcessEnv[] = [];
      const rec = makeChild(6599);
      const plugDir = mkTmp('bf-t1-plug-');
      const host = new PluginHost({
        daoHomeDir: geminiHome,
        tokenWaitMs: 0,
        readyTimeoutMs: 200,
        readyIntervalMs: 10,
        allocPortFn: async () => 49888,
        healthCheckFn: async (u) => u.includes(':49888'),
        spawnFn: (_c, _a, o) => {
          capturedEnvs.push({ ...o.env });
          return rec.child;
        },
      });
      host.registerManifest({
        schemaVersion: 1,
        id: 'dao-botflow',
        name: 'dao · 原则治理',
        version: '1.0.0',
        rootDir: plugDir,
        mode: 'loopback',
        entry: 'http://127.0.0.1:8765',
        healthPath: '/',
        portMode: 'dynamic',
        trusted: true,
        runtime: { command: 'dao', args: ['--flow', 'ti', 'serve', '--port', '${PORT}', '--exit-on-stdin-eof'] },
      });
      const launched = await host.ensureLoopback('dao-botflow');
      expect(launched.port).toBe(49888);
      expect(capturedEnvs).toHaveLength(1);
      expect(capturedEnvs[0]!.DAO_ROOT).toBe(validRoot);
      await host.shutdownAll(50);
    } finally {
      if (origDaoRoot !== undefined) process.env.DAO_ROOT = origDaoRoot;
    }
  });
});
