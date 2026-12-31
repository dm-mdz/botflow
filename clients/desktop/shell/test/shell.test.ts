import { spawn } from 'node:child_process';
import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { AppLike, BrowserWindowLike, BrowserWindowOptions, WebContentsViewLike } from '../common/index.js';
import { acquireSingleInstanceLock, parseShellArgs } from '../common/single-instance.js';
import { buildCoreEnv, CORE_AUTH_TOKEN_ENV, CoreSupervisor, resolveDefaultIpcPath, verifyReleaseManifest, type CoreChildLike } from '../common/core-supervisor.js';
import { TrayManager } from '../common/tray-manager.js';
import { BrowserViewHost } from '../common/browser-view-host.js';
import { LOCKED_PLUGIN_CSP, PluginHost } from '../common/plugin-host.js';
import { clampZoomFactor, IPC_CHANNELS, isSafeExternalPath, registerIpcHandlers } from '../common/ipc-bridge.js';
import { exposeBfHost } from '../common/preload.js';
import { bootstrapShell } from '../common/main.js';
import { buildLaunchArgv, clampWindowOptionsToWorkArea, launchElectronRuntime, resolveElectronPaths, type ElectronModuleLike } from '../common/electron-entry.js';
import { attachWinWindowEvents, buildWinWindowOptions, WIN_SURFACE_DARK, WIN_SURFACE_LIGHT, winPlatformAdapter } from '../plat/win/window_win.js';
import { checkWindowsCoreStaticLinking, scanBufferForForbiddenDlls } from '../plat/win/runtime_check.js';
import { buildMacMenuTemplate, findForbiddenMacZoomRoles } from '../plat/mac/menu_mac.js';
import { attachMacWindowEvents, buildMacWindowOptions, MAC_SURFACE_DARK, MAC_SURFACE_LIGHT, MAC_TRAFFIC_LIGHT_POSITION, macPlatformAdapter } from '../plat/mac/window_mac.js';
import { detectLinuxSession, resolveLinuxCoreBinaryPath } from '../plat/linux/window_linux.js';
import { detectLinuxTraySupport } from '../plat/linux/tray_linux.js';

const tmpDirs: string[] = [];
const mkTmp = (p: string) => { const d = fs.mkdtempSync(path.join(os.tmpdir(), p)); tmpDirs.push(d); return d; };
const mkPosixTmp = (p: string) => {
  if (process.platform !== 'win32') return mkTmp(p);
  const d = fs.mkdtempSync(path.join(process.cwd(), `.tmp-${p}`));
  tmpDirs.push(d);
  return d.replace(/^[a-zA-Z]:/, '');
};
afterEach(() => { while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true }); });

function makeFakeWindow(url = 'https://example.com/login') {
  const emitter = new EventEmitter(), sent: Array<[string, unknown[]]> = [];
  let max = false;
  const win: BrowserWindowLike = {
    webContents: {
      send: (ch, ...args) => { sent.push([ch, args]); }, setZoomFactor: vi.fn(), getZoomFactor: () => 1,
      getURL: () => url, loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn(),
    },
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(), minimize: vi.fn(),
    maximize: () => { max = true; emitter.emit('maximize'); }, unmaximize: () => { max = false; emitter.emit('unmaximize'); },
    isMaximized: () => max, isMinimized: () => false, close: vi.fn(), destroy: vi.fn(), on: (e, fn) => { emitter.on(e, fn); },
  };
  return { win, emitter, sent };
}

function makeFakeChild(autoExitOnTerm = true) {
  const emitter = new EventEmitter(), signals: string[] = [], stdinChunks: string[] = [];
  const child: CoreChildLike = {
    pid: 4242, stdin: { write: (d) => stdinChunks.push(d), end: () => {} },
    kill: (sig) => {
      signals.push(String(sig ?? 'SIGTERM'));
      if (sig === 'SIGKILL' || (autoExitOnTerm && sig === 'SIGTERM')) queueMicrotask(() => emitter.emit('exit', 0, sig ?? null));
      return true;
    },
    on: (ev, cb) => emitter.on(ev, cb), once: (ev, cb) => emitter.once(ev, cb),
  };
  return { child, emitter, signals, stdinChunks };
}

describe('SingleInstance & CoreSupervisor (BF-261, token scrubbing, health, shutdown)', () => {
  it('enforces single-instance/isolated locks, manifest check, ephemeral env token, and health restart', async () => {
    const appEv = new EventEmitter(); let locked = false;
    const app: AppLike = { requestSingleInstanceLock: () => (locked ? false : (locked = true)), on: (e, fn) => { appEv.on(e, fn); }, quit: vi.fn(), getPath: () => mkTmp('bf-u-') };
    const woke = vi.fn();
    expect([acquireSingleInstanceLock(app, parseShellArgs([]), woke).acquired, acquireSingleInstanceLock(app, parseShellArgs([]), woke).acquired]).toEqual([true, false]);
    appEv.emit('second-instance', {}, ['--focus']); expect(woke).toHaveBeenCalledWith(['--focus']);

    const d1 = mkTmp('bf-i1-'), d2 = mkTmp('bf-i2-');
    const l1 = acquireSingleInstanceLock(app, parseShellArgs(['--data-dir', d1]), vi.fn());
    const l2 = acquireSingleInstanceLock(app, parseShellArgs(['--data-dir', d2]), vi.fn());
    expect([l1.acquired, l2.acquired, acquireSingleInstanceLock(app, parseShellArgs(['--data-dir', d1]), vi.fn()).acquired]).toEqual([true, true, false]);
    l1.release(); l2.release();

    const resDir = mkTmp('bf-res-');
    expect(verifyReleaseManifest(resDir).ok).toBe(false);
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core'), 'bin');
    fs.writeFileSync(path.join(resDir, 'release-manifest.json'), JSON.stringify({ files: { 'bin/botflow-core': 'abc' } }));

    let seenTokenAtSpawn = ''; let capturedEnvRef: NodeJS.ProcessEnv = {};
    const warns: number[] = [], spawned: Array<ReturnType<typeof makeFakeChild>> = [];
    const sup = new CoreSupervisor({
      coreBinaryPath: path.join(resDir, 'bin', 'botflow-core'), resourcesDir: resDir, dataDir: mkTmp('bf-d-'), port: 41688, logPath: '/tmp/c.log',
      healthIntervalMs: 10, healthFailureLimit: 3, backoffDelaysMs: [5, 5, 5],
      healthCheck: async () => false, onHealthWarn: (n) => warns.push(n),
      spawnFn: (_c, _a, o) => { seenTokenAtSpawn = o.env[CORE_AUTH_TOKEN_ENV] ?? ''; capturedEnvRef = o.env; const ch = makeFakeChild(true); spawned.push(ch); return ch.child; },
    });
    expect(sup.start().ok).toBe(true);
    expect(seenTokenAtSpawn).toMatch(/^[0-9a-f]{64}$/);
    expect(capturedEnvRef[CORE_AUTH_TOKEN_ENV]).toBeUndefined();
    expect(sup.spawnArgs.join(' ')).not.toContain(seenTokenAtSpawn);
    await new Promise((r) => setTimeout(r, 55));
    expect(warns).toContain(3);
    expect(spawned[0].signals).toContain('SIGTERM');
    await sup.stop();
  });

  it('merges login-shell, BOTFLOW_EXTRA_PATH, user CLI and nvm dirs into Core PATH on POSIX without duplicates', () => {
    const fakeHome = mkPosixTmp('bf-home-');
    const localBin = path.join(fakeHome, '.local', 'bin');
    const nvmBin = path.join(fakeHome, '.nvm', 'versions', 'node', 'v22.12.0', 'bin');
    const loginBin = mkPosixTmp('bf-login-bin-');
    const extraBin = mkPosixTmp('bf-extra-bin-');
    fs.mkdirSync(localBin, { recursive: true });
    fs.mkdirSync(nvmBin, { recursive: true });
    const env = buildCoreEnv(
      { HOME: fakeHome, PATH: `/usr/bin:${localBin}:/bin`, BOTFLOW_EXTRA_PATH: extraBin },
      'darwin',
      () => `${loginBin}:${localBin}:/nonexistent/bf-missing`,
    );
    const segs = (env.PATH ?? '').split(':');
    expect(segs.indexOf('/usr/bin')).toBe(0);
    expect(segs.filter((s) => s === localBin)).toHaveLength(1);
    expect(segs).toContain(loginBin);
    expect(segs).toContain(extraBin);
    expect(segs).toContain(nvmBin);
    expect(segs).not.toContain('/nonexistent/bf-missing');
    const winEnv = buildCoreEnv({ PATH: 'win-sys-bin' }, 'win32', () => loginBin);
    expect(winEnv.PATH).toBe('win-sys-bin');
  });

  it('trips breaker after 5 crashes in 60s and awaits shutdown on before-quit', async () => {
    const children: Array<ReturnType<typeof makeFakeChild>> = [], dialogs: Array<[string, string]> = [];
    let now = 1_000;
    const sup = new CoreSupervisor({
      coreBinaryPath: '/bin/fake-core', resourcesDir: '/tmp', dataDir: '/tmp', port: 41688, logPath: '/var/log/botflow-core.log',
      skipManifestCheck: true, backoffDelaysMs: [5, 5, 5], nowFn: () => now, onErrorDialog: (t, d) => dialogs.push([t, d]),
      spawnFn: () => { const c = makeFakeChild(false); children.push(c); return c.child; },
    });
    sup.start();
    for (let i = 0; i < 5; i++) { now += 1_000; children[i].emitter.emit('exit', 1, null); if (i < 4) await new Promise((r) => setTimeout(r, 15)); }
    expect(sup.isCircuitTripped).toBe(true);
    expect(dialogs[0]?.[1]).toContain('/var/log/botflow-core.log');

    const appEv = new EventEmitter(), quitFn = vi.fn();
    const child = makeFakeChild(true);
    const running = bootstrapShell({
      app: { requestSingleInstanceLock: () => true, on: (e, fn) => { appEv.on(e, fn); }, quit: quitFn, getPath: () => mkTmp('bf-app-') },
      ipcMain: { handle: vi.fn() }, createWindow: () => makeFakeWindow().win, createView: vi.fn(), createTray: () => ({ setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() }),
      buildMenu: vi.fn(), showErrorBox: vi.fn(), openFileDialog: async () => [], openDirDialog: async () => null, openExternalPath: async () => {},
      resourcesDir: mkTmp('bf-r-'), preloadPath: '/p/preload.js', uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: macPlatformAdapter, skipManifestCheck: true, spawnCoreFn: () => child.child, argv: [],
    });
    expect(running?.mainHostMeta.isMainWindow).toBe(true);
    const quitEv = { preventDefault: vi.fn() };
    appEv.emit('before-quit', quitEv);
    expect(quitEv.preventDefault).toHaveBeenCalledTimes(1);
    await new Promise((r) => setTimeout(r, 25));
    expect(quitFn).toHaveBeenCalledTimes(1);
    expect(child.signals).toContain('SIGTERM');
  });

  it('[BF-366] drains >256KB child stdout/stderr continuously without pipe deadlock and bounds recentStderr', async () => {
    const script =
      "const chunk = 'X'.repeat(4096) + '\\n';" +
      "for (let i = 0; i < 80; i++) { process.stdout.write(chunk); process.stderr.write(chunk); }" +
      "process.stderr.write('BF366_TAIL_MARKER\\n');";
    let exitedCode: number | null = null;
    let resolveExit!: () => void;
    const exitDone = new Promise<void>((r) => { resolveExit = r; });
    const sup = new CoreSupervisor({
      coreBinaryPath: process.execPath,
      resourcesDir: '/tmp',
      dataDir: '/tmp',
      port: 41688,
      logPath: '/tmp/bf366.log',
      skipManifestCheck: true,
      backoffDelaysMs: [60_000],
      spawnFn: (_c, _a, o) => {
        const ch = spawn(process.execPath, ['-e', script], { env: o.env, stdio: o.stdio });
        ch.once('exit', (code) => { exitedCode = code; resolveExit(); });
        return ch;
      },
    });
    expect(sup.start().ok).toBe(true);
    await Promise.race([
      exitDone,
      new Promise<void>((_, rej) => setTimeout(() => rej(new Error('BF-366 child blocked on pipe')), 4000)),
    ]);
    expect(exitedCode).toBe(0);
    expect(sup.recentStderr.length).toBeLessThanOrEqual(16_384);
    expect(sup.recentStderr).toContain('BF366_TAIL_MARKER');
    await sup.stop();
  });

  it('[BF-662] verifyReleaseManifest strips leading UTF-8 BOM before JSON.parse', () => {
    const resDir = mkTmp('bf-bom-res-');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core.exe'), 'bin');
    const bomJson = '\uFEFF' + JSON.stringify({ files: { 'bin/botflow-core.exe': 'sha256-ok' } });
    fs.writeFileSync(path.join(resDir, 'release-manifest.json'), bomJson, 'utf8');
    const res = verifyReleaseManifest(resDir);
    expect(res.ok).toBe(true);
    expect(res.missing).toEqual([]);
  });
});

describe('BrowserViewHost (P1-1 atomic autofill) & PluginHost (P0-3 hardening)', () => {
  it('enforces 80ms capture fallback, single-call origin-asserted autofill, and non-http rejection', async () => {
    const { win } = makeFakeWindow(); let curUrl = 'https://vault.example.com/auth';
    const execJs = vi.fn(async (_code: string, _ug?: boolean) => 2); const visLog: boolean[] = [];
    const view: WebContentsViewLike = {
      setBounds: vi.fn(), setVisible: (v) => visLog.push(v),
      webContents: {
        send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => curUrl, loadURL: vi.fn(),
        capturePage: () => new Promise(() => {}), executeJavaScript: execJs,
        debugger: { isAttached: () => true, attach: vi.fn(), detach: vi.fn(), sendCommand: vi.fn(async () => ({ ok: true })) },
      },
    };
    const host = new BrowserViewHost(win, () => view, 35);
    host.setActiveAccount('acct_test');
    host.showAndSyncBounds(1, { x: 0, y: 0, width: 300, height: 200 });
    expect((await host.navigate(1, 'javascript:alert(1)')).ok).toBe(false);
    expect((await host.navigate(1, 'https://vault.example.com')).ok).toBe(true);
    expect(await host.captureAndHide(1)).toBeNull();
    expect(visLog.at(-1)).toBe(false);

    const u = new TextEncoder().encode('alice'), p = new TextEncoder().encode('s3cr3t');
    expect((await host.autofill(1, { expectedOrigin: 'https://vault.example.com', fields: [{ selector: '#u', valueBytes: u }, { selector: '#p', valueBytes: p }] })).filled).toBe(2);
    expect(execJs).toHaveBeenCalledTimes(1);
    expect(String(execJs.mock.calls[0][0])).toContain('window.location.origin!=="https://vault.example.com"');
    expect([...u, ...p].every((b) => b === 0)).toBe(true);

    curUrl = 'about:blank';
    const p2 = new TextEncoder().encode('leak');
    await expect(host.autofill(1, { expectedOrigin: 'about:blank', fields: [{ selector: '#p', valueBytes: p2 }] })).rejects.toThrow(/http/i);
    expect(Array.from(p2).every((b) => b === 0)).toBe(true);
  });

  it('hardens bfplugin:// fail-closed origins, malformed encoding, symlink escape, and locked CSP', () => {
    const plugDir = mkTmp('bf-plug-'), outsideDir = mkTmp('bf-out-');
    fs.writeFileSync(path.join(plugDir, 'index.html'), '<h1>ok</h1>');
    const outsideFile = path.join(outsideDir, 'secret.txt'); fs.writeFileSync(outsideFile, 'secret');
    let escapeUrl = 'bfplugin://demo.plug/escape.txt';
    try {
      fs.symlinkSync(outsideFile, path.join(plugDir, 'escape.txt'));
    } catch (err) {
      if ((err as NodeJS.ErrnoException)?.code === 'EPERM' && process.platform === 'win32') {
        fs.symlinkSync(outsideDir, path.join(plugDir, 'escape-dir'), 'junction');
        escapeUrl = 'bfplugin://demo.plug/escape-dir/secret.txt';
      } else {
        throw err;
      }
    }

    const ph = new PluginHost();
    expect(() => ph.registerManifest({ id: 'bad.csp', name: 'Bad', version: '1.0.0', rootDir: plugDir, entry: 'index.html', trusted: true, csp: "default-src * 'unsafe-eval'" })).toThrow(/CSP/i);
    ph.registerManifest({ id: 'demo.plug', name: 'Demo', version: '1.0.0', rootDir: plugDir, entry: 'index.html', trusted: true, allowedOrigins: ['bfplugin://demo.plug'] });

    const okRes = ph.resolveProtocolRequest('bfplugin://demo.plug/index.html', 'bfplugin://demo.plug');
    expect([okRes.statusCode, okRes.headers['Content-Security-Policy']]).toEqual([200, LOCKED_PLUGIN_CSP]);
    expect(ph.resolveProtocolRequest('bfplugin://demo.plug/index.html').statusCode).toBe(403);
    expect(ph.resolveProtocolRequest('bfplugin://demo.plug/%E0%A4%A', 'bfplugin://demo.plug').statusCode).toBe(400);
    expect(ph.resolveProtocolRequest(escapeUrl, 'bfplugin://demo.plug').statusCode).toBe(403);
    expect(ph.setEnabled('demo.plug', false).ok).toBe(true);
  });
});

describe('P0-2/P0-4 Bridge, P1-3 Linux, P2-5 Win/Mac Platform Checks', () => {
  it('enforces strict URL whitelist, main-only BfHostApi contract, and 3-OS security rules', async () => {
    const bad = ['ms-word:ofe|u|https://x', 'ms-officecmd:x', 'mhtml:http://x', 'ssh://host', 'applescript://x', 'file:///etc/passwd', 'javascript:alert(1)', 'data:text/html,1', '\\\\evil\\s', 'foo.txt:ads', '../a'];
    for (const b of bad) expect(isSafeExternalPath(b)).toBe(false);
    expect([isSafeExternalPath('https://botflow.dev'), isSafeExternalPath('docs/readme.md'), isSafeExternalPath('D:' + '\\work\\a.txt')]).toEqual([true, true, true]);

    const exposed: Record<string, Record<string, unknown>> = {}, handlers = new Map<string, (e: unknown, ...a: unknown[]) => unknown>(), evBus = new EventEmitter();
    registerIpcHandlers({ handle: (ch, fn) => { handlers.set(ch, fn); } }, {
      openFileDialog: async () => ['/tmp/a.txt'], openDirDialog: async () => '/tmp', openPathSafe: async () => ({ ok: true }),
      getStorageDirInfo: async () => ({ currentDir: '/tmp/d', defaultDir: '/tmp/d', isCustom: false }),
      setStorageDirPref: async () => ({ ok: true, needsRestart: true }), setZoomFactor: async () => {}, setMinimizeToTray: async () => {},
      browserViewCaptureAndHide: async () => null, browserViewShowAndSyncBounds: async () => {}, browserViewNavigate: async () => ({ ok: true }),
      browserViewAutofill: async () => ({ filled: 0 }), browserViewDestroy: async () => {}, pluginList: async () => [],
      pluginEnable: async () => ({ ok: true }), pluginLaunch: async () => ({}), pluginStop: async () => {}, windowChromeAction: async () => {}, getWindowChromeStyle: () => 'mac',
    });
    const ipcStub = { invoke: async (ch: string, ...a: unknown[]) => handlers.get(ch)?.({}, ...a), on: (c: string, fn: (_e: unknown, ...a: unknown[]) => void) => { evBus.on(c, fn); }, removeListener: (c: string, fn: (_e: unknown, ...a: unknown[]) => void) => { evBus.off(c, fn); } };
    expect(() => exposeBfHost({ exposeInMainWorld: vi.fn() }, ipcStub, { windowChromeStyle: 'mac', apiBaseUrl: 'http://127.0.0.1:41688', wsUrl: 'ws://127.0.0.1:41688/ws', authToken: 't', isMainWindow: false })).toThrow(/main window/i);
    const api = exposeBfHost(
      { exposeInMainWorld: (k, v) => { exposed[k] = v; } },
      ipcStub,
      { windowChromeStyle: 'mac', apiBaseUrl: 'http://127.0.0.1:41688', wsUrl: 'ws://127.0.0.1:41688/ws', authToken: 'tok64', isMainWindow: true },
      { getPathForFile: (f) => String((f as { mockPath?: string })?.mockPath ?? '') },
    );
    expect([api.windowChromeStyle, api.apiBaseUrl, api.wsUrl, api.authToken]).toEqual(['mac', 'http://127.0.0.1:41688', 'ws://127.0.0.1:41688/ws', 'tok64']);
    expect(api.getPathForFile({ mockPath: '/tmp/demo/video.mp4' })).toBe('/tmp/demo/video.mp4');
    expect((await api.browserViewNavigate(1, 'file:///etc/passwd')).ok).toBe(false);
    expect(await api.pluginList()).toEqual([]);
    expect((await api.pluginEnable('demo.plug', true)).ok).toBe(true);
    expect(await api.pluginLaunch('demo.plug')).toEqual({});
    await api.windowChromeAction('unmaximize');
    expect((await api.getStorageDirInfo()).isCustom).toBe(false);
    expect(clampZoomFactor(2.5)).toBe(1.5);
    const fsEvents: boolean[] = []; const off = api.onFullscreenChange((v) => fsEvents.push(v));
    evBus.emit('bf:mac-fullscreen', {}, { fullScreen: true }); off(); evBus.emit('bf:mac-fullscreen', {}, { fullScreen: false });
    expect(fsEvents).toEqual([true]);

    const winDark = buildWinWindowOptions('dark', '/p/preload.js');
    const winLight = buildWinWindowOptions('light', '/p/p.js');
    const expectedWinKeys = ['backgroundColor', 'frame', 'height', 'minHeight', 'minWidth', 'show', 'title', 'webPreferences', 'width'];
    expect(Object.keys(winDark).sort()).toEqual(expectedWinKeys);
    expect(Object.keys(winLight).sort()).toEqual(expectedWinKeys);
    expect([winDark.frame, winLight.frame, winDark.backgroundColor, winLight.backgroundColor, winDark.title, winLight.title]).toEqual([
      false, false, WIN_SURFACE_DARK, WIN_SURFACE_LIGHT, 'BotFlow', 'BotFlow',
    ]);

    const winBgSpy = vi.fn();
    const callOrder: string[] = [];
    const nativeThemes: string[] = [];
    const winIpc = new Map<string, (e: unknown, ...a: unknown[]) => unknown>();
    const winAppEv = new EventEmitter();
    const winChild = makeFakeChild(true);
    const winFake = makeFakeWindow();
    const winObj = { ...winFake.win, setBackgroundColor: winBgSpy };
    const winUserData = mkTmp('bf-win-theme-');
    const seenWinOpts: BrowserWindowOptions[] = [];
    const winRun = bootstrapShell({
      app: { requestSingleInstanceLock: () => true, on: (e, fn) => { winAppEv.on(e, fn); }, quit: vi.fn(), getPath: () => winUserData },
      ipcMain: { handle: (ch, fn) => { winIpc.set(ch, fn); } },
      createWindow: (o) => { callOrder.push('createWindow'); seenWinOpts.push(o); return winObj; }, createView: vi.fn(),
      createTray: () => ({ setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() }),
      buildMenu: vi.fn(), showErrorBox: vi.fn(), openFileDialog: async () => [], openDirDialog: async () => null, openExternalPath: async () => {},
      setNativeTheme: (t) => { callOrder.push(`setNativeTheme:${t}`); nativeThemes.push(t); },
      resourcesDir: mkTmp('bf-wr-'), preloadPath: '/p/preload.js', uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: { ...winPlatformAdapter, prelaunchCheck: () => ({ ok: true, warnings: [], errors: [] }) },
      skipManifestCheck: true, spawnCoreFn: () => winChild.child, argv: [],
    });
    expect(Object.keys(winRun?.mainHostMeta ?? {}).sort()).toEqual(['apiBaseUrl', 'authToken', 'isMainWindow', 'windowChromeStyle', 'wsUrl']);
    expect(callOrder.slice(0, 2)).toEqual(['setNativeTheme:light', 'createWindow']);
    expect(seenWinOpts[0]).toMatchObject({ frame: false, backgroundColor: WIN_SURFACE_LIGHT });
    expect(Object.keys(seenWinOpts[0] ?? {}).sort()).toEqual(expectedWinKeys);
    await winIpc.get(IPC_CHANNELS.setWindowTheme)?.({}, 'light');
    expect(nativeThemes).toEqual(['light', 'light']);
    expect(winBgSpy).toHaveBeenLastCalledWith(WIN_SURFACE_LIGHT);
    await winIpc.get(IPC_CHANNELS.setWindowTheme)?.({}, 'dark');
    expect(winBgSpy).toHaveBeenLastCalledWith(WIN_SURFACE_DARK);
    expect(JSON.parse(fs.readFileSync(path.join(winUserData, 'theme-pref.json'), 'utf8'))).toEqual({ theme: 'dark' });
    await winRun?.shutdown();

    // Persisted theme-pref.json ('dark') is applied BEFORE createWindow on next launch and syncs solid backgroundColor
    const bgSpy = vi.fn();
    const relaunchIpc = new Map<string, (e: unknown, ...a: unknown[]) => unknown>();
    const relaunchChild = makeFakeChild(true);
    const relaunchOpts: BrowserWindowOptions[] = [];
    const relaunchThemes: string[] = [];
    const relaunchRun = bootstrapShell({
      app: { requestSingleInstanceLock: () => true, on: vi.fn(), quit: vi.fn(), getPath: () => winUserData },
      ipcMain: { handle: (ch, fn) => { relaunchIpc.set(ch, fn); } },
      createWindow: (o) => { relaunchOpts.push(o); return { ...makeFakeWindow().win, setBackgroundColor: bgSpy }; }, createView: vi.fn(),
      createTray: () => ({ setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() }),
      buildMenu: vi.fn(), showErrorBox: vi.fn(), openFileDialog: async () => [], openDirDialog: async () => null, openExternalPath: async () => {},
      setNativeTheme: (t) => { relaunchThemes.push(t); },
      resourcesDir: mkTmp('bf-wr2-'), preloadPath: '/p/preload.js', uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: { ...winPlatformAdapter, prelaunchCheck: () => ({ ok: true, warnings: [], errors: [] }) },
      skipManifestCheck: true, spawnCoreFn: () => relaunchChild.child, argv: [],
    });
    expect(relaunchThemes).toEqual(['dark']);
    expect(relaunchOpts[0]).toMatchObject({ frame: false, backgroundColor: WIN_SURFACE_DARK });
    await relaunchIpc.get(IPC_CHANNELS.setWindowTheme)?.({}, 'light');
    expect(bgSpy).toHaveBeenCalledWith(WIN_SURFACE_LIGHT);
    await relaunchRun?.shutdown();

    const wFake = makeFakeWindow(); attachWinWindowEvents(wFake.win); wFake.win.maximize(); expect(wFake.sent[0][1][0]).toEqual({ maximized: true });
    expect(checkWindowsCoreStaticLinking(path.join(mkTmp('bf-miss-'), 'botflow-core.exe'))).toMatchObject({ ok: false, binaryChecked: false });
    expect(scanBufferForForbiddenDlls(Buffer.from('MZ..libgcc_s_seh-1.dll..libwinpthread-1.dll'))).toEqual(['libgcc_s_seh-1.dll', 'libwinpthread-1.dll']);

    expect(findForbiddenMacZoomRoles(buildMacMenuTemplate('BotFlow'))).toEqual([]);
    const macDark = buildMacWindowOptions('dark', '/p/p.js');
    const macLight = buildMacWindowOptions('light', '/p/p.js');
    expect(macDark).toMatchObject({ titleBarStyle: 'hiddenInset', trafficLightPosition: MAC_TRAFFIC_LIGHT_POSITION, backgroundColor: MAC_SURFACE_DARK });
    expect(['vibrancy' in macDark, macLight.backgroundColor]).toEqual([false, MAC_SURFACE_LIGHT]);
    const mFake = makeFakeWindow(); attachMacWindowEvents(mFake.win); mFake.emitter.emit('enter-full-screen'); expect(mFake.sent[0][1][0]).toEqual({ fullScreen: true, safeLeftInset: 0 });
    const plist = fs.readFileSync(path.resolve(import.meta.dirname, '../plat/mac/entitlements.mac.plist'), 'utf8');
    expect(plist).toContain('com.apple.security.network.client');

    expect(resolveLinuxCoreBinaryPath('/opt/res', { APPIMAGE: '/tmp/untrusted/BotFlow.AppImage' })).toBe(path.join('/opt/res', 'bin', 'botflow-core'));
    expect(resolveLinuxCoreBinaryPath('/opt/res', { APPDIR: '/tmp/.mount_BF' })).toBe(path.join('/tmp/.mount_BF', 'resources', 'bin', 'botflow-core'));
    const sess = detectLinuxSession({ XDG_SESSION_TYPE: 'wayland', XDG_RUNTIME_DIR: '/run/user/1000' }, { readFileText: (p) => (p.endsWith('unprivileged_userns_clone') ? '0' : null), pathExists: (p) => p.endsWith('pipewire-0') });
    expect([sess.needsNoSandbox, sess.pipewireAvailable]).toEqual([true, true]);
    expect(sess.extraSwitches).toContainEqual({ name: 'ozone-platform-hint', value: 'auto' });
    expect(sess.extraSwitches).toContainEqual({ name: 'enable-features', value: 'WebRTCPipeWireCapturer' });
    const xwSess = detectLinuxSession({ XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-0', DISPLAY: ':0' }, { readFileText: () => null, pathExists: () => true });
    expect(xwSess.extraSwitches).toContainEqual({ name: 'ozone-platform-hint', value: 'auto' });
    expect(xwSess.extraSwitches).toContainEqual({ name: 'enable-features', value: 'WebRTCPipeWireCapturer' });
    const x11Override = detectLinuxSession({ XDG_SESSION_TYPE: 'wayland', DISPLAY: ':0', BOTFLOW_OZONE_PLATFORM: 'x11' }, { readFileText: () => null, pathExists: () => true });
    expect(x11Override.extraSwitches).toContainEqual({ name: 'ozone-platform', value: 'x11' });
    const wlOverride = detectLinuxSession({ XDG_SESSION_TYPE: 'wayland', DISPLAY: ':0', BOTFLOW_OZONE_PLATFORM: 'wayland' }, { readFileText: () => null, pathExists: () => true });
    expect(wlOverride.extraSwitches).toContainEqual({ name: 'ozone-platform', value: 'wayland' });
    const cliOverride = detectLinuxSession({ XDG_SESSION_TYPE: 'wayland', DISPLAY: ':0' }, { readFileText: () => null, pathExists: () => true }, ['--ozone-platform=wayland']);
    expect(cliOverride.extraSwitches.some((s) => s.name.startsWith('ozone-platform'))).toBe(false);
    const noTray = detectLinuxTraySupport({ env: { XDG_CURRENT_DESKTOP: 'GNOME' }, hasStatusNotifierWatcher: () => false });
    const lWin = makeFakeWindow(), closeEv = { preventDefault: vi.fn() };
    new TrayManager({ supportsTray: noTray.supportsTray, initialMinimizeToTray: true, createTray: vi.fn(), buildMenu: vi.fn(), onQuit: vi.fn() }).attach(lWin.win);
    lWin.emitter.emit('close', closeEv);
    expect([noTray.supportsTray, closeEv.preventDefault.mock.calls.length]).toEqual([false, 0]);
  });

  it('boots real Electron runtime entry, validates macOS bundle manifest, isolates host meta, and shuts down cleanly', async () => {
    const resDir = mkTmp('bf-macres-'), entryDir = path.join(resDir, 'app', 'shell', 'common');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true }); fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true }); fs.mkdirSync(entryDir, { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core'), 'bin'); fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<h1>ok</h1>'); fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');
    fs.writeFileSync(path.join(resDir, 'release-manifest.json'), JSON.stringify({ files: { 'BotFlow.app/Contents/Resources/bin/botflow-core': 'a', 'BotFlow.app/Contents/Resources/ui/index.html': 'b' } }));
    expect(verifyReleaseManifest(resDir).ok).toBe(true);
    expect(buildLaunchArgv(['--port', '42000'], { BOTFLOW_DATA_DIR: '/tmp/bf-iso' })).toEqual(['--port', '42000', '--data-dir', '/tmp/bf-iso', '--http-port', '42001']);
    expect(buildLaunchArgv([], {})).toEqual(['--http-port', '41689']);
    expect(buildLaunchArgv(['--port', '41688'], {})).toEqual(['--port', '41688', '--http-port', '41689']);
    const appEv = new EventEmitter(), syncMap = new Map<string, (e: { sender?: unknown; returnValue?: unknown }) => void>(), loaded: string[] = [], child = makeFakeChild(true);
    let createdWin: BrowserWindowLike | null = null;
    class FakeWin { constructor() { const f = makeFakeWindow(); f.win.loadURL = (u) => { loaded.push(u); }; createdWin = f.win; return f.win as unknown as FakeWin; } }
    const fakeEl: ElectronModuleLike = {
      app: { isPackaged: true, whenReady: async () => {}, requestSingleInstanceLock: () => true, on: (e, fn) => { appEv.on(e, fn); }, quit: vi.fn(), getPath: () => mkTmp('bf-ud-'), setPath: vi.fn() },
      BrowserWindow: FakeWin as unknown as ElectronModuleLike['BrowserWindow'],
      ipcMain: { handle: vi.fn(), on: (ch, fn) => { syncMap.set(ch, fn); } },
      Menu: { buildFromTemplate: (t) => t, setApplicationMenu: vi.fn() }, Tray: vi.fn() as unknown as ElectronModuleLike['Tray'],
      dialog: { showErrorBox: vi.fn(), showOpenDialog: async () => ({ canceled: true, filePaths: [] }) },
      shell: { openExternal: async () => {}, openPath: async () => '' },
    };
    const running = await launchElectronRuntime(fakeEl, { resourcesDir: resDir, entryDir, argv: ['--port', '42100'], env: { BOTFLOW_DATA_DIR: mkTmp('bf-dd-') }, spawnCoreFn: () => child.child, platform: 'darwin' });
    expect(running?.mainHostMeta.apiBaseUrl).toBe('http://127.0.0.1:42101');
    expect(loaded[0]).toMatch(/^file:\/\/.*ui\/index\.html$/);
    const evMain = { sender: createdWin!.webContents, returnValue: undefined as unknown }, evForeign = { sender: {}, returnValue: undefined as unknown };
    syncMap.get('bf:host-meta-sync')?.(evMain); syncMap.get('bf:host-meta-sync')?.(evForeign);
    expect([Boolean((evMain.returnValue as { authToken?: string })?.authToken), evForeign.returnValue]).toEqual([true, null]);
    await running!.shutdown(); expect(child.signals).toContain('SIGTERM');
  });

  it('keeps every preload-entry.cjs invoke bf:* channel 100% aligned with IPC_CHANNELS', () => {
    const preloadSrc = fs.readFileSync(path.resolve(import.meta.dirname, '../common/preload-entry.cjs'), 'utf8');
    const mapMatch = preloadSrc.match(/const\s+map\s*=\s*\{([\s\S]*?)\};/);
    expect(mapMatch).toBeTruthy();
    const entries = [...(mapMatch?.[1] ?? '').matchAll(/(\w+)\s*:\s*'(bf:[^']+)'/g)];
    expect(entries.length).toBeGreaterThanOrEqual(13);
    const registered = new Set<string>(Object.values(IPC_CHANNELS));
    for (const [, key, ch] of entries) {
      expect(registered.has(ch), `preload-entry.cjs channel ${key} -> ${ch} missing from IPC_CHANNELS`).toBe(true);
      expect(IPC_CHANNELS[key as keyof typeof IPC_CHANNELS]).toBe(ch);
    }
    const allowedNonInvoke = new Set(['bf:host-meta-sync', 'bf:read-clipboard-file-paths-sync', 'bf:mac-fullscreen', 'bf:fullscreen-change', 'bf:browserViewEvent', 'bf:core-state', 'bf:voiceHotkeyTriggered', 'bf:power-visibility', 'bf:cua-border-toast', 'bf:memory-pressure', 'bf:remoteDesk:metrics', 'bf:remoteDesk:fatalError', 'bf:remoteDesk:ready', 'bf:remoteDesk:state', 'bf:remoteDesk:presentationRequested', 'bf:remoteDesk:displaySetRequested', 'bf:remoteDesk:exitRequested']);
    for (const [, ch] of preloadSrc.matchAll(/'(bf:[^']+)'/g)) {
      expect(registered.has(ch) || allowedNonInvoke.has(ch), `unexpected bf:* channel ${ch} in preload-entry.cjs`).toBe(true);
    }
    expect(preloadSrc).toContain('webUtils');
    expect(preloadSrc).toContain('api.getPathForFile');
    expect(preloadSrc).toContain('api.readClipboardFilePathsSync');
    expect(preloadSrc).toContain("pluginLaunch: 'bf:pluginLaunch'");
    expect(preloadSrc).toContain("browserViewAction: 'bf:browserViewAction'");
    expect(preloadSrc).toContain('api.onBrowserViewEvent');
    expect(preloadSrc).toContain('api.onPowerVisibility');
  });

  it('clamps initial BrowserWindow dimensions to primary display workAreaSize without breaking 1440x900', async () => {
    const base = buildMacWindowOptions('light', '/p/preload.js');
    expect(clampWindowOptionsToWorkArea(base, { width: 1440, height: 875 })).toMatchObject({ width: 1280, height: 820, minWidth: 960, minHeight: 640 });
    expect(clampWindowOptionsToWorkArea(base, { width: 1180, height: 795 })).toMatchObject({ width: 1180, height: 795, minWidth: 960, minHeight: 640 });
    expect(clampWindowOptionsToWorkArea(base, { width: 960, height: 640 })).toMatchObject({ width: 960, height: 640, minWidth: 960, minHeight: 640 });
    expect(clampWindowOptionsToWorkArea(base, { width: 800, height: 600 })).toMatchObject({ width: 800, height: 600, minWidth: 800, minHeight: 600 });

    const resDir = mkTmp('bf-clamp-'), entryDir = path.join(resDir, 'app', 'shell', 'common');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true }); fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true }); fs.mkdirSync(entryDir, { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core'), 'bin'); fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core.exe'), 'MZ'); fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<h1>ok</h1>'); fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');
    let capturedOpts: { width: number; height: number; minWidth?: number; minHeight?: number } | null = null;
    class CapturingWin { constructor(opts: { width: number; height: number; minWidth?: number; minHeight?: number }) { capturedOpts = opts; return makeFakeWindow().win as unknown as CapturingWin; } }
    const child = makeFakeChild(true);
    const fakeEl: ElectronModuleLike = {
      app: { isPackaged: false, whenReady: async () => {}, requestSingleInstanceLock: () => true, on: vi.fn(), quit: vi.fn(), getPath: () => mkTmp('bf-ud-'), setPath: vi.fn() },
      BrowserWindow: CapturingWin as unknown as ElectronModuleLike['BrowserWindow'],
      screen: { getPrimaryDisplay: () => ({ workAreaSize: { width: 1180, height: 795 } }) },
      ipcMain: { handle: vi.fn(), on: vi.fn() },
      Menu: { buildFromTemplate: (t) => t, setApplicationMenu: vi.fn() }, Tray: vi.fn() as unknown as ElectronModuleLike['Tray'],
      dialog: { showErrorBox: vi.fn(), showOpenDialog: async () => ({ canceled: true, filePaths: [] }) },
      shell: { openExternal: async () => {}, openPath: async () => '' },
    };
    const running = await launchElectronRuntime(fakeEl, { resourcesDir: resDir, entryDir, argv: ['--port', '42110'], env: { BOTFLOW_DATA_DIR: mkTmp('bf-dd-') }, skipManifestCheck: true, spawnCoreFn: () => child.child });
    expect(capturedOpts).toMatchObject({ width: 1180, height: 795, minWidth: 960, minHeight: 640 });
    await running!.shutdown();
  });

  it('BF-383: macOS Dock activate restores minimized and hidden windows without breaking Windows close', async () => {
    const appEv = new EventEmitter();
    const fakeWin = makeFakeWindow();
    let minimized = true;
    const callOrder: string[] = [];
    fakeWin.win.isMinimized = () => minimized;
    fakeWin.win.restore = vi.fn(() => { minimized = false; callOrder.push('restore'); });
    fakeWin.win.show = vi.fn(() => { callOrder.push('show'); });
    fakeWin.win.focus = vi.fn(() => { callOrder.push('focus'); });
    fakeWin.win.hide = vi.fn(() => { callOrder.push('hide'); });
    const child = makeFakeChild(true);
    const macRun = bootstrapShell({
      app: { requestSingleInstanceLock: () => true, on: (e, fn) => { appEv.on(e, fn); }, quit: vi.fn(), getPath: () => mkTmp('bf-mac-act-') },
      ipcMain: { handle: vi.fn() },
      createWindow: () => fakeWin.win,
      createView: vi.fn(),
      createTray: () => ({ setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() }),
      buildMenu: vi.fn(), setApplicationMenu: vi.fn(), showErrorBox: vi.fn(),
      openFileDialog: async () => [], openDirDialog: async () => null, openExternalPath: async () => {},
      resourcesDir: mkTmp('bf-mac-res-'), preloadPath: '/p/preload.js', uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: macPlatformAdapter, skipManifestCheck: true, spawnCoreFn: () => child.child, argv: [], env: {},
    });
    expect(macRun).not.toBeNull();

    // 1. Minimized window -> Dock click triggers activate -> restore + show + focus
    appEv.emit('activate', {}, false);
    expect(callOrder).toEqual(['restore', 'show', 'focus']);
    expect(fakeWin.win.restore).toHaveBeenCalledTimes(1);

    // 2. Non-minimized hidden window (e.g. Cmd+H or macOS red close button) -> hide then activate -> show + focus without restore
    callOrder.length = 0;
    const macCloseEv = { preventDefault: vi.fn() };
    fakeWin.emitter.emit('close', macCloseEv);
    expect(macCloseEv.preventDefault).toHaveBeenCalledTimes(1);
    expect(callOrder).toEqual(['hide']);
    callOrder.length = 0;
    appEv.emit('activate', {}, false);
    expect(callOrder).toEqual(['show', 'focus']);
    expect(fakeWin.win.restore).toHaveBeenCalledTimes(1);

    // 2b. BF-531: When macOS user disables minimizeToTray, close is no longer intercepted
    macRun!.tray.setMinimizeToTray(false);
    const macCloseAllowEv = { preventDefault: vi.fn() };
    fakeWin.emitter.emit('close', macCloseAllowEv);
    expect(macCloseAllowEv.preventDefault).not.toHaveBeenCalled();
    macRun!.tray.setMinimizeToTray(true);

    // 3. During shutdown/quit, macOS close is not intercepted
    await macRun!.shutdown();
    const quitCloseEv = { preventDefault: vi.fn() };
    fakeWin.emitter.emit('close', quitCloseEv);
    expect(quitCloseEv.preventDefault).not.toHaveBeenCalled();

    // 4. Windows close behavior remains unaffected when minimizeToTray is disabled
    const winAppEv = new EventEmitter();
    const winFake = makeFakeWindow();
    const winChild = makeFakeChild(true);
    const winRun = bootstrapShell({
      app: { requestSingleInstanceLock: () => true, on: (e, fn) => { winAppEv.on(e, fn); }, quit: vi.fn(), getPath: () => mkTmp('bf-win-cls-') },
      ipcMain: { handle: vi.fn() },
      createWindow: () => winFake.win,
      createView: vi.fn(),
      createTray: () => ({ setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() }),
      buildMenu: vi.fn(), showErrorBox: vi.fn(),
      openFileDialog: async () => [], openDirDialog: async () => null, openExternalPath: async () => {},
      resourcesDir: mkTmp('bf-win-res-'), preloadPath: '/p/preload.js', uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: { ...winPlatformAdapter, prelaunchCheck: () => ({ ok: true, warnings: [], errors: [] }) },
      skipManifestCheck: true, spawnCoreFn: () => winChild.child, argv: [], env: {},
    });
    winRun!.tray.setMinimizeToTray(false);
    const winCloseEv = { preventDefault: vi.fn() };
    winFake.emitter.emit('close', winCloseEv);
    expect(winCloseEv.preventDefault).not.toHaveBeenCalled();
    await winRun!.shutdown();
  });

  it('QA-W2-04 (BF-531): macOS quits on window-all-closed when minimizeToTray is disabled, and stays in tray when enabled', async () => {
    const resDir = mkTmp('bf-qa04-res-'), entryDir = path.join(resDir, 'app', 'shell', 'common');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true });
    fs.mkdirSync(entryDir, { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core'), 'bin');
    fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<h1>ok</h1>');
    fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');

    const appEv = new EventEmitter();
    const quitFn = vi.fn();
    let fakeWinRef: ReturnType<typeof makeFakeWindow> | null = null;
    class MacFakeWin {
      constructor() {
        fakeWinRef = makeFakeWindow();
        return fakeWinRef.win as unknown as MacFakeWin;
      }
    }
    const child = makeFakeChild(true);
    fs.mkdirSync(path.join(resDir, 'icons'), { recursive: true });
    fs.writeFileSync(path.join(resDir, 'icons', 'trayTemplate.png'), 'png');
    class FakeMacTray {
      setToolTip = vi.fn();
      setContextMenu = vi.fn();
      on = vi.fn();
      destroy = vi.fn();
    }
    const fakeEl: ElectronModuleLike = {
      app: { isPackaged: false, whenReady: async () => {}, requestSingleInstanceLock: () => true, on: (e, fn) => { appEv.on(e, fn); }, quit: quitFn, getPath: () => mkTmp('bf-qa04-ud-'), setPath: vi.fn() },
      BrowserWindow: MacFakeWin as unknown as ElectronModuleLike['BrowserWindow'],
      ipcMain: { handle: vi.fn(), on: vi.fn() },
      Menu: { buildFromTemplate: (t) => t, setApplicationMenu: vi.fn() },
      Tray: FakeMacTray as unknown as ElectronModuleLike['Tray'],
      dialog: { showErrorBox: vi.fn(), showOpenDialog: async () => ({ canceled: true, filePaths: [] }) },
      shell: { openExternal: async () => {}, openPath: async () => '' },
    };
    const running = await launchElectronRuntime(fakeEl, {
      resourcesDir: resDir, entryDir, argv: ['--port', '42120'], env: { BOTFLOW_DATA_DIR: mkTmp('bf-qa04-dd-') },
      skipManifestCheck: true, spawnCoreFn: () => child.child, platform: 'darwin',
    });
    expect(running).not.toBeNull();

    // 1. minimizeToTray = true -> red close hides window and window-all-closed does NOT quit on darwin
    running!.tray.setMinimizeToTray(true);
    const hideCloseEv = { preventDefault: vi.fn() };
    fakeWinRef!.emitter.emit('close', hideCloseEv);
    expect(hideCloseEv.preventDefault).toHaveBeenCalledTimes(1);
    expect(fakeWinRef!.win.hide).toHaveBeenCalledTimes(1);
    appEv.emit('window-all-closed');
    expect(quitFn).not.toHaveBeenCalled();

    // 2. minimizeToTray = false -> red close is not prevented and window-all-closed triggers app.quit()
    running!.tray.setMinimizeToTray(false);
    const quitCloseEv = { preventDefault: vi.fn() };
    fakeWinRef!.emitter.emit('close', quitCloseEv);
    expect(quitCloseEv.preventDefault).not.toHaveBeenCalled();
    appEv.emit('window-all-closed');
    expect(quitFn).toHaveBeenCalledTimes(1);

    await running!.shutdown();
  });

  it('P1 #5: resolveElectronPaths prefers Resources/app/ui/index.html and production build excludes test/ & vitest.config.js', () => {
    // 1. Single-copy macOS layout: only Resources/app/ui/index.html exists (no Resources/ui)
    const macRes = mkTmp('bf-p15-mac-');
    const appUiDir = path.join(macRes, 'app', 'ui');
    const entryDir = path.join(macRes, 'app', 'shell', 'common');
    fs.mkdirSync(appUiDir, { recursive: true });
    fs.mkdirSync(entryDir, { recursive: true });
    fs.writeFileSync(path.join(appUiDir, 'index.html'), '<h1>mac-single</h1>');
    fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');
    const resolvedMac = resolveElectronPaths(macRes, entryDir);
    expect(resolvedMac.uiEntryUrl).toMatch(/\/app\/ui\/index\.html$/);
    expect(fs.existsSync(path.join(macRes, 'ui'))).toBe(false);

    // 2. When both exist, Resources/app/ui/index.html takes priority
    const legacyUiDir = path.join(macRes, 'ui');
    fs.mkdirSync(legacyUiDir, { recursive: true });
    fs.writeFileSync(path.join(legacyUiDir, 'index.html'), '<h1>legacy</h1>');
    expect(resolveElectronPaths(macRes, entryDir).uiEntryUrl).toMatch(/\/app\/ui\/index\.html$/);

    // 3. Fallback to Resources/ui/index.html when only legacy Win/Linux layout exists
    const winRes = mkTmp('bf-p15-win-');
    fs.mkdirSync(path.join(winRes, 'ui'), { recursive: true });
    fs.writeFileSync(path.join(winRes, 'ui', 'index.html'), '<h1>win</h1>');
    expect(resolveElectronPaths(winRes, entryDir).uiEntryUrl).toMatch(/\/ui\/index\.html$/);
    expect(resolveElectronPaths(winRes, entryDir).uiEntryUrl).not.toMatch(/\/app\/ui\/index\.html$/);

    // 3b. D-P0-01: Packaged Windows app.asar layout (resources/app.asar/ui/index.html & preload-entry.cjs)
    const asarRes = mkTmp('bf-p15-asar-');
    const asarUiDir = path.join(asarRes, 'app.asar', 'ui');
    const asarCommonDir = path.join(asarRes, 'app.asar', 'shell', 'common');
    fs.mkdirSync(asarUiDir, { recursive: true });
    fs.mkdirSync(asarCommonDir, { recursive: true });
    fs.writeFileSync(path.join(asarUiDir, 'index.html'), '<h1>asar-ui</h1>');
    fs.writeFileSync(path.join(asarCommonDir, 'preload-entry.cjs'), '');
    const resolvedAsar = resolveElectronPaths(asarRes, path.join(asarRes, 'nonexistent-entry'));
    expect(resolvedAsar.uiEntryUrl).toMatch(/^file:\/\/\/.*\/app\.asar\/ui\/index\.html$/);
    expect(resolvedAsar.preloadPath).toBe(path.join(asarCommonDir, 'preload-entry.cjs'));

    // 3c. D-P0-01 fallback: legacy app.asar/ui/dist/index.html & app.asar/dist/common/preload-entry.cjs
    const asarDistRes = mkTmp('bf-p15-asardist-');
    const asarDistUiDir = path.join(asarDistRes, 'app.asar', 'ui', 'dist');
    const asarDistCommonDir = path.join(asarDistRes, 'app.asar', 'dist', 'common');
    fs.mkdirSync(asarDistUiDir, { recursive: true });
    fs.mkdirSync(asarDistCommonDir, { recursive: true });
    fs.writeFileSync(path.join(asarDistUiDir, 'index.html'), '<h1>asar-dist-ui</h1>');
    fs.writeFileSync(path.join(asarDistCommonDir, 'preload-entry.cjs'), '');
    const resolvedAsarDist = resolveElectronPaths(asarDistRes, path.join(asarDistRes, 'nonexistent-entry'));
    expect(resolvedAsarDist.uiEntryUrl).toMatch(/^file:\/\/\/.*\/app\.asar\/ui\/dist\/index\.html$/);
    expect(resolvedAsarDist.preloadPath).toBe(path.join(asarDistCommonDir, 'preload-entry.cjs'));

    // 4. Verify tsconfig.build.json & dist/ cleanliness (no test/ or vitest.config.js)
    const shellRoot = path.resolve(import.meta.dirname, '..');
    const buildTsconfig = JSON.parse(fs.readFileSync(path.join(shellRoot, 'tsconfig.build.json'), 'utf8')) as {
      include?: string[];
      exclude?: string[];
    };
    expect(buildTsconfig.include).toEqual(['common/**/*.ts', 'plat/**/*.ts']);
    expect(buildTsconfig.exclude).toEqual(expect.arrayContaining(['test/**', 'vitest.config.ts']));

    const pkgJson = JSON.parse(fs.readFileSync(path.join(shellRoot, 'package.json'), 'utf8')) as {
      scripts?: Record<string, string>;
    };
    expect(pkgJson.scripts?.build).toContain('tsconfig.build.json');

    const distDir = path.join(shellRoot, 'dist');
    if (fs.existsSync(distDir)) {
      expect(fs.existsSync(path.join(distDir, 'common', 'electron-entry.js'))).toBe(true);
      expect(fs.existsSync(path.join(distDir, 'common', 'preload-entry.cjs'))).toBe(true);
      expect(fs.existsSync(path.join(distDir, 'test'))).toBe(false);
      expect(fs.existsSync(path.join(distDir, 'vitest.config.js'))).toBe(false);
    }
  });

  it('[BF-577] passes default --ipc with 100B Unix sun_path guard, Win named pipe hash, and zero token in argv', async () => {
    const shortDir = mkTmp('bf-ipc-');
    expect(resolveDefaultIpcPath(shortDir, 'darwin')).toBe(path.join(shortDir, 'botflow.sock'));
    const longDir = path.join(shortDir, 'a'.repeat(55), 'b'.repeat(55));
    const guarded = resolveDefaultIpcPath(longDir, 'darwin');
    expect(Buffer.byteLength(guarded, 'utf8')).toBeLessThan(100);
    expect(guarded).toMatch(/bf-[0-9a-f]{12}\.sock$/);
    const winPipe = resolveDefaultIpcPath(['D:', 'botflow-data', 'profile'].join('\\'), 'win32');
    expect(winPipe).toMatch(/^\\\\\.\\pipe\\botflow-[0-9a-f]{16}$/);

    const ch = makeFakeChild(true);
    const sup = new CoreSupervisor({
      coreBinaryPath: '/bin/fake-core', resourcesDir: '/tmp', dataDir: shortDir, port: 41688, logPath: '/tmp/c.log',
      skipManifestCheck: true, spawnFn: () => ch.child,
    });
    expect(sup.start().ok).toBe(true);
    const ipcIdx = sup.spawnArgs.indexOf('--ipc');
    expect(ipcIdx).toBeGreaterThan(-1);
    expect(sup.spawnArgs[ipcIdx + 1]).toBe(resolveDefaultIpcPath(shortDir));
    expect(sup.spawnArgs.join(' ')).not.toContain(sup.authToken);
    await sup.stop();

    const chNoIpc = makeFakeChild(true);
    const supDisabled = new CoreSupervisor({
      coreBinaryPath: '/bin/fake-core', resourcesDir: '/tmp', dataDir: shortDir, port: 41688, logPath: '/tmp/c.log',
      skipManifestCheck: true, disableDefaultIpc: true, spawnFn: () => chNoIpc.child,
    });
    expect(supDisabled.start().ok).toBe(true);
    expect(supDisabled.spawnArgs).not.toContain('--ipc');
    await supDisabled.stop();
  });

  it('[BF-689] composes independent isScreenLocked/isSystemSuspended powerMonitor events across x3 overlapping & reverse wake cycles with zero premature false or duplicate emits', async () => {
    const powerEvents = new Map<string, Array<() => void>>();
    const emitPower = (ev: string) => { for (const fn of powerEvents.get(ev) ?? []) fn(); };
    const winState = makeFakeWindow('file:///ui/index.html');
    const udDir = mkTmp('bf-689-ud-');
    const resDir = mkTmp('bf-689-res-');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', process.platform === 'win32' ? 'botflow-core.exe' : 'botflow-core'), '');
    fs.mkdirSync(path.join(resDir, 'app', 'ui'), { recursive: true });
    fs.writeFileSync(path.join(resDir, 'app', 'ui', 'index.html'), '<html></html>');
    const ch = makeFakeChild(true);
    class FakeWin { constructor() { return winState.win as unknown as FakeWin; } }
    const el: ElectronModuleLike = {
      app: {
        requestSingleInstanceLock: () => true,
        on: vi.fn(),
        quit: vi.fn(),
        getPath: () => udDir,
        whenReady: async () => undefined,
        isPackaged: false,
      },
      BrowserWindow: FakeWin as unknown as ElectronModuleLike['BrowserWindow'],
      WebContentsView: class { webContents = winState.win.webContents; setBounds = vi.fn(); setVisible = vi.fn(); } as unknown as ElectronModuleLike['WebContentsView'],
      ipcMain: { handle: vi.fn(), on: vi.fn() },
      Menu: { buildFromTemplate: () => ({}), setApplicationMenu: vi.fn() },
      Tray: class { setToolTip = vi.fn(); setContextMenu = vi.fn(); on = vi.fn(); destroy = vi.fn(); } as unknown as ElectronModuleLike['Tray'],
      dialog: { showErrorBox: vi.fn(), showOpenDialog: vi.fn(async () => ({ canceled: true, filePaths: [] })) },
      shell: { openExternal: vi.fn(async () => undefined), openPath: vi.fn(async () => '') },
      powerMonitor: {
        on: (ev: string, fn: () => void) => {
          const list = powerEvents.get(ev) ?? [];
          list.push(fn);
          powerEvents.set(ev, list);
        },
      },
    };
    const running = await launchElectronRuntime(el, {
      env: { BOTFLOW_RESOURCES_DIR: resDir, BOTFLOW_DATA_DIR: mkTmp('bf-689-data-'), BOTFLOW_USER_DATA_DIR: udDir },
      argv: ['--port', '44199'],
      skipManifestCheck: true,
      spawnCoreFn: () => ch.child,
      waitForCoreReady: async () => undefined,
    });
    expect(running).not.toBeNull();
    const powerEmits = () =>
      winState.sent
        .filter(([chName]) => chName === 'bf:power-visibility')
        .map(([, args]) => (args[0] as { hidden: boolean }).hidden);

    // 3x forward overlapping cycle: lock-screen -> suspend -> resume (MUST stay hidden!) -> unlock-screen
    for (let iter = 0; iter < 3; iter += 1) {
      winState.sent.length = 0;
      emitPower('lock-screen');
      expect(powerEmits()).toEqual([true]);
      emitPower('suspend'); // already hidden -> 0 duplicate emit
      expect(powerEmits()).toEqual([true]);
      emitPower('resume'); // still locked -> MUST NOT emit false!
      expect(powerEmits()).toEqual([true]);
      emitPower('unlock-screen'); // both cleared -> single false emit
      expect(powerEmits()).toEqual([true, false]);
      emitPower('unlock-screen'); // already visible -> 0 duplicate emit
      expect(powerEmits()).toEqual([true, false]);
    }

    // 3x reverse overlapping cycle: suspend -> lock-screen -> unlock-screen (MUST stay hidden!) -> resume
    for (let iter = 0; iter < 3; iter += 1) {
      winState.sent.length = 0;
      emitPower('suspend');
      expect(powerEmits()).toEqual([true]);
      emitPower('lock-screen'); // already hidden -> 0 duplicate emit
      expect(powerEmits()).toEqual([true]);
      emitPower('unlock-screen'); // still suspended -> MUST NOT emit false!
      expect(powerEmits()).toEqual([true]);
      emitPower('resume'); // both cleared -> single false emit
      expect(powerEmits()).toEqual([true, false]);
      emitPower('resume'); // already visible -> 0 duplicate emit
      expect(powerEmits()).toEqual([true, false]);
    }

    await running!.shutdown();
  });
});
